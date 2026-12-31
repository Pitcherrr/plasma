// GPU presentation: EGL/GLES3 renders the decoded video (YUV->RGB), scaling and the blood
// control bar into a GL texture, exports it as a dmabuf and commits it through linux-dmabuf.
// EGL, GLES and GBM are loaded with dlopen only when this path is requested, so the default
// shm player keeps its tiny loader footprint and TTFF.  VAAPI frames are mapped to DRM_PRIME
// and imported as NV12/R8+GR88 dmabuf textures (true zero-copy) when the presentation GPU can
// import them; otherwise they are downloaded and uploaded as ordinary software frames.
#include "bp_internal.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>

#define FFNV_LOAD_FUNC(p) dlopen((p), RTLD_LAZY)
#define FFNV_SYM_FUNC(l, s) dlsym((l), (s))
#define FFNV_FREE_FUNC(l) dlclose(l)
#define FFNV_LOG_FUNC(ctx, msg, ...) ((void)(ctx))
#define FFNV_DEBUG_LOG_FUNC(ctx, msg, ...) ((void)(ctx))
#include <ffnvcodec/dynlink_loader.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <gbm.h>

#define BP_GPU_SLOTS 4
#define EGL_GL_TEXTURE_2D_KHR_LOCAL 0x30B1

typedef void (*PFN_TARGETTEX)(GLenum, void *);

// --- dynamically loaded EGL / GLES / GBM entry points ---------------------------------

static void *g_egl_lib;
static void *g_gles_lib;
static void *g_gbm_lib;

static __typeof__(&eglGetProcAddress) p_eglGetProcAddress;
static __typeof__(&eglGetPlatformDisplay) p_eglGetPlatformDisplay;
static __typeof__(&eglInitialize) p_eglInitialize;
static __typeof__(&eglBindAPI) p_eglBindAPI;
static __typeof__(&eglChooseConfig) p_eglChooseConfig;
static __typeof__(&eglCreateContext) p_eglCreateContext;
static __typeof__(&eglMakeCurrent) p_eglMakeCurrent;
static __typeof__(&eglGetError) p_eglGetError;
static __typeof__(&eglDestroyContext) p_eglDestroyContext;
static __typeof__(&eglTerminate) p_eglTerminate;
static PFNEGLCREATEIMAGEKHRPROC p_eglCreateImageKHR;
static PFNEGLDESTROYIMAGEKHRPROC p_eglDestroyImageKHR;
static PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC p_eglExportDMABUFImageQueryMESA;
static PFNEGLEXPORTDMABUFIMAGEMESAPROC p_eglExportDMABUFImageMESA;

static __typeof__(&glGetString) p_glGetString;
static __typeof__(&glGetError) p_glGetError;
static __typeof__(&glGenTextures) p_glGenTextures;
static __typeof__(&glDeleteTextures) p_glDeleteTextures;
static __typeof__(&glBindTexture) p_glBindTexture;
static __typeof__(&glTexImage2D) p_glTexImage2D;
static __typeof__(&glTexSubImage2D) p_glTexSubImage2D;
static __typeof__(&glTexParameteri) p_glTexParameteri;
static __typeof__(&glPixelStorei) p_glPixelStorei;
static __typeof__(&glActiveTexture) p_glActiveTexture;
static __typeof__(&glGenFramebuffers) p_glGenFramebuffers;
static __typeof__(&glDeleteFramebuffers) p_glDeleteFramebuffers;
static __typeof__(&glBindFramebuffer) p_glBindFramebuffer;
static __typeof__(&glFramebufferTexture2D) p_glFramebufferTexture2D;
static __typeof__(&glCheckFramebufferStatus) p_glCheckFramebufferStatus;
static __typeof__(&glViewport) p_glViewport;
static __typeof__(&glDisable) p_glDisable;
static __typeof__(&glCreateShader) p_glCreateShader;
static __typeof__(&glShaderSource) p_glShaderSource;
static __typeof__(&glCompileShader) p_glCompileShader;
static __typeof__(&glGetShaderiv) p_glGetShaderiv;
static __typeof__(&glGetShaderInfoLog) p_glGetShaderInfoLog;
static __typeof__(&glCreateProgram) p_glCreateProgram;
static __typeof__(&glAttachShader) p_glAttachShader;
static __typeof__(&glLinkProgram) p_glLinkProgram;
static __typeof__(&glGetProgramiv) p_glGetProgramiv;
static __typeof__(&glGetProgramInfoLog) p_glGetProgramInfoLog;
static __typeof__(&glUseProgram) p_glUseProgram;
static __typeof__(&glGetUniformLocation) p_glGetUniformLocation;
static __typeof__(&glUniform1i) p_glUniform1i;
static __typeof__(&glUniform1f) p_glUniform1f;
static __typeof__(&glUniform2f) p_glUniform2f;
static __typeof__(&glUniform4f) p_glUniform4f;
static __typeof__(&glGenVertexArrays) p_glGenVertexArrays;
static __typeof__(&glDeleteVertexArrays) p_glDeleteVertexArrays;
static __typeof__(&glDeleteProgram) p_glDeleteProgram;
static __typeof__(&glBindVertexArray) p_glBindVertexArray;
static __typeof__(&glDrawArrays) p_glDrawArrays;
static __typeof__(&glFinish) p_glFinish;
static __typeof__(&glClearColor) p_glClearColor;
static __typeof__(&glClear) p_glClear;
static PFN_TARGETTEX p_glEGLImageTargetTexture2DOES;

static __typeof__(&gbm_create_device) p_gbm_create_device;
static __typeof__(&gbm_device_get_backend_name) p_gbm_device_get_backend_name;

