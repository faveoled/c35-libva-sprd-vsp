/* SPDX-License-Identifier: MIT */
/*
 * Dynamic-loaded Headless EGL + OpenGL ES 3.1 Compute backend for Mali-G57 (Panfrost).
 * Valhall-optimized v2 shaders:
 *   - CDEF Pass 1 (cdef_dir): 1 thread / 8x8 block, zero dynamic arrays (no TLS spill!)
 *   - CDEF Pass 2 (cdef_filter): 64 threads / 8x8 block, coalesced 4-byte uint stores
 *   - Wiener Pass 1 (wiener_h): 4 px / thread, register-only, zero shared memory/barriers
 *   - Wiener Pass 2 (wiener_v): 4x4 px / thread, sliding ivec4 window, zero shared/barriers
 *   - DMA-BUF system-uncached -> EGLImage zero-copy probe
 */

#define _GNU_SOURCE
#include "gles_compute.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>

/* ---------- Minimal EGL / GLES 3.1 / GBM ABI Definitions ---------- */

typedef int32_t  EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef void    *EGLDisplay;
typedef void    *EGLConfig;
typedef void    *EGLContext;
typedef void    *EGLSurface;
typedef void    *EGLClientBuffer;
typedef void    *EGLImageKHR;
typedef void    *EGLNativeDisplayType;

typedef unsigned int   GLenum;
typedef unsigned char  GLboolean;
typedef unsigned int   GLbitfield;
typedef int32_t        GLint;
typedef uint32_t       GLuint;
typedef int32_t        GLsizei;
typedef char           GLchar;
typedef intptr_t       GLintptr;
typedef intptr_t       GLsizeiptr;
typedef unsigned char  GLubyte;

#define EGL_FALSE                       0
#define EGL_TRUE                        1
#define EGL_NONE                        0x3038
#define EGL_NO_CONTEXT                  ((EGLContext)0)
#define EGL_NO_DISPLAY                  ((EGLDisplay)0)
#define EGL_NO_SURFACE                  ((EGLSurface)0)
#define EGL_NO_IMAGE_KHR                ((EGLImageKHR)0)
#define EGL_RENDERABLE_TYPE             0x3040
#define EGL_OPENGL_ES2_BIT              0x0004
#define EGL_OPENGL_ES3_BIT              0x0040
#define EGL_OPENGL_ES_API               0x30A0
#define EGL_CONTEXT_MAJOR_VERSION       0x3098
#define EGL_CONTEXT_MINOR_VERSION       0x30FB
#define EGL_EXTENSIONS                  0x3055
#define EGL_WIDTH                       0x3057
#define EGL_HEIGHT                      0x3056
#define EGL_PLATFORM_GBM_KHR            0x31D7
#define EGL_PLATFORM_SURFACELESS_MESA   0x31DD
#define EGL_LINUX_DMA_BUF_EXT           0x3270
#define EGL_LINUX_DRM_FOURCC_EXT        0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT       0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT   0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT    0x3274

#define GL_VENDOR                           0x1F00
#define GL_RENDERER                         0x1F01
#define GL_VERSION                          0x1F02
#define GL_EXTENSIONS                       0x1F03
#define GL_TEXTURE_2D                       0x0DE1
#define GL_TEXTURE0                         0x84C0
#define GL_TEXTURE_MAG_FILTER               0x2800
#define GL_TEXTURE_MIN_FILTER               0x2801
#define GL_TEXTURE_WRAP_S                   0x2802
#define GL_TEXTURE_WRAP_T                   0x2803
#define GL_NEAREST                          0x2600
#define GL_CLAMP_TO_EDGE                    0x812F
#define GL_COMPUTE_SHADER                   0x91B9
#define GL_COMPILE_STATUS                   0x8B81
#define GL_LINK_STATUS                      0x8B82
#define GL_SHADER_STORAGE_BUFFER            0x90D2
#define GL_STATIC_DRAW                      0x88E4
#define GL_DYNAMIC_DRAW                     0x88E8
#define GL_DYNAMIC_COPY                     0x88EA
#define GL_MAP_READ_BIT                     0x0001
#define GL_MAP_WRITE_BIT                    0x0002
#define GL_SHADER_STORAGE_BARRIER_BIT       0x00002000
#define GL_BUFFER_UPDATE_BARRIER_BIT        0x00000200
#define GL_MAX_COMPUTE_WORK_GROUP_COUNT     0x91BE
#define GL_MAX_COMPUTE_WORK_GROUP_SIZE      0x91BF
#define GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS 0x90EB
#define GL_MAX_COMPUTE_SHARED_MEMORY_SIZE   0x8262

struct gbm_device;
typedef struct gbm_device *(*fn_gbm_create_device)(int fd);
typedef void (*fn_gbm_device_destroy)(struct gbm_device *gbm);

