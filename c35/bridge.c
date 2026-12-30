// SPDX-License-Identifier: MIT
/*
 * bridge.c - build as libp30.so and install next to the vendor codec libs
 *            (/usr/lib/p30/vsp). vsp_backend.c dlopen()s it RTLD_GLOBAL before
 *            the codec library, so the codec's bionic-only imports resolve here.
 *
 * Only four symbols are needed by the C35 vendor decoders (all of
 * libomx_avcdec/hevcdec/vpxdec/vp9dec/m4vh263dec_hw_sprd.so):
 *
 *   __android_log_vprint  (liblog)    - Android logging
 *   property_get          (libcutils) - reads Android properties
 *   __errno               (bionic)    - bionic's errno accessor
 *   __open_2              (bionic)    - fortify wrapper for open()
 *
 * Nothing else in those libs is non-standard: the rest of their imports are
 * plain libc (atoi, atoi, fopen, ioctl, mmap, __stack_chk_fail, ...).
 *
 * Build:  cc -shared -fPIC -O2 -Wall -Wextra bridge.c -o libp30.so
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Android log priorities. Keep the numeric values bionic uses. */
#define ANDROID_LOG_DEBUG 3
#define ANDROID_LOG_INFO  4
#define ANDROID_LOG_WARN  5
#define ANDROID_LOG_ERROR 6

static int bridge_level(void)
{
	static int level = -1;

	if (level < 0) {
		const char *e = getenv("P30_VSP_VENDOR_LOG");
		level = e ? atoi(e) : 0;      /* 0 = off (default): vendor logging is chatty */
	}
	return level;
}

/*
 * bionic: int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap)
 * Route to stderr when P30_VSP_VENDOR_LOG >= 1 (and only for warnings/errors
 * unless it is >= 2).
 */
int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap)
{
	char buf[512];
	int n;

	if (bridge_level() == 0)
		return 0;
	if (bridge_level() == 1 && prio < ANDROID_LOG_WARN)
		return 0;

	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	if (n < 0)
		return n;
	if ((size_t)n >= sizeof(buf))
		n = sizeof(buf) - 1;

	fprintf(stderr, "[vsp/%d %s] %.*s", prio, tag ? tag : "-", n, buf);
	if (n == 0 || buf[n - 1] != '\n')
		fputc('\n', stderr);
	return n;
}

/*
 * bionic/cutils: int property_get(const char *key, char *value, const char *default_value)
 * No Android property service here. Look the key up as an environment variable
 * (export vendor.vsp.log=1) and fall back to the caller's default.
 * Property values are capped at PROP_VALUE_MAX (92) in bionic.
 */
#define PROP_VALUE_MAX 92

int property_get(const char *key, char *value, const char *default_value)
{
	const char *v = key ? getenv(key) : NULL;
	size_t len;

	if (!value || !key)
		return -1;
	if (!v)
		v = default_value ? default_value : "";

	len = strlen(v);
	if (len > PROP_VALUE_MAX)
		len = PROP_VALUE_MAX;
	memcpy(value, v, len);
	value[len] = '\0';
	return (int)len;
}

/*
 * bionic: volatile int *__errno(void)
 * glibc/musl only expose __errno_location(); bionic's errno.h expands errno
 * to (*__errno()). Same storage, so the callers and libc agree.
 */
volatile int *__errno(void)
{
	return (volatile int *)__errno_location();
}

/*
 * bionic: int __open_2(const char *path, int flags)
 * Fortify variant of open() used when no mode argument is needed. bionic
 * treats O_CREAT/O_TMPFILE without a mode as an error, so mirror that.
 */
int __open_2(const char *path, int flags)
{
	if (!path) {
		errno = EFAULT;
		return -1;
	}
	if (flags & (O_CREAT | O_TMPFILE)) {
		errno = EINVAL;
		return -1;
	}
	return open(path, flags);
}