#define LOAD_REQ(handle, name)                                                          \
  do {                                                                                  \
    *(void **)(&p_##name) = dlsym((handle), #name);                                     \
    if (!p_##name) {                                                                    \
      bp_set_error("GPU libraries are missing symbol %s", #name);                       \
      return -1;                                                                        \
    }                                                                                   \
  } while (0)

static int gpu_load_libraries(void) {
  if (g_egl_lib) return 0;
  g_egl_lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!g_egl_lib) g_egl_lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
  if (!g_egl_lib) {
    bp_set_error("cannot load libEGL: %s", dlerror());
    return -1;
  }
  g_gles_lib = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
  if (!g_gles_lib) g_gles_lib = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
  if (!g_gles_lib) {
    bp_set_error("cannot load libGLESv2: %s", dlerror());
    return -1;
  }
  g_gbm_lib = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!g_gbm_lib) g_gbm_lib = dlopen("libgbm.so", RTLD_NOW | RTLD_LOCAL);
  if (!g_gbm_lib) {
    bp_set_error("cannot load libgbm: %s", dlerror());
    return -1;
  }
  LOAD_REQ(g_egl_lib, eglGetProcAddress);
  LOAD_REQ(g_egl_lib, eglGetPlatformDisplay);
  LOAD_REQ(g_egl_lib, eglInitialize);
  LOAD_REQ(g_egl_lib, eglBindAPI);
  LOAD_REQ(g_egl_lib, eglChooseConfig);
  LOAD_REQ(g_egl_lib, eglCreateContext);
  LOAD_REQ(g_egl_lib, eglMakeCurrent);
  LOAD_REQ(g_egl_lib, eglGetError);
  LOAD_REQ(g_egl_lib, eglDestroyContext);
  LOAD_REQ(g_egl_lib, eglTerminate);
  LOAD_REQ(g_gles_lib, glGetString);
  LOAD_REQ(g_gles_lib, glGetError);
  LOAD_REQ(g_gles_lib, glGenTextures);
  LOAD_REQ(g_gles_lib, glDeleteTextures);
  LOAD_REQ(g_gles_lib, glBindTexture);
  LOAD_REQ(g_gles_lib, glTexImage2D);
  LOAD_REQ(g_gles_lib, glTexSubImage2D);
  LOAD_REQ(g_gles_lib, glTexParameteri);
  LOAD_REQ(g_gles_lib, glPixelStorei);
  LOAD_REQ(g_gles_lib, glActiveTexture);
  LOAD_REQ(g_gles_lib, glGenFramebuffers);
  LOAD_REQ(g_gles_lib, glDeleteFramebuffers);
  LOAD_REQ(g_gles_lib, glBindFramebuffer);
  LOAD_REQ(g_gles_lib, glFramebufferTexture2D);
  LOAD_REQ(g_gles_lib, glCheckFramebufferStatus);
  LOAD_REQ(g_gles_lib, glViewport);
  LOAD_REQ(g_gles_lib, glDisable);
  LOAD_REQ(g_gles_lib, glCreateShader);
  LOAD_REQ(g_gles_lib, glShaderSource);
  LOAD_REQ(g_gles_lib, glCompileShader);
  LOAD_REQ(g_gles_lib, glGetShaderiv);
  LOAD_REQ(g_gles_lib, glGetShaderInfoLog);
  LOAD_REQ(g_gles_lib, glCreateProgram);
  LOAD_REQ(g_gles_lib, glAttachShader);
  LOAD_REQ(g_gles_lib, glLinkProgram);
  LOAD_REQ(g_gles_lib, glGetProgramiv);
  LOAD_REQ(g_gles_lib, glGetProgramInfoLog);
  LOAD_REQ(g_gles_lib, glUseProgram);
  LOAD_REQ(g_gles_lib, glGetUniformLocation);
  LOAD_REQ(g_gles_lib, glUniform1i);
  LOAD_REQ(g_gles_lib, glUniform1f);
  LOAD_REQ(g_gles_lib, glUniform2f);
  LOAD_REQ(g_gles_lib, glUniform4f);
  LOAD_REQ(g_gles_lib, glGenVertexArrays);
  LOAD_REQ(g_gles_lib, glDeleteVertexArrays);
  LOAD_REQ(g_gles_lib, glDeleteProgram);
  LOAD_REQ(g_gles_lib, glBindVertexArray);
  LOAD_REQ(g_gles_lib, glDrawArrays);
  LOAD_REQ(g_gles_lib, glFinish);
  LOAD_REQ(g_gles_lib, glClearColor);
  LOAD_REQ(g_gles_lib, glClear);
  LOAD_REQ(g_gbm_lib, gbm_create_device);
  LOAD_REQ(g_gbm_lib, gbm_device_get_backend_name);

  p_eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)p_eglGetProcAddress("eglCreateImageKHR");
  p_eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)p_eglGetProcAddress("eglDestroyImageKHR");
  p_eglExportDMABUFImageQueryMESA =
      (PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC)p_eglGetProcAddress("eglExportDMABUFImageQueryMESA");
  p_eglExportDMABUFImageMESA =
      (PFNEGLEXPORTDMABUFIMAGEMESAPROC)p_eglGetProcAddress("eglExportDMABUFImageMESA");
  p_glEGLImageTargetTexture2DOES =
      (PFN_TARGETTEX)p_eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!p_eglCreateImageKHR || !p_eglDestroyImageKHR || !p_eglExportDMABUFImageQueryMESA ||
      !p_eglExportDMABUFImageMESA || !p_glEGLImageTargetTexture2DOES) {
    bp_set_error("EGL driver lacks dma-buf/EGLImage extensions");
    return -1;
  }
  return 0;
}

// --- state ----------------------------------------------------------------------------

typedef struct {
  int active;
  int width, height;
  GLuint tex;
  GLuint fbo;
  EGLImage image;
  int fd;
  int stride;
  int offset;
  uint32_t fourcc;
  uint64_t modifier;
} GpuSlot;

typedef struct {
  int ready;
  int drm_fd;
  struct gbm_device *gbm;
  EGLDisplay dpy;
  EGLContext ctx;
  GLuint prog;
  GLuint vao;
  GLint u_ty, u_tuv, u_tv, u_nv12, u_rgb, u_rect, u_yoff, u_yscale, u_rv, u_gu, u_gv, u_bu;
  GLint u_ui_on, u_ui_frac, u_ui, u_quality, u_ty_size;
  GLuint tex_y, tex_uv, tex_u, tex_v, tex_rgb, tex_ui;
  int ty_w, ty_h, ty_fmt;
  int tuv_w, tuv_h, tuv_fmt;
  int tu_w, tu_h, tu_fmt;
  int tv_w, tv_h, tv_fmt;
  int trgb_w, trgb_h, trgb_fmt;
  int tui_w, tui_h, tui_fmt;
  GLuint zc_tex[2];
  EGLImage zc_img[2];
  int zc_img_count;
  AVFrame *zc_drm;
  int zero_copy_state; // 0 unknown, 1 supported, -1 unsupported on this GPU
  int last_zero_copy;
  GpuSlot slots[BP_GPU_SLOTS];
  struct SwsContext *sws;
  int sws_w, sws_h, sws_fmt;
  uint8_t *rgb_buf;
  size_t rgb_cap;
  uint8_t *pack_buf;
  size_t pack_cap;
  AVFrame *sw_tmp;
  // NVIDIA CUDA-GL interop for NVDEC frames (loaded lazily on the first CUDA frame).
  int cuda_state; // 0 unknown, 1 ready, -1 unsupported
  CudaFunctions *cu;
  CUdevice cu_dev;
  CUcontext cu_ctx;
  CUstream cu_stream;
  CUgraphicsResource cu_res[2];
  GLuint cu_tex[2];
  int cu_w, cu_h;
  int cu_registered;
} BpGpu;

static BpGpu g_gpu;

// Blood-owned quality scaler shader + mode (persists across bp_gpu_init's memset).
static char *g_scaler_src = NULL;
static int g_scaler_quality = 0;

// --- EGL candidate probing ------------------------------------------------------------

typedef struct {
  int drm_fd;
  struct gbm_device *gbm;
  EGLDisplay dpy;
  EGLContext ctx;
  uint32_t fourcc;
  uint64_t modifier;
  int strong;
} GpuCandidate;