typedef EGLDisplay (*fn_eglGetDisplay)(EGLNativeDisplayType);
typedef EGLDisplay (*fn_eglGetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
typedef EGLBoolean (*fn_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
typedef EGLBoolean (*fn_eglTerminate)(EGLDisplay);
typedef EGLBoolean (*fn_eglBindAPI)(EGLenum);
typedef EGLBoolean (*fn_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLContext (*fn_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLBoolean (*fn_eglDestroyContext)(EGLDisplay, EGLContext);
typedef EGLBoolean (*fn_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef const char *(*fn_eglQueryString)(EGLDisplay, EGLint);
typedef EGLint (*fn_eglGetError)(void);
typedef void *(*fn_eglGetProcAddress)(const char *);
typedef EGLImageKHR (*fn_eglCreateImageKHR)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
typedef EGLBoolean (*fn_eglDestroyImageKHR)(EGLDisplay, EGLImageKHR);

typedef GLenum (*fn_glGetError)(void);
typedef const GLubyte *(*fn_glGetString)(GLenum);
typedef void (*fn_glGetIntegerv)(GLenum, GLint *);
typedef void (*fn_glGetIntegeri_v)(GLenum, GLuint, GLint *);
typedef GLuint (*fn_glCreateShader)(GLenum);
typedef void (*fn_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void (*fn_glCompileShader)(GLuint);
typedef void (*fn_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef void (*fn_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*fn_glDeleteShader)(GLuint);
typedef GLuint (*fn_glCreateProgram)(void);
typedef void (*fn_glAttachShader)(GLuint, GLuint);
typedef void (*fn_glLinkProgram)(GLuint);
typedef void (*fn_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void (*fn_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*fn_glUseProgram)(GLuint);
typedef void (*fn_glDeleteProgram)(GLuint);
typedef GLint (*fn_glGetUniformLocation)(GLuint, const GLchar *);
typedef void (*fn_glUniform1i)(GLint, GLint);
typedef void (*fn_glGenBuffers)(GLsizei, GLuint *);
typedef void (*fn_glDeleteBuffers)(GLsizei, const GLuint *);
typedef void (*fn_glBindBuffer)(GLenum, GLuint);
typedef void (*fn_glBindBufferBase)(GLenum, GLuint, GLuint);
typedef void (*fn_glBufferData)(GLenum, GLsizeiptr, const void *, GLenum);
typedef void (*fn_glBufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *);
typedef void *(*fn_glMapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
typedef GLboolean (*fn_glUnmapBuffer)(GLenum);
typedef void (*fn_glDispatchCompute)(GLuint, GLuint, GLuint);
typedef void (*fn_glMemoryBarrier)(GLbitfield);
typedef void (*fn_glFinish)(void);
typedef void (*fn_glFlush)(void);
typedef void (*fn_glGenTextures)(GLsizei, GLuint *);
typedef void (*fn_glDeleteTextures)(GLsizei, const GLuint *);
typedef void (*fn_glActiveTexture)(GLenum);
typedef void (*fn_glBindTexture)(GLenum, GLuint);
typedef void (*fn_glTexParameteri)(GLenum, GLenum, GLint);
typedef void (*fn_glEGLImageTargetTexture2DOES)(GLenum, EGLImageKHR);

struct gpu_ctx {
	void *egl_so;
	void *gles_so;
	void *gbm_so;
	int drm_fd;
	struct gbm_device *gbm_dev;
	EGLDisplay dpy;
	EGLContext egl_ctx;

	fn_eglGetDisplay eglGetDisplay;
	fn_eglGetPlatformDisplayEXT eglGetPlatformDisplayEXT;
	fn_eglInitialize eglInitialize;
	fn_eglTerminate eglTerminate;
	fn_eglBindAPI eglBindAPI;
	fn_eglChooseConfig eglChooseConfig;
	fn_eglCreateContext eglCreateContext;
	fn_eglDestroyContext eglDestroyContext;
	fn_eglMakeCurrent eglMakeCurrent;
	fn_eglQueryString eglQueryString;
	fn_eglGetError eglGetError;
	fn_eglGetProcAddress eglGetProcAddress;
	fn_eglCreateImageKHR eglCreateImageKHR;
	fn_eglDestroyImageKHR eglDestroyImageKHR;

	fn_gbm_create_device gbm_create_device;
	fn_gbm_device_destroy gbm_device_destroy;

	fn_glGetError glGetError;
	fn_glGetString glGetString;
	fn_glGetIntegerv glGetIntegerv;
	fn_glGetIntegeri_v glGetIntegeri_v;
	fn_glCreateShader glCreateShader;
	fn_glShaderSource glShaderSource;
	fn_glCompileShader glCompileShader;
	fn_glGetShaderiv glGetShaderiv;
	fn_glGetShaderInfoLog glGetShaderInfoLog;
	fn_glDeleteShader glDeleteShader;
	fn_glCreateProgram glCreateProgram;
	fn_glAttachShader glAttachShader;
	fn_glLinkProgram glLinkProgram;
	fn_glGetProgramiv glGetProgramiv;
	fn_glGetProgramInfoLog glGetProgramInfoLog;
	fn_glUseProgram glUseProgram;
	fn_glDeleteProgram glDeleteProgram;
	fn_glGetUniformLocation glGetUniformLocation;
	fn_glUniform1i glUniform1i;
	fn_glGenBuffers glGenBuffers;
	fn_glDeleteBuffers glDeleteBuffers;
	fn_glBindBuffer glBindBuffer;
	fn_glBindBufferBase glBindBufferBase;
	fn_glBufferData glBufferData;
	fn_glBufferSubData glBufferSubData;
	fn_glMapBufferRange glMapBufferRange;
	fn_glUnmapBuffer glUnmapBuffer;
	fn_glDispatchCompute glDispatchCompute;
	fn_glMemoryBarrier glMemoryBarrier;
	fn_glFinish glFinish;
	fn_glFlush glFlush;
	fn_glGenTextures glGenTextures;
	fn_glDeleteTextures glDeleteTextures;
	fn_glActiveTexture glActiveTexture;
	fn_glBindTexture glBindTexture;
	fn_glTexParameteri glTexParameteri;
	fn_glEGLImageTargetTexture2DOES glEGLImageTargetTexture2DOES;

	GLuint prog_cdef_dir;
	GLuint prog_cdef_flt;
	GLuint prog_wiener_h;
	GLuint prog_wiener_v;
	GLuint prog_wiener_h_tex;

	bool has_dmabuf_import;
	bool has_egl_image;
};

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* ---------- Valhall-Optimized Shaders (ZERO dynamic local arrays = ZERO TLS) ---------- */

/*
 * CDEF Pass 1: 1 thread per 8x8 block (16x4 = 64 blocks/WG).
 * Loads 8x8 block via 16 uint loads, computes all 8 direction costs purely in
 * SSA registers (no indexed local array!), writes (best_dir | (var << 4)).
 */
static const char *SHADER_CDEF_DIR_SRC =
"#version 310 es\n"
"layout(local_size_x = 16, local_size_y = 4, local_size_z = 1) in;\n"
"\n"
"layout(std430, binding = 0) readonly buffer SrcBuf { uint src_u32[]; };\n"
"layout(std430, binding = 1) writeonly buffer DirBuf { uint dir_var[]; };\n"
"layout(std430, binding = 2) readonly buffer ParamBuf { uint sb_params[]; };\n"
"\n"
"uniform int u_width;\n"
"uniform int u_height;\n"
"uniform int u_stride_u32;\n"
"uniform int u_sb_cols;\n"
"uniform int u_blk_cols;\n"
"uniform int u_blk_rows;\n"
"\n"
"ivec4 unpack4(uint w) {\n"
"    return ivec4(int(w & 0xFFu), int((w >> 8u) & 0xFFu),\n"
"                 int((w >> 16u) & 0xFFu), int((w >> 24u) & 0xFFu)) - ivec4(128);\n"
"}\n"
"\n"
"void main() {\n"
"    int bix = int(gl_GlobalInvocationID.x);\n"
"    int biy = int(gl_GlobalInvocationID.y);\n"
"    if (bix >= u_blk_cols || biy >= u_blk_rows) return;\n"
"\n"
"    uint pword = sb_params[(biy >> 3) * u_sb_cols + (bix >> 3)];\n"
"    if ((pword & 0xFFFFu) == 0u) {\n"
"        dir_var[biy * u_blk_cols + bix] = 0u;\n"
"        return;\n"
"    }\n"
"\n"
"    int bx2 = bix * 2;\n"
"    int by = biy * 8;\n"
"    /* Load 8 rows x 2 uints = 16 coalesced loads */\n"
"    int y0 = min(by + 0, u_height - 1); uint w0a = src_u32[y0 * u_stride_u32 + bx2]; uint w0b = src_u32[y0 * u_stride_u32 + bx2 + 1];\n"
"    int y1 = min(by + 1, u_height - 1); uint w1a = src_u32[y1 * u_stride_u32 + bx2]; uint w1b = src_u32[y1 * u_stride_u32 + bx2 + 1];\n"
"    int y2 = min(by + 2, u_height - 1); uint w2a = src_u32[y2 * u_stride_u32 + bx2]; uint w2b = src_u32[y2 * u_stride_u32 + bx2 + 1];\n"
"    int y3 = min(by + 3, u_height - 1); uint w3a = src_u32[y3 * u_stride_u32 + bx2]; uint w3b = src_u32[y3 * u_stride_u32 + bx2 + 1];\n"
"    int y4 = min(by + 4, u_height - 1); uint w4a = src_u32[y4 * u_stride_u32 + bx2]; uint w4b = src_u32[y4 * u_stride_u32 + bx2 + 1];\n"
"    int y5 = min(by + 5, u_height - 1); uint w5a = src_u32[y5 * u_stride_u32 + bx2]; uint w5b = src_u32[y5 * u_stride_u32 + bx2 + 1];\n"
"    int y6 = min(by + 6, u_height - 1); uint w6a = src_u32[y6 * u_stride_u32 + bx2]; uint w6b = src_u32[y6 * u_stride_u32 + bx2 + 1];\n"
"    int y7 = min(by + 7, u_height - 1); uint w7a = src_u32[y7 * u_stride_u32 + bx2]; uint w7b = src_u32[y7 * u_stride_u32 + bx2 + 1];\n"
"\n"
"    /* Unpack rows into SSA ivec4 registers */\n"
"    ivec4 r0a = unpack4(w0a), r0b = unpack4(w0b);\n"
"    ivec4 r1a = unpack4(w1a), r1b = unpack4(w1b);\n"
"    ivec4 r2a = unpack4(w2a), r2b = unpack4(w2b);\n"
"    ivec4 r3a = unpack4(w3a), r3b = unpack4(w3b);\n"
"    ivec4 r4a = unpack4(w4a), r4b = unpack4(w4b);\n"
"    ivec4 r5a = unpack4(w5a), r5b = unpack4(w5b);\n"
"    ivec4 r6a = unpack4(w6a), r6b = unpack4(w6b);\n"
"    ivec4 r7a = unpack4(w7a), r7b = unpack4(w7b);\n"
"\n"
"    /* Dir 2 (horizontal) & Dir 6 (vertical) */\n"
"    int h0 = r0a.x+r0a.y+r0a.z+r0a.w+r0b.x+r0b.y+r0b.z+r0b.w;\n"
"    int h1 = r1a.x+r1a.y+r1a.z+r1a.w+r1b.x+r1b.y+r1b.z+r1b.w;\n"
"    int h2 = r2a.x+r2a.y+r2a.z+r2a.w+r2b.x+r2b.y+r2b.z+r2b.w;\n"
"    int h3 = r3a.x+r3a.y+r3a.z+r3a.w+r3b.x+r3b.y+r3b.z+r3b.w;\n"
"    int h4 = r4a.x+r4a.y+r4a.z+r4a.w+r4b.x+r4b.y+r4b.z+r4b.w;\n"
"    int h5 = r5a.x+r5a.y+r5a.z+r5a.w+r5b.x+r5b.y+r5b.z+r5b.w;\n"
"    int h6 = r6a.x+r6a.y+r6a.z+r6a.w+r6b.x+r6b.y+r6b.z+r6b.w;\n"
"    int h7 = r7a.x+r7a.y+r7a.z+r7a.w+r7b.x+r7b.y+r7b.z+r7b.w;\n"
"    int c2 = (h0*h0 + h1*h1 + h2*h2 + h3*h3 + h4*h4 + h5*h5 + h6*h6 + h7*h7) * 105;\n"
"\n"
"    ivec4 va = r0a+r1a+r2a+r3a+r4a+r5a+r6a+r7a;\n"
"    ivec4 vb = r0b+r1b+r2b+r3b+r4b+r5b+r6b+r7b;\n"
"    ivec4 va2 = va*va, vb2 = vb*vb;\n"
"    int c6 = (va2.x+va2.y+va2.z+va2.w+vb2.x+vb2.y+vb2.z+vb2.w) * 105;\n"
"\n"
"    /* Dir 0 (45 deg: bin = y + x, 0..14) */\n"
"    int s0 = r0a.x;\n"
"    int s1 = r0a.y + r1a.x;\n"
"    int s2 = r0a.z + r1a.y + r2a.x;\n"
"    int s3 = r0a.w + r1a.z + r2a.y + r3a.x;\n"
"    int s4 = r0b.x + r1a.w + r2a.z + r3a.y + r4a.x;\n"
"    int s5 = r0b.y + r1b.x + r2a.w + r3a.z + r4a.y + r5a.x;\n"
"    int s6 = r0b.z + r1b.y + r2b.x + r3a.w + r4a.z + r5a.y + r6a.x;\n"
"    int s7 = r0b.w + r1b.z + r2b.y + r3b.x + r4a.w + r5a.z + r6a.y + r7a.x;\n"
"    int s8 = r1b.w + r2b.z + r3b.y + r4b.x + r5a.w + r6a.z + r7a.y;\n"
"    int s9 = r2b.w + r3b.z + r4b.y + r5b.x + r6a.w + r7a.z;\n"
"    int s10 = r3b.w + r4b.z + r5b.y + r6b.x + r7a.w;\n"
"    int s11 = r4b.w + r5b.z + r6b.y + r7b.x;\n"
"    int s12 = r5b.w + r6b.z + r7b.y;\n"
"    int s13 = r6b.w + r7b.z;\n"
"    int s14 = r7b.w;\n"
"    int c0 = s7*s7*105 + (s0*s0+s14*s14)*840 + (s1*s1+s13*s13)*420 + (s2*s2+s12*s12)*280 +\n"
"             (s3*s3+s11*s11)*210 + (s4*s4+s10*s10)*168 + (s5*s5+s9*s9)*140 + (s6*s6+s8*s8)*120;\n"
"\n"
"    /* Dir 4 (135 deg: bin = 7 + y - x, 0..14) */\n"
"    s0 = r0b.w;\n"
"    s1 = r0b.z + r1b.w;\n"
"    s2 = r0b.y + r1b.z + r2b.w;\n"
"    s3 = r0b.x + r1b.y + r2b.z + r3b.w;\n"
"    s4 = r0a.w + r1b.x + r2b.y + r3b.z + r4b.w;\n"
"    s5 = r0a.z + r1a.w + r2b.x + r3b.y + r4b.z + r5b.w;\n"
"    s6 = r0a.y + r1a.z + r2a.w + r3b.x + r4b.y + r5b.z + r6b.w;\n"
"    s7 = r0a.x + r1a.y + r2a.z + r3a.w + r4b.x + r5b.y + r6b.z + r7b.w;\n"
"    s8 = r1a.x + r2a.y + r3a.z + r4a.w + r5b.x + r6b.y + r7b.z;\n"
"    s9 = r2a.x + r3a.y + r4a.z + r5a.w + r6b.x + r7b.y;\n"
"    s10 = r3a.x + r4a.y + r5a.z + r6a.w + r7b.x;\n"
"    s11 = r4a.x + r5a.y + r6a.z + r7a.w;\n"
"    s12 = r5a.x + r6a.y + r7a.z;\n"
"    s13 = r6a.x + r7a.y;\n"
"    s14 = r7a.x;\n"
"    int c4 = s7*s7*105 + (s0*s0+s14*s14)*840 + (s1*s1+s13*s13)*420 + (s2*s2+s12*s12)*280 +\n"
"             (s3*s3+s11*s11)*210 + (s4*s4+s10*s10)*168 + (s5*s5+s9*s9)*140 + (s6*s6+s8*s8)*120;\n"
"\n"
"    /* Horizontal pairs per row for Dir 1 & Dir 3 (x>>1 bins) */\n"
"    ivec4 q0 = ivec4(r0a.x+r0a.y, r0a.z+r0a.w, r0b.x+r0b.y, r0b.z+r0b.w);\n"
"    ivec4 q1 = ivec4(r1a.x+r1a.y, r1a.z+r1a.w, r1b.x+r1b.y, r1b.z+r1b.w);\n"
"    ivec4 q2 = ivec4(r2a.x+r2a.y, r2a.z+r2a.w, r2b.x+r2b.y, r2b.z+r2b.w);\n"
"    ivec4 q3 = ivec4(r3a.x+r3a.y, r3a.z+r3a.w, r3b.x+r3b.y, r3b.z+r3b.w);\n"
"    ivec4 q4 = ivec4(r4a.x+r4a.y, r4a.z+r4a.w, r4b.x+r4b.y, r4b.z+r4b.w);\n"
"    ivec4 q5 = ivec4(r5a.x+r5a.y, r5a.z+r5a.w, r5b.x+r5b.y, r5b.z+r5b.w);\n"
"    ivec4 q6 = ivec4(r6a.x+r6a.y, r6a.z+r6a.w, r6b.x+r6b.y, r6b.z+r6b.w);\n"
"    ivec4 q7 = ivec4(r7a.x+r7a.y, r7a.z+r7a.w, r7b.x+r7b.y, r7b.z+r7b.w);\n"
"\n"
"    /* Dir 1: bin = y + (x>>1), 0..10 */\n"
"    s0 = q0.x;\n"
"    s1 = q0.y + q1.x;\n"
"    s2 = q0.z + q1.y + q2.x;\n"
"    s3 = q0.w + q1.z + q2.y + q3.x;\n"
"    s4 = q1.w + q2.z + q3.y + q4.x;\n"
"    s5 = q2.w + q3.z + q4.y + q5.x;\n"
"    s6 = q3.w + q4.z + q5.y + q6.x;\n"
"    s7 = q4.w + q5.z + q6.y + q7.x;\n"
"    s8 = q5.w + q6.z + q7.y;\n"
"    s9 = q6.w + q7.z;\n"
"    s10 = q7.w;\n"
"    int c1 = (s0*s0+s10*s10)*420 + (s1*s1+s9*s9)*210 + (s2*s2+s8*s8)*140 +\n"
"             (s3*s3+s4*s4+s5*s5+s6*s6+s7*s7)*105;\n"
"\n"
"    /* Dir 3: bin = 3 + y - (x>>1), 0..10 */\n"
"    s0 = q0.w;\n"
"    s1 = q0.z + q1.w;\n"
"    s2 = q0.y + q1.z + q2.w;\n"
"    s3 = q0.x + q1.y + q2.z + q3.w;\n"
"    s4 = q1.x + q2.y + q3.z + q4.w;\n"
"    s5 = q2.x + q3.y + q4.z + q5.w;\n"
"    s6 = q3.x + q4.y + q5.z + q6.w;\n"
"    s7 = q4.x + q5.y + q6.z + q7.w;\n"
"    s8 = q5.x + q6.y + q7.z;\n"
"    s9 = q6.x + q7.y;\n"
"    s10 = q7.x;\n"
"    int c3 = (s0*s0+s10*s10)*420 + (s1*s1+s9*s9)*210 + (s2*s2+s8*s8)*140 +\n"
"             (s3*s3+s4*s4+s5*s5+s6*s6+s7*s7)*105;\n"
"\n"
"    /* Vertical pairs per col for Dir 5 & Dir 7 (y>>1 bins) */\n"
"    ivec4 p0a = r0a + r1a, p0b = r0b + r1b;\n"
"    ivec4 p1a = r2a + r3a, p1b = r2b + r3b;\n"
"    ivec4 p2a = r4a + r5a, p2b = r4b + r5b;\n"
"    ivec4 p3a = r6a + r7a, p3b = r6b + r7b;\n"
"\n"
"    /* Dir 5: bin = 3 - (y>>1) + x, 0..10 */\n"
"    s0 = p3a.x;\n"
"    s1 = p2a.x + p3a.y;\n"
"    s2 = p1a.x + p2a.y + p3a.z;\n"
"    s3 = p0a.x + p1a.y + p2a.z + p3a.w;\n"
"    s4 = p0a.y + p1a.z + p2a.w + p3b.x;\n"
"    s5 = p0a.z + p1a.w + p2b.x + p3b.y;\n"
"    s6 = p0a.w + p1b.x + p2b.y + p3b.z;\n"
"    s7 = p0b.x + p1b.y + p2b.z + p3b.w;\n"
"    s8 = p0b.y + p1b.z + p2b.w;\n"
"    s9 = p0b.z + p1b.w;\n"
"    s10 = p0b.w;\n"
"    int c5 = (s0*s0+s10*s10)*420 + (s1*s1+s9*s9)*210 + (s2*s2+s8*s8)*140 +\n"
"             (s3*s3+s4*s4+s5*s5+s6*s6+s7*s7)*105;\n"
"\n"
"    /* Dir 7: bin = (y>>1) + x, 0..10 */\n"
"    s0 = p0a.x;\n"
"    s1 = p1a.x + p0a.y;\n"
"    s2 = p2a.x + p1a.y + p0a.z;\n"
"    s3 = p3a.x + p2a.y + p1a.z + p0a.w;\n"
"    s4 = p3a.y + p2a.z + p1a.w + p0b.x;\n"
"    s5 = p3a.z + p2a.w + p1b.x + p0b.y;\n"
"    s6 = p3a.w + p2b.x + p1b.y + p0b.z;\n"
"    s7 = p3b.x + p2b.y + p1b.z + p0b.w;\n"
"    s8 = p3b.y + p2b.z + p1b.w;\n"
"    s9 = p3b.z + p2b.w;\n"
"    s10 = p3b.w;\n"
"    int c7 = (s0*s0+s10*s10)*420 + (s1*s1+s9*s9)*210 + (s2*s2+s8*s8)*140 +\n"
"             (s3*s3+s4*s4+s5*s5+s6*s6+s7*s7)*105;\n"
"\n"
"    int best_d = 0, best_c = 0;\n"
"    if (c0 > best_c) { best_c = c0; best_d = 0; }\n"
"    if (c1 > best_c) { best_c = c1; best_d = 1; }\n"
"    if (c2 > best_c) { best_c = c2; best_d = 2; }\n"
"    if (c3 > best_c) { best_c = c3; best_d = 3; }\n"
"    if (c4 > best_c) { best_c = c4; best_d = 4; }\n"
"    if (c5 > best_c) { best_c = c5; best_d = 5; }\n"
"    if (c6 > best_c) { best_c = c6; best_d = 6; }\n"
"    if (c7 > best_c) { best_c = c7; best_d = 7; }\n"
"\n"
"    int opp = (best_d + 4) & 7;\n"
"    int opp_c = (opp==0)?c0:(opp==1)?c1:(opp==2)?c2:(opp==3)?c3:(opp==4)?c4:(opp==5)?c5:(opp==6)?c6:c7;\n"
"    int var = (best_c - opp_c) >> 10;\n"
"    dir_var[biy * u_blk_cols + bix] = uint(best_d) | (uint(max(var, 0)) << 4u);\n"
"}\n";

/*
 * CDEF Pass 2: 8x8 workgroup = 64 threads per 8x8 block (100% active, zero TLS).
 */
static const char *SHADER_CDEF_FLT_SRC =
"#version 310 es\n"
"layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
"\n"
"layout(std430, binding = 0) readonly buffer SrcBuf { uint src_u32[]; };\n"
"layout(std430, binding = 1) writeonly buffer DstBuf { uint dst_u32[]; };\n"
"layout(std430, binding = 2) readonly buffer ParamBuf { uint sb_params[]; };\n"
"layout(std430, binding = 3) readonly buffer DirBuf { uint dir_var[]; };\n"
"\n"
"uniform int u_width;\n"
"uniform int u_height;\n"
"uniform int u_stride_u32;\n"
"uniform int u_sb_cols;\n"
"uniform int u_blk_cols;\n"
"\n"
"shared int s_tile[12][12];\n"
"shared uint s_out[8][8];\n"
"\n"
"const ivec2 CDEF_DIR_K1[8] = ivec2[8](\n"
"    ivec2( 1, -1), ivec2( 1,  0), ivec2( 1,  0), ivec2( 1,  0),\n"
"    ivec2( 1,  1), ivec2( 0,  1), ivec2( 0,  1), ivec2( 0,  1)\n"
");\n"
"const ivec2 CDEF_DIR_K2[8] = ivec2[8](\n"
"    ivec2( 2, -2), ivec2( 2, -1), ivec2( 2,  0), ivec2( 2,  1),\n"
"    ivec2( 2,  2), ivec2( 1,  2), ivec2( 0,  2), ivec2(-1,  2)\n"
");\n"
"\n"
"int cdef_constrain(int diff, int threshold, int damping) {\n"
"    if (threshold == 0) return 0;\n"
"    int shift = max(0, damping - findMSB(threshold));\n"
"    int adiff = abs(diff);\n"
"    int mag = min(adiff, max(0, threshold - (adiff >> shift)));\n"
"    return diff < 0 ? -mag : mag;\n"
"}\n"
"\n"
"void main() {\n"
"    int lx = int(gl_LocalInvocationID.x);\n"
"    int ly = int(gl_LocalInvocationID.y);\n"
"    int tid = ly * 8 + lx;\n"
"    int bix = int(gl_WorkGroupID.x);\n"
"    int biy = int(gl_WorkGroupID.y);\n"
"    int bx = bix * 8;\n"
"    int by = biy * 8;\n"
"\n"
"    uint pword = sb_params[(biy >> 3) * u_sb_cols + (bix >> 3)];\n"
"    int pri = int(pword & 0xFFu);\n"
"    int sec = int((pword >> 8u) & 0xFFu);\n"
"    int damping = int((pword >> 16u) & 0xFFu);\n"
"\n"
"    int gx0 = bx + lx;\n"
"    int gy0 = by + ly;\n"
"    if (pri == 0 && sec == 0) {\n"
"        if ((lx & 3) == 0 && gx0 < u_width && gy0 < u_height) {\n"
"            dst_u32[gy0 * u_stride_u32 + (gx0 >> 2)] = src_u32[gy0 * u_stride_u32 + (gx0 >> 2)];\n"
"        }\n"
"        return;\n"
"    }\n"
"\n"
"    /* Coalesced 48 uint loads cover all 12x12 pixels (12 rows x 4 u32 words) */\n"
"    if (tid < 48) {\n"
"        int ty = tid >> 2;\n"
"        int tw = tid & 3;\n"
"        int sy = by + ty - 2;\n"
"        /* Base u32 col = (bx >> 2) - 1 + tw, covering x = bx - 4 + tw*4 .. +3 */\n"
"        int ucol = (bx >> 2) - 1 + tw;\n"
"        uint w = (sy >= 0 && sy < u_height && ucol >= 0 && ucol < u_stride_u32)\n"
"                 ? src_u32[sy * u_stride_u32 + ucol] : 0u;\n"
"        bool valid_row = (sy >= 0 && sy < u_height && ucol >= 0 && ucol < u_stride_u32);\n"
"        int tx0 = tw * 4 - 2; /* maps -2..13, we store 0..11 */\n"
"        if (tx0 >= 0 && tx0 < 12) s_tile[ty][tx0] = valid_row ? int(w & 0xFFu) : -1;\n"
"        if (tx0+1 >= 0 && tx0+1 < 12) s_tile[ty][tx0+1] = valid_row ? int((w >> 8u) & 0xFFu) : -1;\n"
"        if (tx0+2 >= 0 && tx0+2 < 12) s_tile[ty][tx0+2] = valid_row ? int((w >> 16u) & 0xFFu) : -1;\n"
"        if (tx0+3 >= 0 && tx0+3 < 12) s_tile[ty][tx0+3] = valid_row ? int((w >> 24u) & 0xFFu) : -1;\n"
"    }\n"
"    barrier();\n"
"\n"
"    if (gx0 < u_width && gy0 < u_height) {\n"
"        uint dv = dir_var[biy * u_blk_cols + bix];\n"
"        int dir = int(dv & 7u);\n"
"        int var = int(dv >> 4u);\n"
"        int adj_pri = (var != 0) ? ((pri * (4 + min(var >> 6, 12)) + 8) >> 4) : 0;\n"
"        int dir_s1 = (dir + 2) & 7;\n"
"        int dir_s2 = (dir + 6) & 7;\n"
"        int pt0 = ((pri & 1) != 0) ? 3 : 4;\n"
"        int pt1 = ((pri & 1) != 0) ? 3 : 2;\n"
"\n"
"        int tx = lx + 2;\n"
"        int ty = ly + 2;\n"
"        int px = s_tile[ty][tx];\n"
"        int sum = 0;\n"
"        int min_v = px;\n"
"        int max_v = px;\n"
"\n"
"        ivec2 p1 = CDEF_DIR_K1[dir];\n"
"        ivec2 p2 = CDEF_DIR_K2[dir];\n"
"        ivec2 s1a = CDEF_DIR_K1[dir_s1], s1b = CDEF_DIR_K2[dir_s1];\n"
"        ivec2 s2a = CDEF_DIR_K1[dir_s2], s2b = CDEF_DIR_K2[dir_s2];\n"
"\n"
"        int v;\n"
"        v = s_tile[ty + p1.y][tx + p1.x]; if (v >= 0) { sum += pt0 * cdef_constrain(v - px, adj_pri, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty - p1.y][tx - p1.x]; if (v >= 0) { sum += pt0 * cdef_constrain(v - px, adj_pri, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty + s1a.y][tx + s1a.x]; if (v >= 0) { sum += 2 * cdef_constrain(v - px, sec, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty - s1a.y][tx - s1a.x]; if (v >= 0) { sum += 2 * cdef_constrain(v - px, sec, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty + s2a.y][tx + s2a.x]; if (v >= 0) { sum += 2 * cdef_constrain(v - px, sec, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty - s2a.y][tx - s2a.x]; if (v >= 0) { sum += 2 * cdef_constrain(v - px, sec, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"\n"
"        v = s_tile[ty + p2.y][tx + p2.x]; if (v >= 0) { sum += pt1 * cdef_constrain(v - px, adj_pri, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty - p2.y][tx - p2.x]; if (v >= 0) { sum += pt1 * cdef_constrain(v - px, adj_pri, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty + s1b.y][tx + s1b.x]; if (v >= 0) { sum += cdef_constrain(v - px, sec, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty - s1b.y][tx - s1b.x]; if (v >= 0) { sum += cdef_constrain(v - px, sec, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty + s2b.y][tx + s2b.x]; if (v >= 0) { sum += cdef_constrain(v - px, sec, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"        v = s_tile[ty - s2b.y][tx - s2b.x]; if (v >= 0) { sum += cdef_constrain(v - px, sec, damping); min_v = min(min_v, v); max_v = max(max_v, v); }\n"
"\n"
"        int res = px + ((8 + sum - (sum < 0 ? 1 : 0)) >> 4);\n"
"        s_out[ly][lx] = uint(clamp(res, min_v, max_v));\n"
"    } else {\n"
"        s_out[ly][lx] = 0u;\n"
"    }\n"
"    barrier();\n"
"\n"
"    if ((lx & 3) == 0 && gx0 < u_width && gy0 < u_height) {\n"
"        uint w = s_out[ly][lx] | (s_out[ly][lx+1] << 8u) | (s_out[ly][lx+2] << 16u) | (s_out[ly][lx+3] << 24u);\n"
"        dst_u32[gy0 * u_stride_u32 + (gx0 >> 2)] = w;\n"
"    }\n"
"}\n";

/*
 * Wiener Pass 1 (Horizontal 7-tap): ZERO shared memory, ZERO barriers!
 * 1 thread = 4 horizontal pixels, reads only 3 uints, outputs uvec2 (4x uint16).
 * Uses 70 padded rows per 64-row RU for bit-exact RU boundary filtering.
 */
static const char *SHADER_WIENER_H_SRC =
"#version 310 es\n"
"layout(local_size_x = 16, local_size_y = 4, local_size_z = 1) in;\n"
"\n"
"layout(std430, binding = 0) readonly buffer SrcBuf { uint src_u32[]; };\n"
"layout(std430, binding = 1) writeonly buffer MidBuf { uvec2 mid_u16x4[]; };\n"
"layout(std430, binding = 2) readonly buffer WienerBuf { ivec4 ru_taps[]; };\n"
"\n"
"uniform int u_width;\n"
"uniform int u_height;\n"
"uniform int u_stride_u32;\n"
"uniform int u_ru_cols;\n"
"uniform int u_mid_rows;\n"
"\n"
"void main() {\n"
"    int gx4 = int(gl_GlobalInvocationID.x);\n"
"    int slot = int(gl_GlobalInvocationID.y);\n"
"    if (gx4 >= u_stride_u32 || slot >= u_mid_rows) return;\n"
"\n"
"    int ruy = slot / 70;\n"
"    int ry = (slot - ruy * 70) - 3;\n"
"    int sy = clamp(ruy * 64 + ry, 0, u_height - 1);\n"
"    int ru_idx = ruy * u_ru_cols + (gx4 >> 4);\n"
"    ivec4 ht = ru_taps[ru_idx * 2];\n"
"    int enabled = ru_taps[ru_idx * 2 + 1].w;\n"
"\n"
"    int row_off = sy * u_stride_u32;\n"
"    uint wm = src_u32[row_off + gx4];\n"
"    if (enabled == 0) {\n"
"        uint p0 = wm & 0xFFu, p1 = (wm >> 8u) & 0xFFu;\n"
"        uint p2 = (wm >> 16u) & 0xFFu, p3 = (wm >> 24u) & 0xFFu;\n"
"        mid_u16x4[slot * u_stride_u32 + gx4] = uvec2(p0 | (p1 << 16u), p2 | (p3 << 16u));\n"
"        return;\n"
"    }\n"
"    uint wl = (gx4 > 0) ? src_u32[row_off + gx4 - 1] : ((wm & 0xFFu) * 0x01010101u);\n"
"    uint wr = (gx4 + 1 < u_stride_u32) ? src_u32[row_off + gx4 + 1] : (((wm >> 24u) & 0xFFu) * 0x01010101u);\n"
"\n"
"    int pm3 = int((wl >> 8u) & 0xFFu);\n"
"    int pm2 = int((wl >> 16u) & 0xFFu);\n"
"    int pm1 = int((wl >> 24u) & 0xFFu);\n"
"    int p0  = int(wm & 0xFFu);\n"
"    int p1  = int((wm >> 8u) & 0xFFu);\n"
"    int p2  = int((wm >> 16u) & 0xFFu);\n"
"    int p3  = int((wm >> 24u) & 0xFFu);\n"
"    int p4  = int(wr & 0xFFu);\n"
"    int p5  = int((wr >> 8u) & 0xFFu);\n"
"    int p6  = int((wr >> 16u) & 0xFFu);\n"
"\n"
"    ivec4 sh = ht.x * (ivec4(pm3, pm2, pm1, p0) + ivec4(p3, p4, p5, p6))\n"
"             + ht.y * (ivec4(pm2, pm1, p0, p1) + ivec4(p2, p3, p4, p5))\n"
"             + ht.z * (ivec4(pm1, p0, p1, p2) + ivec4(p1, p2, p3, p4))\n"
"             + ht.w * ivec4(p0, p1, p2, p3);\n"
"    uvec4 hv = uvec4(clamp((sh + 16388) >> 3, 0, 8191));\n"
"    mid_u16x4[slot * u_stride_u32 + gx4] = uvec2(hv.x | (hv.y << 16u), hv.z | (hv.w << 16u));\n"
"}\n";

/*
 * Wiener Pass 1 (DMA-BUF EGLImage texture input -> mid_u16x4): zero-copy input.
 */
static const char *SHADER_WIENER_H_TEX_SRC =
"#version 310 es\n"
"precision highp float;\n"
"precision highp int;\n"
"layout(local_size_x = 16, local_size_y = 4, local_size_z = 1) in;\n"
"\n"
"layout(binding = 0) uniform highp sampler2D u_src_tex;\n"
"layout(std430, binding = 1) writeonly buffer MidBuf { uvec2 mid_u16x4[]; };\n"
"layout(std430, binding = 2) readonly buffer WienerBuf { ivec4 ru_taps[]; };\n"
"\n"
"uniform int u_width;\n"
"uniform int u_height;\n"
"uniform int u_stride_u32;\n"
"uniform int u_ru_cols;\n"
"uniform int u_mid_rows;\n"
"\n"
"int px_tex(int x, int y) {\n"
"    return int(texelFetch(u_src_tex, ivec2(clamp(x, 0, u_width - 1), y), 0).r * 255.0 + 0.5);\n"
"}\n"
"\n"
"void main() {\n"
"    int gx4 = int(gl_GlobalInvocationID.x);\n"
"    int slot = int(gl_GlobalInvocationID.y);\n"
"    if (gx4 >= u_stride_u32 || slot >= u_mid_rows) return;\n"
"\n"
"    int ruy = slot / 70;\n"
"    int ry = (slot - ruy * 70) - 3;\n"
"    int sy = clamp(ruy * 64 + ry, 0, u_height - 1);\n"
"    int ru_idx = ruy * u_ru_cols + (gx4 >> 4);\n"
"    ivec4 ht = ru_taps[ru_idx * 2];\n"
"    int enabled = ru_taps[ru_idx * 2 + 1].w;\n"
"    int x = gx4 * 4;\n"
"\n"
"    int p0 = px_tex(x+0, sy), p1 = px_tex(x+1, sy), p2 = px_tex(x+2, sy), p3 = px_tex(x+3, sy);\n"
"    if (enabled == 0) {\n"
"        mid_u16x4[slot * u_stride_u32 + gx4] = uvec2(uint(p0) | (uint(p1) << 16u), uint(p2) | (uint(p3) << 16u));\n"
"        return;\n"
"    }\n"
"    int pm3 = px_tex(x-3, sy), pm2 = px_tex(x-2, sy), pm1 = px_tex(x-1, sy);\n"
"    int p4  = px_tex(x+4, sy), p5  = px_tex(x+5, sy), p6  = px_tex(x+6, sy);\n"
"    ivec4 sh = ht.x * (ivec4(pm3, pm2, pm1, p0) + ivec4(p3, p4, p5, p6))\n"
"             + ht.y * (ivec4(pm2, pm1, p0, p1) + ivec4(p2, p3, p4, p5))\n"
"             + ht.z * (ivec4(pm1, p0, p1, p2) + ivec4(p1, p2, p3, p4))\n"
"             + ht.w * ivec4(p0, p1, p2, p3);\n"
"    uvec4 hv = uvec4(clamp((sh + 16388) >> 3, 0, 8191));\n"
"    mid_u16x4[slot * u_stride_u32 + gx4] = uvec2(hv.x | (hv.y << 16u), hv.z | (hv.w << 16u));\n"
"}\n";

/*
 * Wiener Pass 2 (Vertical 7-tap): ZERO shared memory, ZERO barriers!
 * 1 thread = 4 cols x 4 rows (16 pixels!) using a 10-row sliding ivec4 window.
 */
static const char *SHADER_WIENER_V_SRC =
"#version 310 es\n"
"layout(local_size_x = 16, local_size_y = 4, local_size_z = 1) in;\n"
"\n"
"layout(std430, binding = 0) readonly buffer MidBuf { uvec2 mid_u16x4[]; };\n"
"layout(std430, binding = 1) writeonly buffer DstBuf { uint dst_u32[]; };\n"
"layout(std430, binding = 2) readonly buffer WienerBuf { ivec4 ru_taps[]; };\n"
"\n"
"uniform int u_width;\n"
"uniform int u_height;\n"
"uniform int u_stride_u32;\n"
"uniform int u_ru_cols;\n"
"\n"
"ivec4 load_mid(int slot, int gx4) {\n"
"    uvec2 u = mid_u16x4[slot * u_stride_u32 + gx4];\n"
"    return ivec4(int(u.x & 0xFFFFu), int(u.x >> 16u), int(u.y & 0xFFFFu), int(u.y >> 16u));\n"
"}\n"
"\n"
"uint pack_u8x4(ivec4 v) {\n"
"    uvec4 u = uvec4(clamp(v, 0, 255));\n"
"    return u.x | (u.y << 8u) | (u.z << 16u) | (u.w << 24u);\n"
"}\n"
"\n"
"void main() {\n"
"    int gx4 = int(gl_GlobalInvocationID.x);\n"
"    int gy0 = int(gl_GlobalInvocationID.y) * 4;\n"
"    if (gx4 >= u_stride_u32 || gy0 >= u_height) return;\n"
"\n"
"    int ruy = gy0 >> 6;\n"
"    int ly = gy0 & 63;\n"
"    int ru_idx = ruy * u_ru_cols + (gx4 >> 4);\n"
"    ivec4 vt = ru_taps[ru_idx * 2 + 1];\n"
"    int base_slot = ruy * 70 + ly;\n"
"\n"
"    if (vt.w == 0) {\n"
"        dst_u32[(gy0 + 0) * u_stride_u32 + gx4] = pack_u8x4(load_mid(base_slot + 3, gx4));\n"
"        if (gy0 + 1 < u_height) dst_u32[(gy0 + 1) * u_stride_u32 + gx4] = pack_u8x4(load_mid(base_slot + 4, gx4));\n"
"        if (gy0 + 2 < u_height) dst_u32[(gy0 + 2) * u_stride_u32 + gx4] = pack_u8x4(load_mid(base_slot + 5, gx4));\n"
"        if (gy0 + 3 < u_height) dst_u32[(gy0 + 3) * u_stride_u32 + gx4] = pack_u8x4(load_mid(base_slot + 6, gx4));\n"
"        return;\n"
"    }\n"
"\n"
"    int v0 = vt.x, v1 = vt.y, v2 = vt.z;\n"
"    int v3 = 128 - 2 * (v0 + v1 + v2);\n"
"\n"
"    ivec4 m0 = load_mid(base_slot + 0, gx4);\n"
"    ivec4 m1 = load_mid(base_slot + 1, gx4);\n"
"    ivec4 m2 = load_mid(base_slot + 2, gx4);\n"
"    ivec4 m3 = load_mid(base_slot + 3, gx4);\n"
"    ivec4 m4 = load_mid(base_slot + 4, gx4);\n"
"    ivec4 m5 = load_mid(base_slot + 5, gx4);\n"
"    ivec4 m6 = load_mid(base_slot + 6, gx4);\n"
"    ivec4 o0 = (v0*(m0+m6) + v1*(m1+m5) + v2*(m2+m4) + v3*m3 - 261120) >> 11;\n"
"    dst_u32[(gy0 + 0) * u_stride_u32 + gx4] = pack_u8x4(o0);\n"
"\n"
"    if (gy0 + 1 < u_height) {\n"
"        ivec4 m7 = load_mid(base_slot + 7, gx4);\n"
"        ivec4 o1 = (v0*(m1+m7) + v1*(m2+m6) + v2*(m3+m5) + v3*m4 - 261120) >> 11;\n"
"        dst_u32[(gy0 + 1) * u_stride_u32 + gx4] = pack_u8x4(o1);\n"
"        if (gy0 + 2 < u_height) {\n"
"            ivec4 m8 = load_mid(base_slot + 8, gx4);\n"
"            ivec4 o2 = (v0*(m2+m8) + v1*(m3+m7) + v2*(m4+m6) + v3*m5 - 261120) >> 11;\n"
"            dst_u32[(gy0 + 2) * u_stride_u32 + gx4] = pack_u8x4(o2);\n"
"            if (gy0 + 3 < u_height) {\n"
"                ivec4 m9 = load_mid(base_slot + 9, gx4);\n"
"                ivec4 o3 = (v0*(m3+m9) + v1*(m4+m8) + v2*(m5+m7) + v3*m6 - 261120) >> 11;\n"
"                dst_u32[(gy0 + 3) * u_stride_u32 + gx4] = pack_u8x4(o3);\n"
"            }\n"
"        }\n"
"    }\n"
"}\n";

/* ---------- Helpers ---------- */

#define LOAD_SYM(handle, dst, name) do { \
	*(void **)(&(dst)) = dlsym((handle), (name)); \
	if (!(dst)) { \
		fprintf(stderr, "gles_compute: missing symbol %s\n", (name)); \
		return -ENOSYS; \
	} \
} while (0)

#define LOAD_GL_SYM(ctx, dst, name) do { \
	void *_p = dlsym((ctx)->gles_so, (name)); \
	if (!_p && (ctx)->eglGetProcAddress) \
		_p = (ctx)->eglGetProcAddress((name)); \
	*(void **)(&(dst)) = _p; \
	if (!(dst)) { \
		fprintf(stderr, "gles_compute: missing GL symbol %s\n", (name)); \
		return -ENOSYS; \
	} \
} while (0)

static GLuint compile_compute_program(struct gpu_ctx *ctx, const char *src, const char *label)
{
	GLuint sh = ctx->glCreateShader(GL_COMPUTE_SHADER);
	if (!sh) {
		fprintf(stderr, "gles_compute: glCreateShader(%s) failed (err=0x%x)\n",
			label, ctx->glGetError());
		return 0;
	}
	ctx->glShaderSource(sh, 1, &src, NULL);
	ctx->glCompileShader(sh);

	GLint ok = 0;
	ctx->glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[4096];
		GLsizei len = 0;
		ctx->glGetShaderInfoLog(sh, sizeof(log) - 1, &len, log);
		log[len] = '\0';
		fprintf(stderr, "gles_compute: shader %s compile error:\n%s\n", label, log);
		ctx->glDeleteShader(sh);
		return 0;
	}

	GLuint prog = ctx->glCreateProgram();
	ctx->glAttachShader(prog, sh);
	ctx->glLinkProgram(prog);
	ctx->glDeleteShader(sh);

	ctx->glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[4096];
		GLsizei len = 0;
		ctx->glGetProgramInfoLog(prog, sizeof(log) - 1, &len, log);
		log[len] = '\0';
		fprintf(stderr, "gles_compute: program %s link error:\n%s\n", label, log);
		ctx->glDeleteProgram(prog);
		return 0;
	}
	return prog;
}

static int load_libraries(struct gpu_ctx *ctx)
{
	ctx->egl_so = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!ctx->egl_so) ctx->egl_so = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
	if (!ctx->egl_so) return -ENOENT;

	ctx->gles_so = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
	if (!ctx->gles_so) ctx->gles_so = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
	if (!ctx->gles_so) return -ENOENT;

	ctx->gbm_so = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
	if (ctx->gbm_so) {
		*(void **)(&ctx->gbm_create_device) = dlsym(ctx->gbm_so, "gbm_create_device");
		*(void **)(&ctx->gbm_device_destroy) = dlsym(ctx->gbm_so, "gbm_device_destroy");
	}

	LOAD_SYM(ctx->egl_so, ctx->eglGetDisplay, "eglGetDisplay");
	LOAD_SYM(ctx->egl_so, ctx->eglInitialize, "eglInitialize");
	LOAD_SYM(ctx->egl_so, ctx->eglTerminate, "eglTerminate");
	LOAD_SYM(ctx->egl_so, ctx->eglBindAPI, "eglBindAPI");
	LOAD_SYM(ctx->egl_so, ctx->eglChooseConfig, "eglChooseConfig");
	LOAD_SYM(ctx->egl_so, ctx->eglCreateContext, "eglCreateContext");
	LOAD_SYM(ctx->egl_so, ctx->eglDestroyContext, "eglDestroyContext");
	LOAD_SYM(ctx->egl_so, ctx->eglMakeCurrent, "eglMakeCurrent");
	LOAD_SYM(ctx->egl_so, ctx->eglQueryString, "eglQueryString");
	LOAD_SYM(ctx->egl_so, ctx->eglGetError, "eglGetError");
	LOAD_SYM(ctx->egl_so, ctx->eglGetProcAddress, "eglGetProcAddress");

	*(void **)(&ctx->eglGetPlatformDisplayEXT) = ctx->eglGetProcAddress("eglGetPlatformDisplayEXT");
	*(void **)(&ctx->eglCreateImageKHR) = ctx->eglGetProcAddress("eglCreateImageKHR");
	*(void **)(&ctx->eglDestroyImageKHR) = ctx->eglGetProcAddress("eglDestroyImageKHR");

	LOAD_GL_SYM(ctx, ctx->glGetError, "glGetError");
	LOAD_GL_SYM(ctx, ctx->glGetString, "glGetString");
	LOAD_GL_SYM(ctx, ctx->glGetIntegerv, "glGetIntegerv");
	LOAD_GL_SYM(ctx, ctx->glGetIntegeri_v, "glGetIntegeri_v");
	LOAD_GL_SYM(ctx, ctx->glCreateShader, "glCreateShader");
	LOAD_GL_SYM(ctx, ctx->glShaderSource, "glShaderSource");
	LOAD_GL_SYM(ctx, ctx->glCompileShader, "glCompileShader");
	LOAD_GL_SYM(ctx, ctx->glGetShaderiv, "glGetShaderiv");
	LOAD_GL_SYM(ctx, ctx->glGetShaderInfoLog, "glGetShaderInfoLog");
	LOAD_GL_SYM(ctx, ctx->glDeleteShader, "glDeleteShader");
	LOAD_GL_SYM(ctx, ctx->glCreateProgram, "glCreateProgram");
	LOAD_GL_SYM(ctx, ctx->glAttachShader, "glAttachShader");
	LOAD_GL_SYM(ctx, ctx->glLinkProgram, "glLinkProgram");
	LOAD_GL_SYM(ctx, ctx->glGetProgramiv, "glGetProgramiv");
	LOAD_GL_SYM(ctx, ctx->glGetProgramInfoLog, "glGetProgramInfoLog");
	LOAD_GL_SYM(ctx, ctx->glUseProgram, "glUseProgram");
	LOAD_GL_SYM(ctx, ctx->glDeleteProgram, "glDeleteProgram");
	LOAD_GL_SYM(ctx, ctx->glGetUniformLocation, "glGetUniformLocation");
	LOAD_GL_SYM(ctx, ctx->glUniform1i, "glUniform1i");
	LOAD_GL_SYM(ctx, ctx->glGenBuffers, "glGenBuffers");
	LOAD_GL_SYM(ctx, ctx->glDeleteBuffers, "glDeleteBuffers");
	LOAD_GL_SYM(ctx, ctx->glBindBuffer, "glBindBuffer");
	LOAD_GL_SYM(ctx, ctx->glBindBufferBase, "glBindBufferBase");
	LOAD_GL_SYM(ctx, ctx->glBufferData, "glBufferData");
	LOAD_GL_SYM(ctx, ctx->glBufferSubData, "glBufferSubData");
	LOAD_GL_SYM(ctx, ctx->glMapBufferRange, "glMapBufferRange");
	LOAD_GL_SYM(ctx, ctx->glUnmapBuffer, "glUnmapBuffer");
	LOAD_GL_SYM(ctx, ctx->glDispatchCompute, "glDispatchCompute");
	LOAD_GL_SYM(ctx, ctx->glMemoryBarrier, "glMemoryBarrier");
	LOAD_GL_SYM(ctx, ctx->glFinish, "glFinish");
	LOAD_GL_SYM(ctx, ctx->glFlush, "glFlush");
	LOAD_GL_SYM(ctx, ctx->glGenTextures, "glGenTextures");
	LOAD_GL_SYM(ctx, ctx->glDeleteTextures, "glDeleteTextures");
	LOAD_GL_SYM(ctx, ctx->glActiveTexture, "glActiveTexture");
	LOAD_GL_SYM(ctx, ctx->glBindTexture, "glBindTexture");
	LOAD_GL_SYM(ctx, ctx->glTexParameteri, "glTexParameteri");
	*(void **)(&ctx->glEGLImageTargetTexture2DOES) =
		ctx->eglGetProcAddress("glEGLImageTargetTexture2DOES");

	return 0;
}

int gpu_ctx_create(struct gpu_ctx **out, struct gpu_caps *caps_out, const char *drm_node)
{
	struct gpu_ctx *ctx;
	int rc;
	const char *mode = "unknown";

	if (!out) return -EINVAL;
	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) return -ENOMEM;
	ctx->drm_fd = -1;

	rc = load_libraries(ctx);
	if (rc < 0) goto err;

	const char *node = (drm_node && drm_node[0]) ? drm_node : "/dev/dri/renderD128";
	if (ctx->gbm_create_device) {
		ctx->drm_fd = open(node, O_RDWR | O_CLOEXEC);
		if (ctx->drm_fd >= 0) {
			ctx->gbm_dev = ctx->gbm_create_device(ctx->drm_fd);
			if (ctx->gbm_dev) {
				if (ctx->eglGetPlatformDisplayEXT) {
					ctx->dpy = ctx->eglGetPlatformDisplayEXT(
						EGL_PLATFORM_GBM_KHR, ctx->gbm_dev, NULL);
				} else {
					ctx->dpy = ctx->eglGetDisplay((EGLNativeDisplayType)ctx->gbm_dev);
				}
				if (ctx->dpy != EGL_NO_DISPLAY)
					mode = "EGL_PLATFORM_GBM_KHR";
			}
		}
	}

	if (ctx->dpy == EGL_NO_DISPLAY && ctx->eglGetPlatformDisplayEXT) {
		ctx->dpy = ctx->eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
		if (ctx->dpy != EGL_NO_DISPLAY)
			mode = "EGL_PLATFORM_SURFACELESS_MESA";
	}
	if (ctx->dpy == EGL_NO_DISPLAY) { rc = -ENODEV; goto err; }

	EGLint maj = 0, min = 0;
	if (!ctx->eglInitialize(ctx->dpy, &maj, &min) || !ctx->eglBindAPI(EGL_OPENGL_ES_API)) {
		rc = -EIO; goto err;
	}

	EGLConfig cfg = NULL;
	EGLint ncfg = 0;
	const EGLint cfg_attr_es3[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
	const EGLint cfg_attr_es2[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
	if (!ctx->eglChooseConfig(ctx->dpy, cfg_attr_es3, &cfg, 1, &ncfg) || ncfg == 0)
		ctx->eglChooseConfig(ctx->dpy, cfg_attr_es2, &cfg, 1, &ncfg);

	const EGLint ctx_attr[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE };
	ctx->egl_ctx = ctx->eglCreateContext(ctx->dpy, ncfg > 0 ? cfg : NULL, EGL_NO_CONTEXT, ctx_attr);
	if (ctx->egl_ctx == EGL_NO_CONTEXT) { rc = -ENOTSUP; goto err; }

	if (!ctx->eglMakeCurrent(ctx->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx->egl_ctx)) {
		rc = -EIO; goto err;
	}

	const char *egl_exts = ctx->eglQueryString(ctx->dpy, EGL_EXTENSIONS);
	const char *gl_exts = (const char *)ctx->glGetString(GL_EXTENSIONS);
	ctx->has_dmabuf_import = egl_exts && strstr(egl_exts, "EGL_EXT_image_dma_buf_import") != NULL &&
				 ctx->eglCreateImageKHR && ctx->eglDestroyImageKHR;
	ctx->has_egl_image = gl_exts && strstr(gl_exts, "GL_OES_EGL_image") != NULL &&
			     ctx->glEGLImageTargetTexture2DOES != NULL;

	ctx->prog_cdef_dir = compile_compute_program(ctx, SHADER_CDEF_DIR_SRC, "cdef_dir");
	ctx->prog_cdef_flt = compile_compute_program(ctx, SHADER_CDEF_FLT_SRC, "cdef_flt");
	ctx->prog_wiener_h = compile_compute_program(ctx, SHADER_WIENER_H_SRC, "wiener_h");
	ctx->prog_wiener_v = compile_compute_program(ctx, SHADER_WIENER_V_SRC, "wiener_v");
	if (!ctx->prog_cdef_dir || !ctx->prog_cdef_flt || !ctx->prog_wiener_h || !ctx->prog_wiener_v) {
		rc = -EIO;
		goto err;
	}
	if (ctx->has_dmabuf_import && ctx->has_egl_image) {
		ctx->prog_wiener_h_tex = compile_compute_program(ctx, SHADER_WIENER_H_TEX_SRC, "wiener_h_tex");
	}

	if (caps_out) {
		memset(caps_out, 0, sizeof(*caps_out));
		const char *v = (const char *)ctx->glGetString(GL_VENDOR);
		const char *r = (const char *)ctx->glGetString(GL_RENDERER);
		const char *ver = (const char *)ctx->glGetString(GL_VERSION);
		snprintf(caps_out->vendor, sizeof(caps_out->vendor), "%s", v ? v : "?");
		snprintf(caps_out->renderer, sizeof(caps_out->renderer), "%s", r ? r : "?");
		snprintf(caps_out->version, sizeof(caps_out->version), "%s", ver ? ver : "?");
		snprintf(caps_out->backend_mode, sizeof(caps_out->backend_mode), "%s", mode);
		for (int i = 0; i < 3; i++) {
			ctx->glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, (GLuint)i, &caps_out->max_wg_count[i]);
			ctx->glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_SIZE, (GLuint)i, &caps_out->max_wg_size[i]);
		}
		ctx->glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &caps_out->max_wg_invocations);
		ctx->glGetIntegerv(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE, &caps_out->max_shared_mem);
		caps_out->has_dmabuf_import = ctx->has_dmabuf_import;
		caps_out->has_egl_image = ctx->has_egl_image;
	}

	*out = ctx;
	return 0;

err:
	gpu_ctx_destroy(ctx);
	return rc;
}

void gpu_ctx_destroy(struct gpu_ctx *ctx)
{
	if (!ctx) return;
	if (ctx->dpy != EGL_NO_DISPLAY) {
		if (ctx->egl_ctx != EGL_NO_CONTEXT) {
			if (ctx->prog_cdef_dir) ctx->glDeleteProgram(ctx->prog_cdef_dir);
			if (ctx->prog_cdef_flt) ctx->glDeleteProgram(ctx->prog_cdef_flt);
			if (ctx->prog_wiener_h) ctx->glDeleteProgram(ctx->prog_wiener_h);
			if (ctx->prog_wiener_v) ctx->glDeleteProgram(ctx->prog_wiener_v);
			if (ctx->prog_wiener_h_tex) ctx->glDeleteProgram(ctx->prog_wiener_h_tex);
			ctx->eglMakeCurrent(ctx->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			ctx->eglDestroyContext(ctx->dpy, ctx->egl_ctx);
		}
		ctx->eglTerminate(ctx->dpy);
	}
	if (ctx->gbm_dev && ctx->gbm_device_destroy) ctx->gbm_device_destroy(ctx->gbm_dev);
	if (ctx->drm_fd >= 0) close(ctx->drm_fd);
	if (ctx->gbm_so) dlclose(ctx->gbm_so);
	if (ctx->gles_so) dlclose(ctx->gles_so);
	if (ctx->egl_so) dlclose(ctx->egl_so);
	free(ctx);
}

static uint32_t *pack_cdef_params(const struct av1_cdef_params *sb, int count)
{
	uint32_t *buf = malloc((size_t)count * sizeof(uint32_t));
	if (!buf) return NULL;
	for (int i = 0; i < count; i++) {
		buf[i] = (uint32_t)sb[i].pri_strength |
			 ((uint32_t)sb[i].sec_strength << 8) |
			 ((uint32_t)sb[i].damping << 16);
	}
	return buf;
}

static int32_t *pack_wiener_params(const struct av1_wiener_unit *ru, int count)
{
	int32_t *buf = malloc((size_t)count * 8 * sizeof(int32_t));
	if (!buf) return NULL;
	for (int i = 0; i < count; i++) {
		int h0 = ru[i].h[0], h1 = ru[i].h[1], h2 = ru[i].h[2];
		buf[i * 8 + 0] = h0;
		buf[i * 8 + 1] = h1;
		buf[i * 8 + 2] = h2;
		buf[i * 8 + 3] = 128 - 2 * (h0 + h1 + h2);
		buf[i * 8 + 4] = ru[i].v[0];
		buf[i * 8 + 5] = ru[i].v[1];
		buf[i * 8 + 6] = ru[i].v[2];
		buf[i * 8 + 7] = (int32_t)ru[i].enabled;
	}
	return buf;
}

static int alloc_dmabuf_uncached(size_t size, int *out_fd, bool *is_uncached)
{
	const char *paths[2] = { "/dev/dma_heap/system-uncached", "/dev/dma_heap/system" };
	for (int i = 0; i < 2; i++) {
		int hfd = open(paths[i], O_RDWR | O_CLOEXEC);
		if (hfd < 0) continue;
		struct dma_heap_allocation_data req;
		memset(&req, 0, sizeof(req));
		req.len = size;
		req.fd_flags = O_RDWR | O_CLOEXEC;
		if (ioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &req) == 0) {
			close(hfd);
			*out_fd = (int)req.fd;
			if (is_uncached) *is_uncached = (i == 0);
			return 0;
		}
		close(hfd);
	}
	return -ENOENT;
}

static void dispatch_cdef(struct gpu_ctx *ctx, GLuint ssbo_in, GLuint ssbo_out,
			  GLuint ssbo_params, GLuint ssbo_dir,
			  int width, int height, int sb_cols)
{
	int blk_cols = (width + 7) >> 3;
	int blk_rows = (height + 7) >> 3;

	ctx->glUseProgram(ctx->prog_cdef_dir);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_dir, "u_width"), width);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_dir, "u_height"), height);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_dir, "u_stride_u32"), width >> 2);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_dir, "u_sb_cols"), sb_cols);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_dir, "u_blk_cols"), blk_cols);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_dir, "u_blk_rows"), blk_rows);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo_in);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssbo_dir);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, ssbo_params);
	ctx->glDispatchCompute((GLuint)((blk_cols + 15) >> 4), (GLuint)((blk_rows + 3) >> 2), 1);
	ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

	ctx->glUseProgram(ctx->prog_cdef_flt);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_flt, "u_width"), width);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_flt, "u_height"), height);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_flt, "u_stride_u32"), width >> 2);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_flt, "u_sb_cols"), sb_cols);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_cdef_flt, "u_blk_cols"), blk_cols);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo_in);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssbo_out);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, ssbo_params);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, ssbo_dir);
	ctx->glDispatchCompute((GLuint)blk_cols, (GLuint)blk_rows, 1);
}

