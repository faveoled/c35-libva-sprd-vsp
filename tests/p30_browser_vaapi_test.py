#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
P30 Browser VA-API Acceptance Test (Chrome & Firefox, modeled after qualcomm-iris-vaapi).
Stdlib-only (includes minimal RFC 6455 WebSocket CDP client + HTTP telemetry receiver).

Verifies per codec (H.264, VP8, VP9, HEVC):
  - Chrome:
      * CDP Media.playerPropertiesChanged -> kVideoDecoderName & kIsPlatformVideoDecoder
      * video.getVideoPlaybackQuality() -> decoded & dropped frames
      * Canvas pixel readback (non-black / color variance check -> confirms real rendered pixels)
      * /proc/interrupts 'sprd-vsp' hardware IRQ delta > 0
      * GPU process Seccomp status (/proc/<pid>/status)
      * Tests BOTH default flags and VA-API flags, WITHOUT setting LIBVA_DRIVER_NAME
        (verifying panfrost_drv_video.so auto-discovery).
  - Firefox (firefox-esr):
      * Runs clean profile with VA-API prefs + MOZ_LOG=PlatformDecoderModule:5,Dmabuf:5
      * Tests BOTH default RDD sandbox ON and MOZ_DISABLE_RDD_SANDBOX=1
      * Collects video.getVideoPlaybackQuality() + canvas RGB check via local HTTP /report
      * Verifies /proc/interrupts 'sprd-vsp' hardware IRQ delta > 0 + RDD/driver logs