static void candidate_bye(GpuCandidate *c) {
  if (c->dpy) {
    if (c->ctx) {
      p_eglMakeCurrent(c->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      p_eglDestroyContext(c->dpy, c->ctx);
    }
    p_eglTerminate(c->dpy);
  }
  if (c->drm_fd >= 0) close(c->drm_fd);
  memset(c, 0, sizeof(*c));
  c->drm_fd = -1;
}

// Try one render node: create EGL+ES3, render a dummy GL texture, export dmabuf metadata and
// check it against the compositor's advertised formats/modifiers.
static int candidate_probe(const char *node, GpuCandidate *c) {
  memset(c, 0, sizeof(*c));
  c->drm_fd = open(node, O_RDWR | O_CLOEXEC);
  if (c->drm_fd < 0) return 0;
  c->gbm = p_gbm_create_device(c->drm_fd);
  if (!c->gbm) {
    candidate_bye(c);
    return 0;
  }
  c->dpy = p_eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, c->gbm, NULL);
  if (c->dpy == EGL_NO_DISPLAY) {
    candidate_bye(c);
    return 0;
  }
  EGLint maj = 0, min = 0;
  if (!p_eglInitialize(c->dpy, &maj, &min)) {
    candidate_bye(c);
    return 0;
  }
  if (!p_eglBindAPI(EGL_OPENGL_ES_API)) {
    candidate_bye(c);
    return 0;
  }
  EGLint cfgattr[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE,
                      EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                      EGL_BLUE_SIZE, 8, EGL_NONE};
  EGLConfig cfg;
  EGLint n = 0;
  if (!p_eglChooseConfig(c->dpy, cfgattr, &cfg, 1, &n) || n < 1) {
    candidate_bye(c);
    return 0;
  }
  EGLint ctxattr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
  c->ctx = p_eglCreateContext(c->dpy, cfg, EGL_NO_CONTEXT, ctxattr);
  if (c->ctx == EGL_NO_CONTEXT || !p_eglMakeCurrent(c->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c->ctx)) {
    candidate_bye(c);
    return 0;
  }
  // Render a tiny GL texture and export it to learn this GPU's dmabuf fourcc + modifier.
  GLuint tex = 0, fbo = 0;
  p_glGenTextures(1, &tex);
  p_glBindTexture(GL_TEXTURE_2D, tex);
  p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  p_glGenFramebuffers(1, &fbo);
  p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  p_glViewport(0, 0, 64, 64);
  p_glClearColor(0, 0, 0, 1);
  p_glClear(GL_COLOR_BUFFER_BIT);
  p_glFinish();
  EGLImage img = p_eglCreateImageKHR(c->dpy, c->ctx, EGL_GL_TEXTURE_2D_KHR_LOCAL,
                                     (EGLClientBuffer)(intptr_t)tex, NULL);
  int ok = 0;
  if (img) {
    EGLuint64KHR mod = 0;
    int fourcc_i = 0, planes_i = 0;
    EGLBoolean q = p_eglExportDMABUFImageQueryMESA(c->dpy, img, &fourcc_i, &planes_i, &mod);
    if (q && planes_i == 1) {
      c->fourcc = (uint32_t)fourcc_i;
      c->modifier = (uint64_t)mod;
      int fds[4] = {-1, -1, -1, -1};
      EGLint strides[4] = {0}, offs[4] = {0};
      if (p_eglExportDMABUFImageMESA(c->dpy, img, fds, strides, offs)) {
        for (int i = 0; i < 4; i++)
          if (fds[i] >= 0) close(fds[i]);
        if (bp_window_dmabuf_supported(c->fourcc, c->modifier)) {
          c->strong = (c->modifier != DRM_FORMAT_MOD_INVALID) ? 1 : 0;
          ok = 1;
        }
      }
    }
    p_eglDestroyImageKHR(c->dpy, img);
  }
  p_glDeleteFramebuffers(1, &fbo);
  p_glDeleteTextures(1, &tex);
  if (!ok) candidate_bye(c);
  return ok;
}

// --- shaders and GL helpers -----------------------------------------------------------

static const char *VS_SRC =
    "#version 300 es\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
    "  vec2 q = p[gl_VertexID];\n"
    "  v_uv = vec2((q.x + 1.0) * 0.5, (q.y + 1.0) * 0.5);\n"
    "  gl_Position = vec4(q, 0.0, 1.0);\n"
    "}\n";

static const char *FS_SRC =
    "#version 300 es\n"
    "precision highp float;\n"
    "in vec2 v_uv;\n"
    "out vec4 out_color;\n"
    "uniform sampler2D u_ty;\n"
    "uniform sampler2D u_tuv;\n"
    "uniform sampler2D u_tv;\n"
    "uniform int u_nv12;\n"
    "uniform int u_rgb;\n"
    "uniform vec4 u_rect;\n"
    "uniform float u_yoff;\n"
    "uniform float u_yscale;\n"
    "uniform float u_rv;\n"
    "uniform float u_gu;\n"
    "uniform float u_gv;\n"
    "uniform float u_bu;\n"
    "uniform int u_ui_on;\n"
    "uniform float u_ui_frac;\n"
    "uniform sampler2D u_ui;\n"
    "void main() {\n"
    "  vec3 rgb = vec3(0.0);\n"
    "  if (v_uv.x >= u_rect.x && v_uv.x <= u_rect.z && v_uv.y >= u_rect.y && v_uv.y <= u_rect.w) {\n"
    "    vec2 uv = vec2((v_uv.x - u_rect.x) / max(u_rect.z - u_rect.x, 1e-6),\n"
    "                   (v_uv.y - u_rect.y) / max(u_rect.w - u_rect.y, 1e-6));\n"
    "    if (u_rgb != 0) {\n"
    "      rgb = texture(u_ty, uv).rgb;\n"
    "    } else {\n"
    "      float y = (texture(u_ty, uv).r - u_yoff) * u_yscale;\n"
    "      float u, v;\n"
    "      if (u_nv12 != 0) {\n"
    "        vec2 c = texture(u_tuv, uv).rg - 0.5;\n"
    "        u = c.x; v = c.y;\n"
    "      } else {\n"
    "        u = texture(u_tuv, uv).r - 0.5;\n"
    "        v = texture(u_tv, uv).r - 0.5;\n"
    "      }\n"
    "      rgb = vec3(y + u_rv * v, y - u_gu * u - u_gv * v, y + u_bu * u);\n"
    "    }\n"
    "  }\n"
    "  if (u_ui_on != 0 && v_uv.y > 1.0 - u_ui_frac) {\n"
    "    vec2 uuv = vec2(v_uv.x, (v_uv.y - (1.0 - u_ui_frac)) / u_ui_frac);\n"
    "    vec4 ui = texture(u_ui, uuv);\n"
    "    rgb = ui.rgb + rgb * (1.0 - ui.a);\n"
    "  }\n"
    "  out_color = vec4(clamp(rgb, 0.0, 1.0), 1.0);\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src) {
  GLuint s = p_glCreateShader(type);
  if (!s) {
    bp_set_error("glCreateShader returned 0 (err=%x, gl=%s)", (unsigned)p_glGetError(),
                 p_glGetString(GL_VERSION) ? (const char *)p_glGetString(GL_VERSION) : "none");
    return 0;
  }
  p_glShaderSource(s, 1, &src, NULL);
  p_glCompileShader(s);
  GLint ok = 0;
  p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    memset(log, 0, sizeof(log));
    GLsizei len = 0;
    p_glGetShaderInfoLog(s, (GLsizei)(sizeof(log) - 1), &len, log);
    if (len < 0 || len > (GLsizei)(sizeof(log) - 1)) len = (GLsizei)(sizeof(log) - 1);
    log[len] = 0;
    bp_set_error("GPU %s shader compile failed (%d): %s", type == GL_VERTEX_SHADER ? "vertex" : "fragment", (int)len, log);
    return 0;
  }
  return s;
}