static void dispatch_wiener(struct gpu_ctx *ctx, GLuint ssbo_in, GLuint ssbo_mid_w, GLuint ssbo_out,
			    GLuint ssbo_params, int width, int height, int ru_cols, int ru_rows)
{
	int stride_u32 = width >> 2;
	int mid_rows = ru_rows * 70;

	ctx->glUseProgram(ctx->prog_wiener_h);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h, "u_width"), width);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h, "u_height"), height);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h, "u_stride_u32"), stride_u32);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h, "u_ru_cols"), ru_cols);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h, "u_mid_rows"), mid_rows);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo_in);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssbo_mid_w);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, ssbo_params);
	ctx->glDispatchCompute((GLuint)((stride_u32 + 15) >> 4), (GLuint)((mid_rows + 3) >> 2), 1);
	ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

	ctx->glUseProgram(ctx->prog_wiener_v);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_v, "u_width"), width);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_v, "u_height"), height);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_v, "u_stride_u32"), stride_u32);
	ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_v, "u_ru_cols"), ru_cols);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo_mid_w);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssbo_out);
	ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, ssbo_params);
	int gy4_rows = (height + 3) >> 2;
	ctx->glDispatchCompute((GLuint)((stride_u32 + 15) >> 4), (GLuint)((gy4_rows + 3) >> 2), 1);
}