"""
import argparse
import base64
import http.server
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request


def read_vsp_irqs():
    total = 0
    try:
        with open("/proc/interrupts", "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if "sprd-vsp" in line or "vsp" in line.lower():
                    parts = line.split()
                    for tok in parts[1:]:
                        if tok.isdigit():
                            total += int(tok)
                        else:
                            break
    except OSError:
        return -1
    return total


def find_child_seccomp(root_pid, match_substr):
    """Inspect /proc/<pid>/status Seccomp field for matching child processes."""
    out = []
    try:
        for ent in os.listdir("/proc"):
            if not ent.isdigit():
                continue
            pid = int(ent)
            try:
                cmd = open(f"/proc/{pid}/cmdline", "rb").read().replace(b"\x00", b" ").decode("utf-8", "replace")
                if match_substr not in cmd:
                    continue
                status = open(f"/proc/{pid}/status", "r", encoding="utf-8", errors="replace").read()
                m_sec = re.search(r"^Seccomp:\s*(\d+)", status, re.M)
                m_thr = re.search(r"^Threads:\s*(\d+)", status, re.M)
                out.append((pid, int(m_sec.group(1)) if m_sec else -1, int(m_thr.group(1)) if m_thr else -1))
            except OSError:
                pass
    except OSError:
        pass
    return out


class MiniCDP:
    """Minimal RFC 6455 client for Chrome DevTools Protocol over localhost."""

    def __init__(self, ws_url, timeout=10.0):
        m = re.match(r"^ws://([^:/]+):(\d+)(/.*)$", ws_url)
        if not m:
            raise ValueError(f"Unsupported ws url: {ws_url}")
        host, port, path = m.group(1), int(m.group(2)), m.group(3)
        self.sock = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode("ascii"))
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("CDP handshake closed")
            resp += chunk
        if b"101 " not in resp.split(b"\r\n", 1)[0]:
            raise RuntimeError(f"CDP handshake failed: {resp[:120]!r}")
        self.buf = resp.split(b"\r\n\r\n", 1)[1]
        self.next_id = 1
        self.events = []

    def _recv_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("CDP socket closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _send_text(self, text):
        payload = text.encode("utf-8")
        mask = os.urandom(4)
        hdr = bytearray([0x81])
        ln = len(payload)
        if ln < 126:
            hdr.append(0x80 | ln)
        elif ln < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack("!H", ln))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack("!Q", ln))
        hdr.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(bytes(hdr) + masked)

    def _recv_frame(self, timeout=5.0):
        self.sock.settimeout(timeout)
        while True:
            b0, b1 = self._recv_exact(2)
            opcode = b0 & 0x0F
            ln = b1 & 0x7F
            if ln == 126:
                ln = struct.unpack("!H", self._recv_exact(2))[0]
            elif ln == 127:
                ln = struct.unpack("!Q", self._recv_exact(8))[0]
            mask = self._recv_exact(4) if (b1 & 0x80) else None
            data = self._recv_exact(ln)
            if mask:
                data = bytes(b ^ mask[i & 3] for i, b in enumerate(data))
            if opcode == 0x8:
                raise EOFError("CDP close frame")
            if opcode == 0x9:
                self.sock.sendall(bytes([0x8A, 0x80, 0, 0, 0, 0]))
                continue
            if opcode in (0x1, 0x2):
                return json.loads(data.decode("utf-8", errors="replace"))

    def call(self, method, params=None, timeout=10.0):
        cid = self.next_id
        self.next_id += 1
        msg = {"id": cid, "method": method}
        if params is not None:
            msg["params"] = params
        self._send_text(json.dumps(msg))
        deadline = time.monotonic() + timeout
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError(f"CDP timeout waiting for {method}")
            frame = self._recv_frame(timeout=rem)
            if frame.get("id") == cid:
                return frame
            self.events.append(frame)

    def pump(self, seconds):
        deadline = time.monotonic() + seconds
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                break
            try:
                frame = self._recv_frame(timeout=min(rem, 0.25))
                self.events.append(frame)
            except socket.timeout:
                pass
            except EOFError:
                break

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def start_http_server(root_dir, reports_dict, report_event):
    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=root_dir, **kwargs)

        def do_POST(self):
            if self.path.startswith("/report"):
                ln = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(ln).decode("utf-8", errors="replace")
                try:
                    data = json.loads(body)
                    key = data.get("tag", "unknown")
                    reports_dict[key] = data
                    report_event.set()
                except Exception:
                    pass
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b"ok")
                return
            self.send_response(404)
            self.end_headers()

        def log_message(self, fmt, *args):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv, port


def generate_clips(work_dir, bars=False):
    clips = [
        ("h264_720", "clip_h264_720.mp4", "1280x720", [
            "-c:v", "libx264", "-preset", "ultrafast", "-g", "30",
            "-pix_fmt", "yuv420p", "-movflags", "+faststart",
        ]),
        ("vp9_720", "clip_vp9_720.webm", "1280x720", [
            "-c:v", "libvpx-vp9", "-deadline", "realtime", "-cpu-used", "8", "-b:v", "1500k",
        ]),
        ("hevc_720", "clip_hevc_720.mp4", "1280x720", [
            "-c:v", "libx265", "-preset", "ultrafast", "-x265-params", "bframes=0",
            "-tag:v", "hvc1", "-pix_fmt", "yuv420p", "-movflags", "+faststart",
        ]),
        ("vp8_720", "clip_vp8_720.webm", "1280x720", [
            "-c:v", "libvpx", "-deadline", "realtime", "-cpu-used", "8", "-b:v", "1500k",
        ]),
        ("h264_1080", "clip_h264_1080.mp4", "1920x1080", [
            "-c:v", "libx264", "-preset", "ultrafast", "-g", "30",
            "-pix_fmt", "yuv420p", "-movflags", "+faststart",
        ]),
        ("vp9_1080", "clip_vp9_1080.webm", "1920x1080", [
            "-c:v", "libvpx-vp9", "-deadline", "realtime", "-cpu-used", "8", "-b:v", "3000k",
        ]),
    ]
    out = []
    if bars:
        clips = [(name.split("_")[0]+"_"+size, size+"_"+fname, size, enc)
                 for size in ("1280x720", "854x480", "960x540", "1920x1080")
                 for name, fname, _, enc in clips[:4]]
    for name, fname, size, enc in clips:
        source = (f"smptebars=size={size}:rate=10:duration=1" if bars else
                  f"testsrc2=size={size}:rate=30:duration=4")
        fpath = os.path.join(work_dir, fname)
        cmd = [
            "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
            "-f", "lavfi", "-i", source,
            *enc, fpath,
        ]
        subprocess.run(cmd, check=True)
        out.append((name, fname))

    html = """<!doctype html>
<html><body style="margin:0;background:#000">
<video id="v" autoplay muted loop playsinline width="640" height="360"></video>
<canvas id="c" width="64" height="36" style="display:none"></canvas>
<script>
const p = new URLSearchParams(location.search);
const v = document.getElementById('v');
const c = document.getElementById('c');
const ctx = c.getContext('2d', {willReadFrequently: true});
const tag = p.get('tag') || '';
const autoReportMs = parseInt(p.get('report_ms') || '0', 10);