static int gpu_build_pipeline(void) {
  GLuint vs = compile_shader(GL_VERTEX_SHADER, VS_SRC);
  if (!vs) return -1;
  const char *fs_src = g_scaler_src ? g_scaler_src : FS_SRC;
  GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
  if (!fs) return -1;
  GLuint prog = p_glCreateProgram();
  p_glAttachShader(prog, vs);
  p_glAttachShader(prog, fs);
  p_glLinkProgram(prog);
  GLint ok = 0;
  p_glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[512];
    p_glGetProgramInfoLog(prog, sizeof(log), NULL, log);
    bp_set_error("GPU shader link failed: %s", log);
    return -1;
  }
  g_gpu.prog = prog;
  g_gpu.u_ty = p_glGetUniformLocation(prog, "u_ty");
  g_gpu.u_tuv = p_glGetUniformLocation(prog, "u_tuv");
  g_gpu.u_tv = p_glGetUniformLocation(prog, "u_tv");
  g_gpu.u_nv12 = p_glGetUniformLocation(prog, "u_nv12");
  g_gpu.u_rgb = p_glGetUniformLocation(prog, "u_rgb");
  g_gpu.u_rect = p_glGetUniformLocation(prog, "u_rect");
  g_gpu.u_yoff = p_glGetUniformLocation(prog, "u_yoff");
  g_gpu.u_yscale = p_glGetUniformLocation(prog, "u_yscale");
  g_gpu.u_rv = p_glGetUniformLocation(prog, "u_rv");
  g_gpu.u_gu = p_glGetUniformLocation(prog, "u_gu");
  g_gpu.u_gv = p_glGetUniformLocation(prog, "u_gv");
  g_gpu.u_bu = p_glGetUniformLocation(prog, "u_bu");
  g_gpu.u_ui_on = p_glGetUniformLocation(prog, "u_ui_on");
  g_gpu.u_ui_frac = p_glGetUniformLocation(prog, "u_ui_frac");
  g_gpu.u_ui = p_glGetUniformLocation(prog, "u_ui");
  g_gpu.u_quality = p_glGetUniformLocation(prog, "u_quality");
  g_gpu.u_ty_size = p_glGetUniformLocation(prog, "u_ty_size");
  p_glGenVertexArrays(1, &g_gpu.vao);
  return 0;
}

// --- output slots ---------------------------------------------------------------------

static void gpu_slot_destroy(int index) {
  GpuSlot *s = &g_gpu.slots[index];
  if (!s->active) return;
  bp_window_dmabuf_reset(index);
  if (s->fbo) p_glDeleteFramebuffers(1, &s->fbo);
  if (s->tex) p_glDeleteTextures(1, &s->tex);
  if (s->image) p_eglDestroyImageKHR(g_gpu.dpy, s->image);
  if (s->fd >= 0) close(s->fd);
  memset(s, 0, sizeof(*s));
  s->fd = -1;
}

static int gpu_slot_ensure(int index, int width, int height) {
  GpuSlot *s = &g_gpu.slots[index];
  if (s->active && s->width == width && s->height == height) return 0;
  if (s->active) gpu_slot_destroy(index);
  memset(s, 0, sizeof(*s));
  s->fd = -1;
  p_glGenTextures(1, &s->tex);
  p_glBindTexture(GL_TEXTURE_2D, s->tex);
  p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  p_glGenFramebuffers(1, &s->fbo);
  p_glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
  p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
  if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    bp_set_error("GPU framebuffer incomplete");
    return -1;
  }
  s->image = p_eglCreateImageKHR(g_gpu.dpy, g_gpu.ctx, EGL_GL_TEXTURE_2D_KHR_LOCAL,
                                 (EGLClientBuffer)(intptr_t)s->tex, NULL);
  if (!s->image) {
    bp_set_error("eglCreateImageKHR(GL_TEXTURE_2D) failed for output slot");
    return -1;
  }
  int fourcc_i = 0;
  int planes = 0;
  EGLuint64KHR mod = 0;
  if (!p_eglExportDMABUFImageQueryMESA(g_gpu.dpy, s->image, &fourcc_i, &planes, &mod) || planes != 1) {
    (void)fourcc_i;
    bp_set_error("eglExportDMABUFImageQueryMESA failed for output slot");
    return -1;
  }
  int fds[4] = {-1, -1, -1, -1};
  EGLint strides[4] = {0}, offs[4] = {0};
  if (!p_eglExportDMABUFImageMESA(g_gpu.dpy, s->image, fds, strides, offs) || fds[0] < 0) {
    bp_set_error("eglExportDMABUFImageMESA failed for output slot");
    return -1;
  }
  for (int i = 1; i < 4; i++)
    if (fds[i] >= 0) close(fds[i]);
  s->fd = fds[0];
  s->stride = strides[0];
  s->offset = offs[0];
  s->fourcc = (uint32_t)fourcc_i;
  s->modifier = (uint64_t)mod;
  s->width = width;
  s->height = height;
  s->active = 1;
  if (!bp_window_dmabuf_supported(s->fourcc, s->modifier)) {
    bp_set_error("compositor does not accept GPU dmabuf format %08x modifier %llx", s->fourcc,
                 (unsigned long long)s->modifier);
    return -1;
  }
  return 0;
}

// --- source texture uploads -----------------------------------------------------------

static void upload_texture(GLuint *tex, int *tw, int *th, int *tfmt, int w, int h,
                           GLint internal, GLenum format, GLenum type, int bpp,
                           const uint8_t *data, int stride) {
  p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  p_glBindTexture(GL_TEXTURE_2D, *tex);
  if (*tex == 0) p_glGenTextures(1, tex);
  p_glBindTexture(GL_TEXTURE_2D, *tex);
  int key = (int)internal;
  if (*tw != w || *th != h || *tfmt != key) {
    p_glTexImage2D(GL_TEXTURE_2D, 0, internal, w, h, 0, format, type, data);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    *tw = w;
    *th = h;
    *tfmt = key;
    return;
  }
  int tight = w * bpp;
  if (stride == tight) {
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, type, data);
    return;
  }
  size_t need = (size_t)tight * (size_t)h;
  if (need > g_gpu.pack_cap) {
    uint8_t *nb = realloc(g_gpu.pack_buf, need);
    if (!nb) return;
    g_gpu.pack_buf = nb;
    g_gpu.pack_cap = need;
  }
  for (int y = 0; y < h; y++)
    memcpy(g_gpu.pack_buf + (size_t)y * tight, data + (size_t)y * stride, (size_t)tight);
  p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, type, g_gpu.pack_buf);
}

static void yuv_matrix(const AVFrame *f, float *yoff, float *yscale, float *rv, float *gu,
                       float *gv, float *bu) {
  int full = (f->color_range == AVCOL_RANGE_JPEG) || f->format == AV_PIX_FMT_YUVJ420P ||
             f->format == AV_PIX_FMT_YUVJ422P || f->format == AV_PIX_FMT_YUVJ444P;
  int bt709;
  switch (f->colorspace) {
    case AVCOL_SPC_BT709:
      bt709 = 1;
      break;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
      bt709 = 0;
      break;
    default:
      bt709 = f->width >= 1280;
      break;
  }
  if (full) {
    *yoff = 0.0f;
    *yscale = 1.0f;
    if (bt709) {
      *rv = 1.5748f; *gu = 0.1873f; *gv = 0.4681f; *bu = 1.8556f;
    } else {
      *rv = 1.402f; *gu = 0.344136f; *gv = 0.714136f; *bu = 1.772f;
    }
  } else {
    *yoff = 16.0f / 255.0f;
    *yscale = 1.164383f;
    if (bt709) {
      *rv = 1.792741f; *gu = 0.213249f; *gv = 0.532909f; *bu = 2.112402f;
    } else {
      *rv = 1.596027f; *gu = 0.391762f; *gv = 0.812968f; *bu = 2.017232f;
    }
  }
}

// Release the previous frame's zero-copy EGLImages and DRM mapping (called after glFinish).
static void gpu_release_zero_copy(void) {
  for (int i = 0; i < g_gpu.zc_img_count; i++) {
    if (g_gpu.zc_img[i]) p_eglDestroyImageKHR(g_gpu.dpy, g_gpu.zc_img[i]);
    g_gpu.zc_img[i] = NULL;
  }
  g_gpu.zc_img_count = 0;
  if (g_gpu.zc_drm) av_frame_free(&g_gpu.zc_drm);
}