static void readback_ssbo(struct gpu_ctx *ctx, GLuint ssbo, uint8_t *dst, size_t nbytes)
{
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
	void *p = ctx->glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)nbytes, GL_MAP_READ_BIT);
	if (p) {
		memcpy(dst, p, nbytes);
		ctx->glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
	}
}

int gpu_run_av1_bench(struct gpu_ctx *ctx,
		      int width, int height,
		      int warmup_frames, int bench_frames,
		      const uint8_t *src_frame,
		      const struct av1_cdef_params *cdef_sb,
		      const struct av1_wiener_unit *wiener_ru,
		      const uint8_t *ref_cdef,
		      const uint8_t *ref_wiener,
		      const uint8_t *ref_combined,
		      struct gpu_bench_result *res_out)
{
	if (!ctx || !res_out || (width & 7) != 0)
		return -EINVAL;

	memset(res_out, 0, sizeof(*res_out));
	size_t frame_bytes = (size_t)width * (size_t)height;
	int sb_cols = (width + 63) >> 6;
	int sb_rows = (height + 63) >> 6;
	int sb_count = sb_cols * sb_rows;
	int blk_count = ((width + 7) >> 3) * ((height + 7) >> 3);
	size_t wmid_bytes = (size_t)(sb_rows * 70) * (size_t)(width >> 2) * 8U;