function samplePixels() {
  try {
    if (!v.videoWidth) return {nonBlack: 0, distinct: 0, ok: false};
    ctx.drawImage(v, 0, 0, c.width, c.height);
    const d = ctx.getImageData(0, 0, c.width, c.height).data;
    let nonBlack = 0;
    const seen = new Set();
    for (let i = 0; i < d.length; i += 4) {
      const r = d[i], g = d[i+1], b = d[i+2];
      if (r > 12 || g > 12 || b > 12) nonBlack++;
      seen.add(((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4));
    }
    return {nonBlack, distinct: seen.size, ok: nonBlack > 100 && seen.size >= 8};
  } catch (e) {
    return {nonBlack: 0, distinct: 0, ok: false, err: String(e)};
  }
}

window.__collectStats = () => {
  const q = v.getVideoPlaybackQuality ? v.getVideoPlaybackQuality() : {};
  return {
    tag,
    w: v.videoWidth || 0,
    h: v.videoHeight || 0,
    t: v.currentTime || 0,
    paused: v.paused,
    total: q.totalVideoFrames || 0,
    dropped: q.droppedVideoFrames || 0,
    err: v.error ? (v.error.code + ':' + v.error.message) : (window.__playErr || null),
    px: samplePixels(),
  };
};

v.src = p.get('src') || '';
v.play().catch(e => { window.__playErr = String(e); });

if (autoReportMs > 0) {
  setTimeout(() => {
    fetch('/report', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify(window.__collectStats()),
    }).catch(() => {});
  }, autoReportMs);
}
</script></body></html>
"""
    if bars:
        html = html.replace("return {nonBlack, distinct:",
                            "return {rgb:btoa(String.fromCharCode(...d)),nonBlack, distinct:")
        for name, fname in out:
            mime = "video/webm" if fname.endswith(".webm") else "video/mp4"
            with open(os.path.join(work_dir, fname), "rb") as f:
                data = base64.b64encode(f.read()).decode()
            page = html.replace("p.get('src') || ''", repr(f"data:{mime};base64,{data}"))
            with open(os.path.join(work_dir, name + ".html"), "w", encoding="utf8") as f:
                f.write(page)
    with open(os.path.join(work_dir, "player.html"), "w", encoding="utf-8") as f:
        f.write(html)
    return out


def extract_media_props(events):
    players = {}
    for ev in events:
        m = ev.get("method")
        p = ev.get("params", {})
        pid = p.get("playerId")
        if m == "Media.playerPropertiesChanged" and pid:
            d = players.setdefault(pid, {})
            for prop in p.get("properties", []):
                d[prop["name"]] = prop.get("value")
    best = {}
    for pid, d in players.items():
        if "kVideoDecoderName" in d:
            best = d
    if not best and players:
        best = list(players.values())[-1]
    return best


def wait_cdp_ws(port, timeout=20.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/json", timeout=2.0) as r:
                tabs = json.loads(r.read().decode("utf-8"))
                for t in tabs:
                    if t.get("type") == "page" and t.get("webSocketDebuggerUrl"):
                        return t["webSocketDebuggerUrl"]
        except Exception:
            pass
        time.sleep(0.3)
    raise TimeoutError("Chrome CDP endpoint did not come up")


def run_chrome_mode(mode_label, chrome_bin, extra_flags, clips, http_port, work_dir, cdp_port, bars=None):
    print(f"\n================================================================")
    print(f"Chrome Test Mode: {mode_label} (LIBVA_DRIVER_NAME unset -> auto-probe)")
    print(f"Extra flags: {' '.join(extra_flags) if extra_flags else '(none)'}")
    print(f"================================================================")
    profile = os.path.join(work_dir, f"chrome_prof_{mode_label}")
    stderr_path = os.path.join(work_dir, f"chrome_{mode_label}.log")
    shutil.rmtree(profile, ignore_errors=True)
    os.makedirs(profile, exist_ok=True)

    env = os.environ.copy()
    env.pop("LIBVA_DRIVER_NAME", None)
    env["P30_VSP_DEBUG"] = "1"
    env.setdefault("XDG_RUNTIME_DIR", "/run/user/1000")
    env.setdefault("WAYLAND_DISPLAY", "wayland-0")

    cmd = [
        chrome_bin,
        f"--remote-debugging-port={cdp_port}",
        "--remote-debugging-address=127.0.0.1",
        f"--user-data-dir={profile}",
        "--ozone-platform=wayland",
        "--autoplay-policy=no-user-gesture-required",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-background-networking",
        "--disable-component-update",
        "--disable-sync",
        "--no-pings",
        *extra_flags,
        "about:blank",
    ]
    logf = open(stderr_path, "wb")
    proc = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=logf)
    try:
        ws_url = wait_cdp_ws(cdp_port, timeout=20.0)
        cdp = MiniCDP(ws_url)
        cdp.call("Runtime.enable")
        cdp.call("Page.enable")
        cdp.call("Media.enable")

        gpu_procs = find_child_seccomp(proc.pid, "--type=gpu-process")
        print(f"  GPU process Seccomp check: {gpu_procs} (Seccomp: 0=off, 2=filter)")

        for name, fname in clips:
            cdp.events.clear()
            irq0 = read_vsp_irqs()
            url = f"http://127.0.0.1:{http_port}/player.html?src=/{fname}&tag={name}"
            if bars is not None:
                from pathlib import Path
                url = (Path(work_dir) / (name + ".html")).as_uri()
            cdp.call("Page.navigate", {"url": url})
            # Four-second, 30 fps clips. Cross the first loop boundary:
            # the P5Y6 HEVC decoder previously crashed on the next IDR.
            loop_test = name in ("hevc_720", "vp8_720")
            cdp.pump(2.5 if bars is not None else (10.0 if loop_test else 3.6))
            st = cdp.call("Runtime.evaluate", {
                "expression": "window.__collectStats ? window.__collectStats() : null",
                "returnByValue": True,
            })
            irq1 = read_vsp_irqs()
            val = st.get("result", {}).get("result", {}).get("value") or {}
            props = extract_media_props(cdp.events)
            dec_name = props.get("kVideoDecoderName", "<none>")
            is_plat = props.get("kIsPlatformVideoDecoder", "<none>")
            irq_delta = irq1 - irq0
            px = val.get("px") or {}
            hw_ok = (str(is_plat).lower() == "true" and irq_delta > 0
                     and val.get("total", 0) > (120 if loop_test else 0)
                     and px.get("ok") and not val.get("err"))
            if bars is not None:
                rgb = base64.b64decode(px.get("rgb", ""))
                if len(rgb) != 64 * 36 * 4 or val.get("err") or not px.get("ok"):
                    raise RuntimeError(f"{name}: invalid canvas or playback failed")
                if mode_label == "reference":
                    if str(is_plat).lower() != "false":
                        raise RuntimeError(f"{name}: software reference unavailable")
                    bars[name] = rgb
                else:
                    diff = max(abs(a-b) for a,b in zip(rgb, bars[name]))
                    if not hw_ok or diff > 45:
                        raise RuntimeError(f"{name}: hardware={hw_ok}, max channel error={diff}")
                print(mode_label, name, dec_name, "OK")
                continue
            tag = "HW_PASS" if hw_ok else "SW_OR_FAIL"
            print(
                f"  [{tag:10s}] {name:9s}: decoder={dec_name:18s} plat={str(is_plat):5s} "
                f"frames={val.get('total', 0):3d} drop={val.get('dropped', 0):2d} "
                f"px_ok={px.get('ok')} (colors={px.get('distinct', 0)}) "
                f"vsp_irq=+{irq_delta:<4d} err={val.get('err')}"
            )
        if bars is not None:
            cdp.close()
            return
        # Prefer-hardware is a WebCodecs hint, not evidence of VSP activity.
        # Stop playback first so decoding cannot inflate the encoder IRQ count.
        cdp.call("Runtime.evaluate", {"expression":
            "document.querySelectorAll('video').forEach(v => {v.pause(); v.removeAttribute('src'); v.load()})"})
        cdp.pump(0.6)
        modes = [(codec, mode) for codec in ("avc1.42001f", "avc1.4d001f",
                                             "hvc1.1.6.L93.B0", "hev1.1.6.L93.B0")
                 for mode in ("constant", "variable")]
        for codec, mode in modes + [("vp8", "constant"), ("vp09.00.10.08", "constant")]:
            irq0 = read_vsp_irqs()
            probe = cdp.call("Runtime.evaluate", {
                "awaitPromise": True, "returnByValue": True,
                "expression": """(async ([codec, bitrateMode]) => {
                    const cfg = {codec, width:640, height:360, framerate:30,
                        bitrate:800000, bitrateMode, hardwareAcceleration:'prefer-hardware'};
                    let chunks=[], error='', enc, config, dec;
                    try {
                        if (!(await VideoEncoder.isConfigSupported(cfg)).supported)
                            return 'unsupported';
                        const canvas = new OffscreenCanvas(640,360);
                        const ctx = canvas.getContext('2d');
                        enc = new VideoEncoder({output:(chunk,meta)=>{chunks.push(chunk); if(meta.decoderConfig) config=meta.decoderConfig;}, error:e=>error=e.message});
                        enc.configure(cfg);
                        for (let i=0; i<12; i++) {
                            ctx.fillStyle = i % 2 ? '#fff' : '#000';
                            ctx.fillRect(0,0,640,360);
                            const frame = new VideoFrame(canvas,{timestamp:i*33333});
                            try { enc.encode(frame); } finally { frame.close(); }
                        }
                        await enc.flush();
                        if (error || chunks.length !== 12 || !config)
                            return error || 'incomplete output';
                        let checked=0;
                        dec=new VideoDecoder({output:f=>{
                            try {
                                ctx.drawImage(f,0,0);
                                const v=ctx.getImageData(320,180,1,1).data[0];
                                if (f.displayWidth===640 && f.displayHeight===360 &&
                                    (checked%2 ? v>190 : v<65)) checked++;
                            } finally { f.close(); }
                        },error:e=>error=e.message});
                        dec.configure({...config,hardwareAcceleration:'prefer-software'});
                        for(const chunk of chunks) dec.decode(chunk);
                        await dec.flush();
                        return error || {chunks:chunks.length,checked};
                    } catch(e) {return error || e.message;}
                    finally {
                        if (enc && enc.state !== 'closed') enc.close();
                        if (dec && dec.state !== 'closed') dec.close();
                    }
                })(""" + json.dumps([codec, mode]) + ")"
            })
            result = probe.get("result", {}).get("result", {}).get("value")
            print(f"  WebCodecs {codec} {mode} prefer-hardware: {result}, vsp_irq=+{read_vsp_irqs()-irq0}")
        cdp.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()


def run_firefox_mode(mode_label, ff_bin, disable_rdd_sandbox, clips, http_port, work_dir, reports, report_ev):
    print(f"\n================================================================")
    print(f"Firefox Test Mode: {mode_label} (MOZ_DISABLE_RDD_SANDBOX={'1' if disable_rdd_sandbox else '0'}, LIBVA_DRIVER_NAME unset)")
    print(f"================================================================")
    profile = os.path.join(work_dir, f"ff_prof_{mode_label}")
    shutil.rmtree(profile, ignore_errors=True)
    os.makedirs(profile, exist_ok=True)

    user_js = """
user_pref("media.ffmpeg.vaapi.enabled", true);
user_pref("media.hardware-video-decoding.enabled", true);
user_pref("media.hardware-video-decoding.force-enabled", true);
user_pref("gfx.webrender.all", true);
user_pref("media.rdd-ffmpeg.enabled", true);
user_pref("media.av1.enabled", true);
user_pref("media.hevc.enabled", true);
user_pref("media.autoplay.default", 0);
user_pref("media.autoplay.blocking_policy", 0);
user_pref("browser.shell.checkDefaultBrowser", false);
user_pref("browser.startup.homepage_override.mstone", "ignore");
user_pref("datareporting.policy.dataSubmissionEnabled", false);
user_pref("toolkit.telemetry.reportingpolicy.firstRun", false);
"""
    with open(os.path.join(profile, "user.js"), "w", encoding="utf-8") as f:
        f.write(user_js)

    for name, fname in clips:
        reports.pop(name, None)
        report_ev.clear()
        stderr_path = os.path.join(work_dir, f"ff_{mode_label}_{name}.log")

        env = os.environ.copy()
        env.pop("LIBVA_DRIVER_NAME", None)
        env["MOZ_ENABLE_WAYLAND"] = "1"
        env["MOZ_LOG"] = "PlatformDecoderModule:5,Dmabuf:5"
        env["P30_VSP_DEBUG"] = "1"
        if disable_rdd_sandbox:
            env["MOZ_DISABLE_RDD_SANDBOX"] = "1"
        else:
            env.pop("MOZ_DISABLE_RDD_SANDBOX", None)
        env.setdefault("XDG_RUNTIME_DIR", "/run/user/1000")
        env.setdefault("WAYLAND_DISPLAY", "wayland-0")

        url = f"http://127.0.0.1:{http_port}/player.html?src=/{fname}&tag={name}&report_ms=3500"
        cmd = [ff_bin, "--no-remote", "--profile", profile, "--new-window", url]

        irq0 = read_vsp_irqs()
        logf = open(stderr_path, "wb")
        proc = subprocess.Popen(cmd, env=env, stdout=logf, stderr=logf)
        rdd_sec = []
        try:
            deadline = time.monotonic() + 18.0
            while time.monotonic() < deadline:
                if not rdd_sec:
                    rdd_sec = find_child_seccomp(proc.pid, "rdd")
                if name in reports:
                    break
                time.sleep(0.3)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            logf.close()
        irq1 = read_vsp_irqs()
        irq_delta = irq1 - irq0
        val = reports.get(name) or {}
        px = val.get("px") or {}

        log_txt = open(stderr_path, "r", encoding="utf-8", errors="replace").read()
        vaapi_hits = re.findall(r"(VA-API.*|vaapi.*|VAAPI.*|DMA-BUF.*|sandbox.*|seccomp.*|libva-sprd-vsp.*)", log_txt, re.I)
        va_active = any("va-api" in h.lower() or "vaapi" in h.lower() for h in vaapi_hits)
        hw_ok = (irq_delta > 0 and val.get("total", 0) > 0 and px.get("ok"))
        tag = "HW_PASS" if hw_ok else "SW_OR_FAIL"
        print(
            f"  [{tag:10s}] {name:9s}: frames={val.get('total', 0):3d} drop={val.get('dropped', 0):2d} "
            f"res={val.get('w', 0)}x{val.get('h', 0)} px_ok={px.get('ok')} (colors={px.get('distinct', 0)}) "
            f"vsp_irq=+{irq_delta:<4d} rdd_seccomp={rdd_sec} err={val.get('err')}"
        )
        if not hw_ok:
            shown = 0
            for ln in log_txt.splitlines():
                if any(k in ln.lower() for k in ("vaapi", "va-api", "dmabuf", "sprd", "vsp", "sandbox", "seccomp", "denied", "fail", "codec")):
                    print(f"      log: {ln.strip()[:140]}")
                    shown += 1
                    if shown >= 8:
                        break


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--chrome", default="/usr/bin/google-chrome-stable")
    ap.add_argument("--firefox", default="/usr/bin/firefox-esr")
    ap.add_argument("--only", choices=["all", "chrome", "firefox"], default="all")
    ap.add_argument("--bars", action="store_true", help="Compare Chromium hardware and software SMPTE bars")
    args = ap.parse_args()

    work = tempfile.mkdtemp(prefix="p30-browser-vaapi-")
    reports = {}
    report_ev = threading.Event()
    srv = None
    try:
        if args.bars:
            clips = generate_clips(work, bars=True)
            refs = {}
            for label, flags, port in [("reference", ["--disable-accelerated-video-decode"], 9446),
                                       ("hardware", [], 9447)]:
                run_chrome_mode(label, args.chrome, flags, clips, None, work, port, bars=refs)
            return
        print("Generating 720p & 1080p test clips (H.264, VP9, HEVC, VP8)...")
        clips = generate_clips(work)
        srv, port = start_http_server(work, reports, report_ev)

        if args.only in ("all", "chrome") and os.path.exists(args.chrome):
            # 1. Out-of-the-box Chrome (zero VA-API flags, zero LIBVA_DRIVER_NAME)
            run_chrome_mode("default_zero_flags", args.chrome, [], clips[:4], port, work, 9337)
            # 2. Chrome with standard Linux VA-API flags (sandbox ON, zero LIBVA_DRIVER_NAME)
            run_chrome_mode(
                "vaapi_flags_sandbox_on",
                args.chrome,
                [
                    "--enable-features=AcceleratedVideoEncoder,ChromeOSHWVBREncoding,AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,VaapiIgnoreDriverChecks",
                    "--ignore-gpu-blocklist",
                ],
                clips, port, work, 9338,
            )

        if args.only in ("all", "firefox") and os.path.exists(args.firefox):
            # 3. Firefox with default RDD sandbox ON
            run_firefox_mode("rdd_sandbox_on", args.firefox, False, clips[:4], port, work, reports, report_ev)
            # 4. Firefox with MOZ_DISABLE_RDD_SANDBOX=1 (also tests 1080p)
            run_firefox_mode("rdd_sandbox_off", args.firefox, True, clips, port, work, reports, report_ev)
    finally:
        if srv:
            srv.shutdown()
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