// Import a VAAPI frame's DRM_PRIME layers (R8 luma + GR88/RG88 chroma) as GL textures.
// Returns 0 on success (zero-copy sampling ready), -1 to request the software fallback.
static int gpu_bind_vaapi_zero_copy(AVFrame *hw) {
  AVFrame *drm = av_frame_alloc();
  if (!drm) return -1;
  drm->format = AV_PIX_FMT_DRM_PRIME;
  if (av_hwframe_map(drm, hw, AV_HWFRAME_MAP_READ) < 0 || !drm->data[0]) {
    av_frame_free(&drm);
    return -1;
  }
  AVDRMFrameDescriptor *desc = (AVDRMFrameDescriptor *)drm->data[0];
  int w = hw->width, h = hw->height;
  if (desc->nb_layers != 2) {
    av_frame_free(&drm);
    return -1;
  }
  uint32_t f0 = desc->layers[0].format;
  uint32_t f1 = desc->layers[1].format;
  if (f0 != DRM_FORMAT_R8 || (f1 != DRM_FORMAT_GR88 && f1 != DRM_FORMAT_RG88)) {
    av_frame_free(&drm);
    return -1;
  }
  gpu_release_zero_copy();
  for (int l = 0; l < 2; l++) {
    AVDRMLayerDescriptor *L = &desc->layers[l];
    if (L->nb_planes < 1) goto fail;
    AVDRMPlaneDescriptor *P = &L->planes[0];
    AVDRMObjectDescriptor *O = &desc->objects[P->object_index];
    int lw = (l == 0) ? w : w / 2;
    int lh = (l == 0) ? h : h / 2;
    EGLint a[64];
    int k = 0;
    a[k++] = EGL_WIDTH; a[k++] = lw;
    a[k++] = EGL_HEIGHT; a[k++] = lh;
    a[k++] = EGL_LINUX_DRM_FOURCC_EXT; a[k++] = (EGLint)L->format;
    a[k++] = EGL_DMA_BUF_PLANE0_FD_EXT; a[k++] = O->fd;
    a[k++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; a[k++] = (EGLint)P->offset;
    a[k++] = EGL_DMA_BUF_PLANE0_PITCH_EXT; a[k++] = (EGLint)P->pitch;
    if (O->format_modifier != DRM_FORMAT_MOD_INVALID) {
      a[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; a[k++] = (EGLint)(O->format_modifier & 0xffffffffu);
      a[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; a[k++] = (EGLint)(O->format_modifier >> 32);
    }
    a[k++] = EGL_NONE;
    EGLImage img = p_eglCreateImageKHR(g_gpu.dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
    if (!img) goto fail;
    g_gpu.zc_img[l] = img;
    g_gpu.zc_img_count = l + 1;
    if (g_gpu.zc_tex[l] == 0) p_glGenTextures(1, &g_gpu.zc_tex[l]);
    p_glBindTexture(GL_TEXTURE_2D, g_gpu.zc_tex[l]);
    p_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, (void *)img);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (p_glGetError() != GL_NO_ERROR) goto fail;
  }
  g_gpu.zc_drm = drm;
  return 0;
fail:
  gpu_release_zero_copy();
  av_frame_free(&drm);
  return -1;
}

// --- NVIDIA CUDA <-> GL interop (NVDEC frames) ----------------------------------------

static int gpu_dbg(void) {
  const char *e = getenv("BLOODPLAYER_GPU_DEBUG");
  return e && *e;
}

static int gpu_cuda_init(void) {
  if (g_gpu.cuda_state) return g_gpu.cuda_state > 0 ? 0 : -1;
  g_gpu.cuda_state = -1;
  CudaFunctions *cu = NULL;
  if (cuda_load_functions(&cu, NULL) != 0 || !cu) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuda_load_functions failed\n");
    return -1;
  }
  if (cu->cuInit(0) != CUDA_SUCCESS) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuInit failed\n");
    cuda_free_functions(&cu);
    return -1;
  }
  unsigned count = 0;
  CUdevice dev = 0;
  // Ask CUDA which device matches the current EGL/GL context (the compositor's GPU).
  CUresult cr = cu->cuGLGetDevices ? cu->cuGLGetDevices(&count, &dev, 1, CU_GL_DEVICE_LIST_ALL) : CUDA_ERROR_UNKNOWN;
  if (cr != CUDA_SUCCESS || count == 0) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuGLGetDevices r=%d count=%u\n", (int)cr, count);
    cuda_free_functions(&cu);
    return -1;
  }
  CUcontext ctx = NULL;
  cr = cu->cuDevicePrimaryCtxRetain(&ctx, dev);
  if (cr != CUDA_SUCCESS) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuDevicePrimaryCtxRetain r=%d\n", (int)cr);
    cuda_free_functions(&cu);
    return -1;
  }
  CUstream stream = NULL;
  if (cu->cuCtxPushCurrent(ctx) != CUDA_SUCCESS) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuCtxPushCurrent(init) failed\n");
    cu->cuDevicePrimaryCtxRelease(dev);
    cuda_free_functions(&cu);
    return -1;
  }
  cr = cu->cuStreamCreate(&stream, 0);
  CUcontext dummy_ctx = NULL;
  cu->cuCtxPopCurrent(&dummy_ctx);
  if (cr != CUDA_SUCCESS) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuStreamCreate r=%d\n", (int)cr);
    cu->cuDevicePrimaryCtxRelease(dev);
    cuda_free_functions(&cu);
    return -1;
  }
  g_gpu.cu = cu;
  g_gpu.cu_dev = dev;
  g_gpu.cu_ctx = ctx;
  g_gpu.cu_stream = stream;
  g_gpu.cuda_state = 1;
  return 0;
}

static int gpu_cuda_push(void) {
  CUresult r = g_gpu.cu->cuCtxPushCurrent(g_gpu.cu_ctx);
  if (r != CUDA_SUCCESS) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuCtxPushCurrent r=%d\n", (int)r);
    return -1;
  }
  return 0;
}

static void gpu_cuda_pop(void) {
  CUcontext dummy = NULL;
  g_gpu.cu->cuCtxPopCurrent(&dummy);
}

static void gpu_cuda_release_textures(void) {
  if (!g_gpu.cu) return;
  if (g_gpu.cu_registered) {
    if (gpu_cuda_push() == 0) {
      for (int i = 0; i < 2; i++) {
        if (g_gpu.cu_res[i]) g_gpu.cu->cuGraphicsUnregisterResource(g_gpu.cu_res[i]);
        g_gpu.cu_res[i] = NULL;
      }
      gpu_cuda_pop();
    }
    g_gpu.cu_registered = 0;
  }
  for (int i = 0; i < 2; i++) {
    if (g_gpu.cu_tex[i]) p_glDeleteTextures(1, &g_gpu.cu_tex[i]);
    g_gpu.cu_tex[i] = 0;
  }
  g_gpu.cu_w = g_gpu.cu_h = 0;
}

static void gpu_cuda_shutdown(void) {
  if (!g_gpu.cu) return;
  gpu_cuda_release_textures();
  if (g_gpu.cu_stream) g_gpu.cu->cuStreamDestroy(g_gpu.cu_stream);
  g_gpu.cu_stream = NULL;
  if (g_gpu.cu_ctx) g_gpu.cu->cuDevicePrimaryCtxRelease(g_gpu.cu_dev);
  g_gpu.cu_ctx = NULL;
  cuda_free_functions(&g_gpu.cu);
  g_gpu.cu = NULL;
  g_gpu.cuda_state = -1;
}