	uint32_t *cdef_packed = pack_cdef_params(cdef_sb, sb_count);
	int32_t *wiener_packed = pack_wiener_params(wiener_ru, sb_count);
	uint8_t *readback = malloc(frame_bytes);
	if (!cdef_packed || !wiener_packed || !readback) {
		free(cdef_packed); free(wiener_packed); free(readback);
		return -ENOMEM;
	}

	GLuint bufs[7] = { 0 };
	ctx->glGenBuffers(7, bufs);
	GLuint ssbo_src = bufs[0];
	GLuint ssbo_mid = bufs[1];
	GLuint ssbo_dst = bufs[2];
	GLuint ssbo_cdef_p = bufs[3];
	GLuint ssbo_wiener_p = bufs[4];
	GLuint ssbo_dir = bufs[5];
	GLuint ssbo_wmid = bufs[6];

	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_src);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)frame_bytes, src_frame, GL_DYNAMIC_DRAW);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_mid);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)frame_bytes, NULL, GL_DYNAMIC_COPY);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_dst);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)frame_bytes, NULL, GL_DYNAMIC_COPY);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_cdef_p);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(sb_count * sizeof(uint32_t)),
			  cdef_packed, GL_STATIC_DRAW);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_wiener_p);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(sb_count * 8 * sizeof(int32_t)),
			  wiener_packed, GL_STATIC_DRAW);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_dir);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(blk_count * sizeof(uint32_t)),
			  NULL, GL_DYNAMIC_COPY);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_wmid);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)wmid_bytes, NULL, GL_DYNAMIC_COPY);
	ctx->glFinish();

	/* 1. Bit-exactness: CDEF */
	dispatch_cdef(ctx, ssbo_src, ssbo_mid, ssbo_cdef_p, ssbo_dir, width, height, sb_cols);
	ctx->glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
	ctx->glFinish();
	readback_ssbo(ctx, ssbo_mid, readback, frame_bytes);
	int md = 0, fx = -1, fy = -1;
	res_out->cdef_mismatches = av1_compare_frames(readback, ref_cdef, width, height, width, &md, &fx, &fy);
	res_out->cdef_bit_exact = (res_out->cdef_mismatches == 0);
	if (!res_out->cdef_bit_exact) {
		fprintf(stderr, "  [FAIL] CDEF mismatch=%zu max_diff=%d first=(%d,%d) gpu=%u ref=%u\n",
			res_out->cdef_mismatches, md, fx, fy,
			readback[fy * width + fx], ref_cdef[fy * width + fx]);
	}

	/* 2. Bit-exactness: Wiener */
	dispatch_wiener(ctx, ssbo_src, ssbo_wmid, ssbo_dst, ssbo_wiener_p, width, height, sb_cols, sb_rows);
	ctx->glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
	ctx->glFinish();
	readback_ssbo(ctx, ssbo_dst, readback, frame_bytes);
	res_out->wiener_mismatches = av1_compare_frames(readback, ref_wiener, width, height, width, &md, &fx, &fy);
	res_out->wiener_bit_exact = (res_out->wiener_mismatches == 0);
	if (!res_out->wiener_bit_exact) {
		fprintf(stderr, "  [FAIL] Wiener mismatch=%zu max_diff=%d first=(%d,%d) gpu=%u ref=%u\n",
			res_out->wiener_mismatches, md, fx, fy,
			readback[fy * width + fx], ref_wiener[fy * width + fx]);
	}

	/* 3. Bit-exactness: Combined */
	dispatch_cdef(ctx, ssbo_src, ssbo_mid, ssbo_cdef_p, ssbo_dir, width, height, sb_cols);
	ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
	dispatch_wiener(ctx, ssbo_mid, ssbo_wmid, ssbo_dst, ssbo_wiener_p, width, height, sb_cols, sb_rows);
	ctx->glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
	ctx->glFinish();
	readback_ssbo(ctx, ssbo_dst, readback, frame_bytes);
	res_out->combined_mismatches = av1_compare_frames(readback, ref_combined, width, height, width, &md, &fx, &fy);
	res_out->combined_bit_exact = (res_out->combined_mismatches == 0);

	/* Warmup (per-frame glFinish to keep GPU boosted and stay well under 500 ms watchdog) */
	for (int i = 0; i < warmup_frames; i++) {
		dispatch_cdef(ctx, ssbo_src, ssbo_mid, ssbo_cdef_p, ssbo_dir, width, height, sb_cols);
		ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
		dispatch_wiener(ctx, ssbo_mid, ssbo_wmid, ssbo_dst, ssbo_wiener_p, width, height, sb_cols, sb_rows);
		ctx->glFinish();
	}

	/* A: CDEF alone */
	double t0 = now_ms();
	for (int i = 0; i < bench_frames; i++) {
		dispatch_cdef(ctx, ssbo_src, ssbo_mid, ssbo_cdef_p, ssbo_dir, width, height, sb_cols);
		ctx->glFinish();
	}
	res_out->cdef_gpu_ms = (now_ms() - t0) / bench_frames;

	/* B: Wiener alone */
	t0 = now_ms();
	for (int i = 0; i < bench_frames; i++) {
		dispatch_wiener(ctx, ssbo_src, ssbo_wmid, ssbo_dst, ssbo_wiener_p, width, height, sb_cols, sb_rows);
		ctx->glFinish();
	}
	res_out->wiener_gpu_ms = (now_ms() - t0) / bench_frames;

	/* C: Chained CDEF -> Wiener (per-frame glFinish) */
	t0 = now_ms();
	for (int i = 0; i < bench_frames; i++) {
		dispatch_cdef(ctx, ssbo_src, ssbo_mid, ssbo_cdef_p, ssbo_dir, width, height, sb_cols);
		ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
		dispatch_wiener(ctx, ssbo_mid, ssbo_wmid, ssbo_dst, ssbo_wiener_p, width, height, sb_cols, sb_rows);
		ctx->glFinish();
	}
	res_out->combined_gpu_ms = (now_ms() - t0) / bench_frames;

	/* D: Pipelined in chunks of 4 frames (safe under Panfrost 500ms job watchdog) */
	t0 = now_ms();
	for (int i = 0; i < bench_frames; i++) {
		dispatch_cdef(ctx, ssbo_src, ssbo_mid, ssbo_cdef_p, ssbo_dir, width, height, sb_cols);
		ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
		dispatch_wiener(ctx, ssbo_mid, ssbo_wmid, ssbo_dst, ssbo_wiener_p, width, height, sb_cols, sb_rows);
		ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
		if ((i & 3) == 3 || i == bench_frames - 1)
			ctx->glFinish();
	}
	res_out->combined_pipelined_ms = (now_ms() - t0) / bench_frames;

	/* E: Upload via reused mapped BO (no INVALIDATE -> no BO leak/ENOMEM) + Compute */
	int io_frames = bench_frames > 20 ? 20 : bench_frames;
	t0 = now_ms();
	for (int i = 0; i < io_frames; i++) {
		ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_src);
		void *p = ctx->glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)frame_bytes,
						GL_MAP_WRITE_BIT);
		if (p) {
			memcpy(p, src_frame, frame_bytes);
			ctx->glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
		}
		dispatch_cdef(ctx, ssbo_src, ssbo_mid, ssbo_cdef_p, ssbo_dir, width, height, sb_cols);
		ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
		dispatch_wiener(ctx, ssbo_mid, ssbo_wmid, ssbo_dst, ssbo_wiener_p, width, height, sb_cols, sb_rows);
		ctx->glFinish();
	}
	res_out->upload_only_ms = (now_ms() - t0) / io_frames;

	/* F: Full CPU roundtrip */
	t0 = now_ms();
	for (int i = 0; i < io_frames; i++) {
		ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo_src);
		void *p = ctx->glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)frame_bytes,
						GL_MAP_WRITE_BIT);
		if (p) {
			memcpy(p, src_frame, frame_bytes);
			ctx->glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
		}
		dispatch_cdef(ctx, ssbo_src, ssbo_mid, ssbo_cdef_p, ssbo_dir, width, height, sb_cols);
		ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
		dispatch_wiener(ctx, ssbo_mid, ssbo_wmid, ssbo_dst, ssbo_wiener_p, width, height, sb_cols, sb_rows);
		ctx->glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
		ctx->glFinish();
		readback_ssbo(ctx, ssbo_dst, readback, frame_bytes);
	}
	res_out->roundtrip_map_ms = (now_ms() - t0) / io_frames;

	/* G: Zero-copy DMA-BUF system-uncached -> EGLImage -> Wiener 2-pass */
	if (ctx->prog_wiener_h_tex && ctx->has_dmabuf_import && ctx->has_egl_image) {
		int dma_fd = -1;
		bool uncached = false;
		if (alloc_dmabuf_uncached(frame_bytes, &dma_fd, &uncached) == 0) {
			void *vptr = mmap(NULL, frame_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, dma_fd, 0);
			if (vptr != MAP_FAILED) {
				memcpy(vptr, src_frame, frame_bytes);
				if (!uncached) {
					struct dma_buf_sync s = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE };
					ioctl(dma_fd, DMA_BUF_IOCTL_SYNC, &s);
				}
				const EGLint img_attrs[] = {
					EGL_WIDTH, width,
					EGL_HEIGHT, height,
					EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_R8,
					EGL_DMA_BUF_PLANE0_FD_EXT, dma_fd,
					EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
					EGL_DMA_BUF_PLANE0_PITCH_EXT, width,
					EGL_NONE
				};
				EGLImageKHR img = ctx->eglCreateImageKHR(
					ctx->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, img_attrs);
				if (img != EGL_NO_IMAGE_KHR) {
					GLuint tex = 0;
					ctx->glGenTextures(1, &tex);
					ctx->glActiveTexture(GL_TEXTURE0);
					ctx->glBindTexture(GL_TEXTURE_2D, tex);
					ctx->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
					ctx->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
					ctx->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
					ctx->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
					ctx->glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, img);

					int stride_u32 = width >> 2;
					int mid_rows = sb_rows * 70;
					int gy4_rows = (height + 3) >> 2;

					ctx->glUseProgram(ctx->prog_wiener_h_tex);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h_tex, "u_src_tex"), 0);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h_tex, "u_width"), width);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h_tex, "u_height"), height);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h_tex, "u_stride_u32"), stride_u32);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h_tex, "u_ru_cols"), sb_cols);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_h_tex, "u_mid_rows"), mid_rows);
					ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssbo_wmid);
					ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, ssbo_wiener_p);
					ctx->glDispatchCompute((GLuint)((stride_u32 + 15) >> 4), (GLuint)((mid_rows + 3) >> 2), 1);
					ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

					ctx->glUseProgram(ctx->prog_wiener_v);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_v, "u_width"), width);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_v, "u_height"), height);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_v, "u_stride_u32"), stride_u32);
					ctx->glUniform1i(ctx->glGetUniformLocation(ctx->prog_wiener_v, "u_ru_cols"), sb_cols);
					ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo_wmid);
					ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssbo_dst);
					ctx->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, ssbo_wiener_p);
					ctx->glDispatchCompute((GLuint)((stride_u32 + 15) >> 4), (GLuint)((gy4_rows + 3) >> 2), 1);
					ctx->glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
					ctx->glFinish();

					readback_ssbo(ctx, ssbo_dst, readback, frame_bytes);
					size_t dm_mm = av1_compare_frames(readback, ref_wiener, width, height, width, &md, &fx, &fy);
					if (dm_mm == 0) {
						t0 = now_ms();
						for (int i = 0; i < bench_frames; i++) {
							ctx->glUseProgram(ctx->prog_wiener_h_tex);
							ctx->glDispatchCompute((GLuint)((stride_u32 + 15) >> 4), (GLuint)((mid_rows + 3) >> 2), 1);
							ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
							ctx->glUseProgram(ctx->prog_wiener_v);
							ctx->glDispatchCompute((GLuint)((stride_u32 + 15) >> 4), (GLuint)((gy4_rows + 3) >> 2), 1);
							ctx->glFinish();
						}
						res_out->dmabuf_import_ms = (now_ms() - t0) / bench_frames;
						res_out->dmabuf_tested = true;
					} else {
						fprintf(stderr, "  [WARN] DMA-BUF EGLImage Wiener mismatch=%zu (max_diff=%d)\n",
							dm_mm, md);
					}
					ctx->glDeleteTextures(1, &tex);
					ctx->eglDestroyImageKHR(ctx->dpy, img);
				}
				munmap(vptr, frame_bytes);
			}
			close(dma_fd);
		}
	}

	ctx->glDeleteBuffers(7, bufs);
	free(cdef_packed);
	free(wiener_packed);
	free(readback);
	return 0;
}

