// SPDX-License-Identifier: MIT
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <va/va.h>
#include <va/va_drm.h>
int main(void) {
	VADisplay d = vaGetDisplayDRM(open("/dev/dri/renderD128", O_RDWR));
	int maj, min;
	assert(d && !vaInitialize(d, &maj, &min));
	VAProfile profiles[] = {VAProfileH264High, VAProfileHEVCMain, VAProfileVP8Version0_3,
				VAProfileVP9Profile0};
	VAConfigID cfg;
	VAContextID ctx;
	for (int i = 0; i < 4; i++) {
		VAConfigAttrib a[] = {{VAConfigAttribMaxPictureWidth, 0},
				      {VAConfigAttribMaxPictureHeight, 0}};
		assert(!vaGetConfigAttributes(d, profiles[i], VAEntrypointVLD, a, 2));
		assert(a[0].value == 1920 && a[1].value == 1088);
		assert(!vaCreateConfig(d, profiles[i], VAEntrypointVLD, NULL, 0, &cfg));
		assert(vaCreateContext(d, cfg, 3840, 2160, 0, NULL, 0, &ctx) ==
		       VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
		assert(vaCreateContext(d, cfg, 1920, 1089, 0, NULL, 0, &ctx) ==
		       VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
		assert(!vaCreateContext(d, cfg, 1920, 1088, 0, NULL, 0, &ctx));
		assert(!vaDestroyContext(d, ctx));
		assert(!vaDestroyConfig(d, cfg));
	}
	assert(vaCreateConfig(d, VAProfileAV1Profile0, VAEntrypointVLD, NULL, 0, &cfg) ==
	       VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
	vaTerminate(d);
	puts("capability checks passed");
}