// Copy an NVDEC CUDA frame's NV12 planes into CUDA-registered GL textures (GPU-to-GPU,
// no CPU/PCIe copy). Returns 0 on success, -1 to request the software fallback.
static int gpu_bind_cuda_zero_copy(AVFrame *frame) {
  if (frame->format != AV_PIX_FMT_CUDA || !frame->hw_frames_ctx || !frame->data[0] ||
      !frame->data[1]) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuda frame shape rejected\n");
    return -1;
  }
  AVHWFramesContext *fc = (AVHWFramesContext *)frame->hw_frames_ctx->data;
  if (fc->sw_format != AV_PIX_FMT_NV12) {
    if (gpu_dbg()) fprintf(stderr, "gpu: cuda sw_format %d not NV12\n", (int)fc->sw_format);
    return -1;
  }
  if (gpu_cuda_init() != 0) return -1;
  int w = frame->width, h = frame->height;
  if (w <= 0 || h <= 0) return -1;
  if (!g_gpu.cu_registered || g_gpu.cu_w != w || g_gpu.cu_h != h) {
    gpu_cuda_release_textures();
    p_glGenTextures(1, &g_gpu.cu_tex[0]);
    p_glBindTexture(GL_TEXTURE_2D, g_gpu.cu_tex[0]);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
    p_glGenTextures(1, &g_gpu.cu_tex[1]);
    p_glBindTexture(GL_TEXTURE_2D, g_gpu.cu_tex[1]);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, w / 2, h / 2, 0, GL_RG, GL_UNSIGNED_BYTE, NULL);
    for (int i = 0; i < 2; i++) {
      p_glBindTexture(GL_TEXTURE_2D, g_gpu.cu_tex[i]);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    p_glFinish();
    if (gpu_cuda_push() != 0) {
      gpu_cuda_release_textures();
      return -1;
    }
    int ok = 1;
    for (int i = 0; i < 2; i++) {
      CUresult rr = g_gpu.cu->cuGraphicsGLRegisterImage(&g_gpu.cu_res[i], g_gpu.cu_tex[i], GL_TEXTURE_2D,
                                              CU_GRAPHICS_REGISTER_FLAGS_WRITE_DISCARD);
      if (rr != CUDA_SUCCESS) {
        if (gpu_dbg()) fprintf(stderr, "gpu: cuGraphicsGLRegisterImage[%d] r=%d\n", i, (int)rr);
        ok = 0;
        break;
      }
    }
    if (!ok) {
      for (int i = 0; i < 2; i++) {
        if (g_gpu.cu_res[i]) g_gpu.cu->cuGraphicsUnregisterResource(g_gpu.cu_res[i]);
        g_gpu.cu_res[i] = NULL;
      }
    }
    gpu_cuda_pop();
    if (!ok) {
      gpu_cuda_release_textures();
      return -1;
    }
    g_gpu.cu_registered = 1;
    g_gpu.cu_w = w;
    g_gpu.cu_h = h;
  }
  if (gpu_cuda_push() != 0) return -1;
  int ok = 1;
  for (int l = 0; l < 2 && ok; l++) {
    CUgraphicsResource res = g_gpu.cu_res[l];
    CUresult rr = g_gpu.cu->cuGraphicsMapResources(1, &res, g_gpu.cu_stream);
    if (rr != CUDA_SUCCESS) {
      if (gpu_dbg()) fprintf(stderr, "gpu: cuGraphicsMapResources[%d] r=%d\n", l, (int)rr);
      ok = 0;
      break;
    }
    CUarray arr = NULL;
    rr = g_gpu.cu->cuGraphicsSubResourceGetMappedArray(&arr, res, 0, 0);
    if (rr != CUDA_SUCCESS) {
      if (gpu_dbg()) fprintf(stderr, "gpu: getMappedArray[%d] r=%d\n", l, (int)rr);
      ok = 0;
    } else {
      CUDA_MEMCPY2D cpy;
      memset(&cpy, 0, sizeof(cpy));
      cpy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
      cpy.srcDevice = (CUdeviceptr)(uintptr_t)frame->data[l];
      cpy.srcPitch = (size_t)frame->linesize[l];
      cpy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
      cpy.dstArray = arr;
      cpy.WidthInBytes = (size_t)w;
      cpy.Height = (size_t)(l == 0 ? h : h / 2);
      rr = g_gpu.cu->cuMemcpy2DAsync(&cpy, g_gpu.cu_stream);
      if (rr != CUDA_SUCCESS) {
        if (gpu_dbg()) fprintf(stderr, "gpu: cuMemcpy2DAsync[%d] r=%d\n", l, (int)rr);
        ok = 0;
      }
    }
    g_gpu.cu->cuGraphicsUnmapResources(1, &res, g_gpu.cu_stream);
  }
  if (ok) {
    CUresult rr = g_gpu.cu->cuStreamSynchronize(g_gpu.cu_stream);
    if (rr != CUDA_SUCCESS) {
      if (gpu_dbg()) fprintf(stderr, "gpu: cuStreamSynchronize r=%d\n", (int)rr);
      ok = 0;
    }
  }
  gpu_cuda_pop();
  return ok ? 0 : -1;
}

// --- public API -----------------------------------------------------------------------

int bp_gpu_ready(void) { return g_gpu.ready; }