int gpu_run_av1_loop(struct gpu_ctx *ctx,
		     int width, int height, int frames,
		     const uint8_t *src_frame,
		     const struct av1_cdef_params *cdef_sb,
		     const struct av1_wiener_unit *wiener_ru,
		     double *avg_ms_out)
{
	size_t frame_bytes = (size_t)width * (size_t)height;
	int sb_cols = (width + 63) >> 6;
	int sb_rows = (height + 63) >> 6;
	int sb_count = sb_cols * sb_rows;
	int blk_count = ((width + 7) >> 3) * ((height + 7) >> 3);
	size_t wmid_bytes = (size_t)(sb_rows * 70) * (size_t)(width >> 2) * 8U;

	uint32_t *cdef_packed = pack_cdef_params(cdef_sb, sb_count);
	int32_t *wiener_packed = pack_wiener_params(wiener_ru, sb_count);
	if (!cdef_packed || !wiener_packed) {
		free(cdef_packed); free(wiener_packed);
		return -ENOMEM;
	}

	GLuint bufs[7] = { 0 };
	ctx->glGenBuffers(7, bufs);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[0]);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)frame_bytes, src_frame, GL_DYNAMIC_DRAW);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[1]);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)frame_bytes, NULL, GL_DYNAMIC_COPY);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[2]);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)frame_bytes, NULL, GL_DYNAMIC_COPY);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[3]);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(sb_count * sizeof(uint32_t)),
			  cdef_packed, GL_STATIC_DRAW);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[4]);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(sb_count * 8 * sizeof(int32_t)),
			  wiener_packed, GL_STATIC_DRAW);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[5]);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(blk_count * sizeof(uint32_t)),
			  NULL, GL_DYNAMIC_COPY);
	ctx->glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[6]);
	ctx->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)wmid_bytes, NULL, GL_DYNAMIC_COPY);
	ctx->glFinish();

	double t0 = now_ms();
	for (int i = 0; i < frames; i++) {
		dispatch_cdef(ctx, bufs[0], bufs[1], bufs[3], bufs[5], width, height, sb_cols);
		ctx->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
		dispatch_wiener(ctx, bufs[1], bufs[6], bufs[2], bufs[4], width, height, sb_cols, sb_rows);
		ctx->glFinish();
	}
	double elapsed = now_ms() - t0;
	if (avg_ms_out) *avg_ms_out = elapsed / frames;

	ctx->glDeleteBuffers(7, bufs);
	free(cdef_packed);
	free(wiener_packed);
	return 0;
}
