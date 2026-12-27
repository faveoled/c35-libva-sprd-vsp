"""Local WebRTC/H.264 loopback with generated video and no camera or STUN server."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

from p30_browser_vaapi_test import MiniCDP, read_vsp_irqs, wait_cdp_ws

PROBE = r"""async ([w,h]) => {
  const a = new RTCPeerConnection({iceServers:[]});
  const b = new RTCPeerConnection({iceServers:[]});
  const canvas = document.createElement('canvas');
  canvas.width=w; canvas.height=h;
  const ctx=canvas.getContext('2d');
  const stream=canvas.captureStream(30);
  const video=document.createElement('video');
  video.muted=true; video.autoplay=true; document.body.append(video);
  let i=0;
  const timer=setInterval(()=>{
    ctx.fillStyle=i%60<30?'#f80':'#068'; ctx.fillRect(0,0,w,h);
    ctx.fillStyle='white'; ctx.fillRect((i++*11)%w,20,80,h-40);
  },33);
  const sleep=ms=>new Promise(r=>setTimeout(r,ms));
  async function local(pc,desc) {
    await pc.setLocalDescription(desc);
    for(let n=0;n<40 && pc.iceGatheringState!=='complete';n++) await sleep(50);
    return pc.localDescription;
  }
  try {
    b.ontrack=e=>{video.srcObject=new MediaStream([e.track])};
    const tx=a.addTransceiver(stream.getVideoTracks()[0],{direction:'sendonly'});
    const codecs=RTCRtpSender.getCapabilities('video').codecs.filter(
      c=>c.mimeType==='video/H264' && c.sdpFmtpLine.includes('packetization-mode=1'));
    if(!codecs.length) throw Error('No H264 codec');
    tx.setCodecPreferences(codecs);
    await b.setRemoteDescription(await local(a,await a.createOffer()));
    await a.setRemoteDescription(await local(b,await b.createAnswer()));
    const result=[];
    for(const limit of [1600000,550000]) {
      const p=tx.sender.getParameters();
      p.degradationPreference='maintain-resolution';
      p.encodings[0].maxBitrate=limit;
      await tx.sender.setParameters(p);
      await sleep(4000);
      const out=await a.getStats(), input=await b.getStats();
      const s=[...out.values()].find(x=>x.type==='outbound-rtp');
      const r=[...input.values()].find(x=>x.type==='inbound-rtp');
      result.push({limit,codec:out.get(s?.codecId)?.mimeType,
        encoder:s?.encoderImplementation,decoder:r?.decoderImplementation,
        encoded:s?.framesEncoded,decoded:r?.framesDecoded,
        size:[video.videoWidth,video.videoHeight],fps:r?.framesPerSecond,
        bytes:s?.bytesSent,rendered:video.getVideoPlaybackQuality().totalVideoFrames});
    }
    return result;
  } finally {
    clearInterval(timer); stream.getTracks().forEach(t=>t.stop());
    a.close(); b.close(); video.remove();
  }
}"""


def main():
    env = dict(os.environ, GBM_BACKEND="p30", GBM_BACKENDS_PATH="/usr/lib/p30/gbm",
               XDG_CURRENT_DESKTOP="Denial:GNOME")
    failed = False
    with tempfile.TemporaryDirectory() as tmp:
        proc = subprocess.Popen([
            "google-chrome-stable", "--user-data-dir=" + tmp, "--no-first-run",
            "--no-default-browser-check", "--disable-background-networking",
            "--ozone-platform=wayland", "--remote-debugging-port=0",
            "--enable-features=AcceleratedVideoEncoder,ChromeOSHWVBREncoding",
            "about:blank"], env=env, stderr=subprocess.DEVNULL)
        try:
            port_file = Path(tmp) / "DevToolsActivePort"
            for _ in range(100):
                if port_file.exists():
                    break
                time.sleep(.2)
            port = int(port_file.read_text().splitlines()[0])
            cdp = MiniCDP(wait_cdp_ws(port))
            for size in [[640,360],[960,540],[1280,720]]:
                before = read_vsp_irqs()
                answer = cdp.call("Runtime.evaluate", {
                    "awaitPromise": True, "returnByValue": True,
                    "expression": "(" + PROBE + ")(" + json.dumps(size) + ")"
                }, timeout=30)
                result = answer["result"]["result"]
                rows = result.get("value", [])
                irq = read_vsp_irqs() - before
                print(size, rows or result.get("description"), "VSP IRQ", irq, flush=True)
                # On an otherwise idle P30 expect roughly one interrupt for
                # encoding and another for decoding each frame.
                if len(rows) != 2 or not rows[-1].get("encoded") or (
                        irq < 1.8 * rows[-1]["encoded"]
                        or rows[-1].get("decoded", 0) <= rows[0].get("decoded", 0)
                        or rows[-1].get("rendered", 0) <= rows[0].get("rendered", 0)
                ) or any(
                        r.get("codec") != "video/H264" or not r.get("decoded")
                        or r.get("size") != size or not r.get("rendered") for r in rows):
                    failed = True
            cdp.close()
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