int bp_gpu_init(void) {
  bp_clear_error();
  if (g_gpu.ready) return 0;
  if (gpu_load_libraries() != 0) return -1;
  const char *envdev = getenv("BLOODPLAYER_GPU_DEVICE");
  GpuCandidate best;
  memset(&best, 0, sizeof(best));
  best.drm_fd = -1;
  int have_best = 0;
  char nodes[5][64];
  int node_count = 0;
  if (envdev && *envdev) snprintf(nodes[node_count++], 64, "%s", envdev);
  else {
    for (int i = 128; i < 132; i++) snprintf(nodes[node_count++], 64, "/dev/dri/renderD%d", i);
  }
  for (int i = 0; i < node_count; i++) {
    GpuCandidate c;
    if (!candidate_probe(nodes[i], &c)) continue;
    if (!have_best) {
      best = c;
      have_best = 1;
    } else if (!best.strong && c.strong) {
      candidate_bye(&best);
      best = c;
    } else {
      candidate_bye(&c);
    }
    if (best.strong) break;
  }
  if (!have_best) {
    bp_set_error("no GPU render node exports a dmabuf format accepted by the compositor");
    return -1;
  }
  memset(&g_gpu, 0, sizeof(g_gpu));
  g_gpu.drm_fd = best.drm_fd;
  g_gpu.gbm = best.gbm;
  g_gpu.dpy = best.dpy;
  g_gpu.ctx = best.ctx;
  for (int i = 0; i < BP_GPU_SLOTS; i++) g_gpu.slots[i].fd = -1;
  // Another candidate's cleanup may have unbound the context; bind the chosen one again.
  if (!p_eglMakeCurrent(g_gpu.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_gpu.ctx)) {
    bp_set_error("eglMakeCurrent failed for GPU presenter");
    return -1;
  }
  if (gpu_build_pipeline() != 0) {
    p_eglMakeCurrent(g_gpu.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    p_eglDestroyContext(g_gpu.dpy, g_gpu.ctx);
    p_eglTerminate(g_gpu.dpy);
    close(g_gpu.drm_fd);
    memset(&g_gpu, 0, sizeof(g_gpu));
    return -1;
  }
  g_gpu.ready = 1;
  return 0;
}

void bp_gpu_shutdown(void) {
  if (!g_gpu.ready) return;
  gpu_release_zero_copy();
  for (int i = 0; i < BP_GPU_SLOTS; i++) gpu_slot_destroy(i);
  gpu_cuda_shutdown();
  if (g_gpu.sw_tmp) av_frame_free(&g_gpu.sw_tmp);
  if (g_gpu.sws) sws_freeContext(g_gpu.sws);
  free(g_gpu.rgb_buf);
  free(g_gpu.pack_buf);
  if (g_gpu.prog) p_glDeleteProgram(g_gpu.prog);
  if (g_gpu.vao) p_glDeleteVertexArrays(1, &g_gpu.vao);
  p_eglMakeCurrent(g_gpu.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  p_eglDestroyContext(g_gpu.dpy, g_gpu.ctx);
  p_eglTerminate(g_gpu.dpy);
  close(g_gpu.drm_fd);
  memset(&g_gpu, 0, sizeof(g_gpu));
}

int bp_gpu_last_zero_copy(void) { return g_gpu.last_zero_copy; }

int bp_gpu_set_scaler(int quality, const char *src, size_t len) {
  char *copy = NULL;
  if (src && len > 0) {
    copy = malloc(len + 1);
    if (!copy) return -1;
    memcpy(copy, src, len);
    copy[len] = '\0';
  }
  free(g_scaler_src);
  g_scaler_src = copy;
  g_scaler_quality = quality ? 1 : 0;
  if (g_gpu.ready) {
    GLuint old_prog = g_gpu.prog, old_vao = g_gpu.vao;
    if (gpu_build_pipeline() != 0) return -1;
    if (old_prog) p_glDeleteProgram(old_prog);
    if (old_vao) p_glDeleteVertexArrays(1, &old_vao);
  }
  return 0;
}

BP_EXPORT uint64_t bloodplayer_gpu_init(void) { return bp_gpu_init() == 0 ? 0 : 1; }
BP_EXPORT uint64_t bloodplayer_gpu_set_scaler(uint64_t quality, const uint8_t *src,
                                              uint64_t len) {
  bp_clear_error();
  int r = bp_gpu_set_scaler((int)quality, (const char *)src, (size_t)len);
  return r == 0 ? 0 : 1;
}

BP_EXPORT uint64_t bloodplayer_gpu_shutdown(void) {
  bp_gpu_shutdown();
  return 0;
}
BP_EXPORT uint64_t bloodplayer_gpu_last_zero_copy(void) {
  return g_gpu.last_zero_copy ? 1 : 0;
}

BP_EXPORT uint64_t bloodplayer_gpu_present(uint64_t media, uint64_t mode, const uint64_t *ui,
                                           uint64_t ui_len, uint64_t *out, uint64_t out_len) {
  (void)out_len;
  bp_clear_error();
  bp_window_set_ui(ui, ui_len);
  if (!g_gpu.ready) {
    bp_set_error("GPU presenter is not initialized");
    return 1;
  }
  AVFrame *frame = bp_media_current_frame(media);
  if (!frame) {
    bp_set_error("no frame decoded yet");
    return 1;
  }
  int win_w = bp_window_width(), win_h = bp_window_height();
  if (win_w <= 0 || win_h <= 0) {
    bp_set_error("window has no size");
    return 1;
  }
  // Previous frame finished at its glFinish; release its transient EGLImages/mapping now.
  gpu_release_zero_copy();

  // Pick a free Wayland dmabuf slot (pumping compositor events if all are in flight).
  int slot = -1;
  uint64_t deadline = bp_mono_ns() + 500000000ull;
  for (;;) {
    for (int i = 0; i < BP_GPU_SLOTS; i++) {
      if (bp_window_dmabuf_slot_free(i)) {
        slot = i;
        break;
      }
    }
    if (slot >= 0) break;
    if (bp_mono_ns() >= deadline) {
      bp_set_error("timed out waiting for a free dmabuf buffer");
      return 1;
    }
    bp_window_poll(-1, 4);
  }
  uint64_t t0 = bp_mono_ns();
  if (gpu_slot_ensure(slot, win_w, win_h) != 0) return 1;
  GpuSlot *os = &g_gpu.slots[slot];

  int sw = frame->width, sh = frame->height;
  // Same fit rect as the shm presenter (zoom 0 = contain fit, 1 = actual pixels if smaller).
  int dw, dh, rx, ry;
  int actual = (mode == 1) && sw <= win_w && sh <= win_h;
  if (mode == 2) {
    dw = win_w; // fill/stretch to the whole window
    dh = win_h;
  } else if (actual) {
    dw = sw;
    dh = sh;
  } else {
    double sx = (double)win_w / (double)sw, sy = (double)win_h / (double)sh;
    double s = sx < sy ? sx : sy;
    dw = (int)(sw * s + 0.5);
    dh = (int)(sh * s + 0.5);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > win_w) dw = win_w;
    if (dh > win_h) dh = win_h;
  }
  rx = (win_w - dw) / 2;
  ry = (win_h - dh) / 2;

  p_glBindFramebuffer(GL_FRAMEBUFFER, os->fbo);
  p_glViewport(0, 0, win_w, win_h);
  p_glDisable(GL_BLEND);
  p_glUseProgram(g_gpu.prog);
  p_glBindVertexArray(g_gpu.vao);

  int zero_copy_used = 0;
  int tex_y = 0, tex_uv = 0, tex_v = 0;
  int is_rgb = 0, is_nv12 = 0;
  float yoff = 0, yscale = 1, rv = 0, gu = 0, gv = 0, bu = 0;

  if (gpu_dbg()) {
    int swf = -1;
    if (frame->hw_frames_ctx)
      swf = ((AVHWFramesContext *)frame->hw_frames_ctx->data)->sw_format;
    fprintf(stderr, "gpu present: frame fmt=%d sw=%d %dx%d data0=%p data1=%p\n", (int)frame->format,
            swf, frame->width, frame->height, (void *)frame->data[0], (void *)frame->data[1]);
  }
  if (frame->format == AV_PIX_FMT_CUDA) {
    if (g_gpu.cuda_state >= 0) {
      if (gpu_bind_cuda_zero_copy(frame) == 0) {
        zero_copy_used = 2; // CUDA-GL interop
      } else {
        g_gpu.cuda_state = -1; // CUDA interop unavailable on this setup
      }
    }
    if (!zero_copy_used) {
      if (!g_gpu.sw_tmp) g_gpu.sw_tmp = av_frame_alloc();
      if (!g_gpu.sw_tmp) {
        bp_set_error("out of memory");
        return 1;
      }
      av_frame_unref(g_gpu.sw_tmp);
      if (av_hwframe_transfer_data(g_gpu.sw_tmp, frame, 0) < 0) {
        bp_set_error("cannot download NVDEC frame for GPU upload");
        return 1;
      }
      frame = g_gpu.sw_tmp;
    }
  } else if (frame->format == AV_PIX_FMT_VAAPI) {
    if (g_gpu.zero_copy_state >= 0) {
      if (gpu_bind_vaapi_zero_copy(frame) == 0) {
        zero_copy_used = 1; // DRM_PRIME dmabuf import
        g_gpu.zero_copy_state = 1;
      } else {
        g_gpu.zero_copy_state = -1; // presentation GPU cannot import VAAPI dmabufs
      }
    }
    if (!zero_copy_used) {
      // Hybrid-machine fallback: download the hardware frame to NV12, then upload to the
      // presentation GPU (still GPU-scaled and presented through dmabuf).
      if (!g_gpu.sw_tmp) g_gpu.sw_tmp = av_frame_alloc();
      if (!g_gpu.sw_tmp) {
        bp_set_error("out of memory");
        return 1;
      }
      av_frame_unref(g_gpu.sw_tmp);
      if (av_hwframe_transfer_data(g_gpu.sw_tmp, frame, 0) < 0) {
        bp_set_error("cannot download hardware frame for GPU upload");
        return 1;
      }
      frame = g_gpu.sw_tmp;
    }
  }

  if (zero_copy_used) {
    if (zero_copy_used == 2) {
      tex_y = (int)g_gpu.cu_tex[0];
      tex_uv = (int)g_gpu.cu_tex[1];
    } else {
      tex_y = (int)g_gpu.zc_tex[0];
      tex_uv = (int)g_gpu.zc_tex[1];
    }
    is_nv12 = 1;
    yuv_matrix(frame, &yoff, &yscale, &rv, &gu, &gv, &bu);
  } else if (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) {
    upload_texture(&g_gpu.tex_y, &g_gpu.ty_w, &g_gpu.ty_h, &g_gpu.ty_fmt, sw, sh, GL_R8, GL_RED,
                   GL_UNSIGNED_BYTE, 1, frame->data[0], frame->linesize[0]);
    upload_texture(&g_gpu.tex_u, &g_gpu.tu_w, &g_gpu.tu_h, &g_gpu.tu_fmt, sw / 2, sh / 2, GL_R8,
                   GL_RED, GL_UNSIGNED_BYTE, 1, frame->data[1], frame->linesize[1]);
    upload_texture(&g_gpu.tex_v, &g_gpu.tv_w, &g_gpu.tv_h, &g_gpu.tv_fmt, sw / 2, sh / 2, GL_R8,
                   GL_RED, GL_UNSIGNED_BYTE, 1, frame->data[2], frame->linesize[2]);
    tex_y = (int)g_gpu.tex_y;
    tex_uv = (int)g_gpu.tex_u;
    tex_v = (int)g_gpu.tex_v;
    is_nv12 = 0;
    yuv_matrix(frame, &yoff, &yscale, &rv, &gu, &gv, &bu);
  } else if (frame->format == AV_PIX_FMT_NV12) {
    upload_texture(&g_gpu.tex_y, &g_gpu.ty_w, &g_gpu.ty_h, &g_gpu.ty_fmt, sw, sh, GL_R8, GL_RED,
                   GL_UNSIGNED_BYTE, 1, frame->data[0], frame->linesize[0]);
    upload_texture(&g_gpu.tex_uv, &g_gpu.tuv_w, &g_gpu.tuv_h, &g_gpu.tuv_fmt, sw / 2, sh / 2,
                   GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2, frame->data[1], frame->linesize[1]);
    tex_y = (int)g_gpu.tex_y;
    tex_uv = (int)g_gpu.tex_uv;
    is_nv12 = 1;
    yuv_matrix(frame, &yoff, &yscale, &rv, &gu, &gv, &bu);
  } else {
    // Images and uncommon pixel formats: convert to RGBA with sws, then upload/scale on GPU.
    size_t need = (size_t)sw * (size_t)sh * 4u;
    if (need > g_gpu.rgb_cap) {
      uint8_t *nb = realloc(g_gpu.rgb_buf, need);
      if (!nb) {
        bp_set_error("out of memory");
        return 1;
      }
      g_gpu.rgb_buf = nb;
      g_gpu.rgb_cap = need;
    }
    if (!g_gpu.sws || g_gpu.sws_w != sw || g_gpu.sws_h != sh || g_gpu.sws_fmt != frame->format) {
      g_gpu.sws = sws_getCachedContext(g_gpu.sws, sw, sh, (enum AVPixelFormat)frame->format, sw,
                                       sh, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
      if (!g_gpu.sws) {
        bp_set_error("sws_getCachedContext failed for GPU upload");
        return 1;
      }
      g_gpu.sws_w = sw;
      g_gpu.sws_h = sh;
      g_gpu.sws_fmt = frame->format;
    }
    uint8_t *dst[4] = {g_gpu.rgb_buf, NULL, NULL, NULL};
    int dstr[4] = {sw * 4, 0, 0, 0};
    sws_scale(g_gpu.sws, (const uint8_t *const *)frame->data, frame->linesize, 0, sh, dst, dstr);
    upload_texture(&g_gpu.tex_rgb, &g_gpu.trgb_w, &g_gpu.trgb_h, &g_gpu.trgb_fmt, sw, sh,
                   GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, g_gpu.rgb_buf, sw * 4);
    tex_y = (int)g_gpu.tex_rgb;
    is_rgb = 1;
  }

  // Control bar overlay strip (premultiplied RGBA) uploaded only while controls are visible.
  uint8_t *uipx = NULL;
  int uiw = 0, uih = 0, uist = 0;
  int have_ui = bp_window_ui_overlay(&uipx, &uiw, &uih, &uist);
  if (have_ui) {
    upload_texture(&g_gpu.tex_ui, &g_gpu.tui_w, &g_gpu.tui_h, &g_gpu.tui_fmt, uiw, uih,
                   GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, uipx, uist);
  }

  p_glActiveTexture(GL_TEXTURE0);
  p_glBindTexture(GL_TEXTURE_2D, (GLuint)tex_y);
  p_glActiveTexture(GL_TEXTURE1);
  p_glBindTexture(GL_TEXTURE_2D, (GLuint)(is_rgb ? tex_y : tex_uv));
  p_glActiveTexture(GL_TEXTURE2);
  p_glBindTexture(GL_TEXTURE_2D, (GLuint)(is_rgb ? 0 : (is_nv12 ? tex_y : tex_v)));
  p_glActiveTexture(GL_TEXTURE3);
  p_glBindTexture(GL_TEXTURE_2D, have_ui ? g_gpu.tex_ui : 0);
  p_glUniform1i(g_gpu.u_ty, 0);
  p_glUniform1i(g_gpu.u_tuv, 1);
  p_glUniform1i(g_gpu.u_tv, 2);
  p_glUniform1i(g_gpu.u_ui, 3);
  p_glUniform1i(g_gpu.u_nv12, is_nv12);
  p_glUniform1i(g_gpu.u_rgb, is_rgb);
  p_glUniform4f(g_gpu.u_rect, (float)rx / (float)win_w, (float)ry / (float)win_h,
                (float)(rx + dw) / (float)win_w, (float)(ry + dh) / (float)win_h);
  p_glUniform1f(g_gpu.u_yoff, yoff);
  p_glUniform1f(g_gpu.u_yscale, yscale);
  p_glUniform1f(g_gpu.u_rv, rv);
  p_glUniform1f(g_gpu.u_gu, gu);
  p_glUniform1f(g_gpu.u_gv, gv);
  p_glUniform1f(g_gpu.u_bu, bu);
  p_glUniform1i(g_gpu.u_ui_on, have_ui ? 1 : 0);
  p_glUniform1f(g_gpu.u_ui_frac, win_h > 0 ? (float)uih / (float)win_h : 0.0f);
  p_glUniform1i(g_gpu.u_quality, g_scaler_quality);
  p_glUniform2f(g_gpu.u_ty_size, (float)sw, (float)sh);
  p_glDrawArrays(GL_TRIANGLES, 0, 3);
  p_glFinish();
  if (p_glGetError() != GL_NO_ERROR) {
    bp_set_error("GPU draw failed");
    return 1;
  }
  g_gpu.last_zero_copy = zero_copy_used != 0;
  uint64_t commit_age = 0;
  if (bp_window_commit_dmabuf(slot, os->fd, (uint32_t)os->offset, (uint32_t)os->stride, win_w,
                              win_h, os->fourcc, os->modifier, &commit_age) != 0) {
    return 1;
  }
  uint64_t t1 = bp_mono_ns();
  out[0] = (uint64_t)win_w;
  out[1] = (uint64_t)win_h;
  out[2] = (uint64_t)rx;
  out[3] = (uint64_t)ry;
  out[4] = (uint64_t)dw;
  out[5] = (uint64_t)dh;
  out[6] = commit_age;
  out[7] = (t1 - t0) / 1000;
  return 0;
}
