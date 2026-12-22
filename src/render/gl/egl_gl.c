/*
 * Copyright (c) 2026 Luca Machiedo
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "src/core/profiling.h"
#include <EGL/eglplatform.h>
#include <assert.h>
#include <drm/drm_fourcc.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <wayland-util.h>

#include "pixman.h"
#include "src/core/buffer.h"
#include "src/core/compositor.h"
#include "src/core/core_types.h"
#include "src/core/scene.h"
#include "src/core/surface.h"
#include "src/core/surface_addon.h"
#include "src/core/util.h"
#include "src/protocols/linux_dmabuf.h"
#include "src/render/dmabuf_attr.h"
#include "src/render/drm_format.h"
#include "src/render/renderer.h"
#include "src/render/shm_attr.h"

#include <wayland-egl.h>
#include <wayland-server.h>

#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <runara/opengl.h>
#include <runara/runara.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "egl_gl.h"

#define _SUBSYS_NAME "EGL"

struct egl_rendered_buffer_use_t {
  struct wl_list          link;
  struct vt_buffer_use_t *use;
};

struct egl_surface_texture_t {
  struct vt_surface_addon_t addon;
  struct wl_list            link;
  struct vt_egl_buffer_t    buffer;
  bool                      valid;
};

// Minimal GBM interop
#define __vt_gbm_fourcc_code(a, b, c, d)                                       \
  ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) |              \
   ((uint32_t)(d) << 24))

#define _VT_GBM_FORMAT_XRGB8888                                                \
  __vt_gbm_fourcc_code('X', 'R', '2',                                          \
                       '4') /* [31:0] x:R:G:B 8:8:8:8 little endian */

// DMABUFs
typedef void(APIENTRYP vt_gl_egl_image_target_texture_2d_proc)(GLenum target,
                                                               void  *image);
typedef void(APIENTRYP vt_gl_egl_image_target_tex_storage_proc)(
    GLenum target, void *image, const GLint *attribs);
static vt_gl_egl_image_target_texture_2d_proc glEGLImageTargetTexture2DOES_ptr =
    NULL;
static vt_gl_egl_image_target_tex_storage_proc
    glEGLImageTargetTexStorageEXT_ptr = NULL;

static PFNEGLCREATEIMAGEKHRPROC          eglCreateImageKHR_ptr = NULL;
static PFNEGLDESTROYIMAGEKHRPROC         eglDestroyImageKHR_ptr = NULL;
static PFNEGLQUERYDMABUFFORMATSEXTPROC   eglQueryDmaBufFormatsEXT_ptr = NULL;
static PFNEGLQUERYDMABUFMODIFIERSEXTPROC eglQueryDmaBufModifiersEXT_ptr = NULL;

// Explicit sync
static PFNEGLCREATESYNCKHRPROC           eglCreateSyncKHR_ptr = NULL;
static PFNEGLDESTROYSYNCKHRPROC          eglDestroySyncKHR_ptr = NULL;
static PFNEGLWAITSYNCKHRPROC             eglWaitSyncKHR_ptr = NULL;
static PFNEGLDUPNATIVEFENCEFDANDROIDPROC eglDupNativeFenceFDANDROID_ptr = NULL;

struct egl_backend_state_t {
  void      *native_display;
  EGLDisplay egl_dsp;
  EGLContext egl_ctx;
  EGLConfig  egl_conf;
  EGLint     egl_native_vis;

  bool has_dmabuf_modifiers_support, has_dmabuf_support,
      has_explicit_sync_support;
  bool     has_gl_image_import_support;
  bool     clear_color_valid;
  uint32_t clear_color;

  bool              deferred_clear;
  bool              clear_region_valid;
  pixman_region32_t remaining_clear;

  // acquire fences seen at draw time, and how many had not signaled yet
  uint64_t fenced_draws, fence_pending_draws;

  struct wl_list surface_textures;

  struct wl_array formats;
};

struct egl_output_state_t {
  struct rn_damage_target_t *damage_target;

  /* Optional diagnostic timing; never blocks waiting for query results. */
  GLuint         gpu_queries[16];
  bool           gpu_timing, gpu_query_active;
  unsigned       gpu_next, gpu_pending;
  uint64_t       gpu_ns, gpu_samples;
  struct wl_list rendered_buffer_uses;
  bool           release_fence_needed, release_finish_needed;
};

static const char *_egl_err_str(EGLint error);
static bool        _egl_gl_import_buffer_shm(struct vt_renderer_t    *r,
                                             struct vt_shm_attr_t    *a,
                                             struct vt_buffer_t      *buf,
                                             struct vt_egl_buffer_t  *egl_buf,
                                             const pixman_region32_t *damage);

static bool _egl_pick_config_from_format(struct vt_compositor_t     *c,
                                         struct egl_backend_state_t *egl,
                                         uint32_t                    format);
static bool _egl_pick_config(struct vt_compositor_t     *comp,
                             struct egl_backend_state_t *egl,
                             struct vt_backend_t        *backend);
static void _egl_record_surface_release_fences(struct vt_renderer_t *renderer,
                                               struct vt_output_t   *output,
                                               EGLSyncKHR            end_sync);
static bool _egl_create_renderer(struct vt_renderer_t      *renderer,
                                 enum vt_backend_platform_t platform,
                                 void *native_handle, bool log_error);

static void _egl_buffer_attachment_destroy(struct vt_buffer_t *buf,
                                           const void *owner, void *data);

static bool _egl_track_rendered_buffer_use(struct vt_output_t     *output,
                                           struct vt_buffer_use_t *use);

static bool _egl_gl_has_extension(const char *name);

static bool _egl_has_extension(const char *exts, const char *name);

static inline rn_color_t                     _hex_to_rn_color(uint32_t col);
struct vt_buffer_attachment_implementation_t egl_buffer_attachment_impl = {
    .destroy = _egl_buffer_attachment_destroy};

const char *_egl_err_str(EGLint error) {
  VT_PROFILE_SCOPE();
  switch (error) {
  case EGL_SUCCESS:
    return "EGL_SUCCESS";
  case EGL_NOT_INITIALIZED:
    return "EGL_NOT_INITIALIZED";
  case EGL_BAD_ACCESS:
    return "EGL_BAD_ACCESS";
  case EGL_BAD_ALLOC:
    return "EGL_BAD_ALLOC";
  case EGL_BAD_ATTRIBUTE:
    return "EGL_BAD_ATTRIBUTE";
  case EGL_BAD_CONFIG:
    return "EGL_BAD_CONFIG";
  case EGL_BAD_CONTEXT:
    return "EGL_BAD_CONTEXT";
  case EGL_BAD_CURRENT_SURFACE:
    return "EGL_BAD_CURRENT_SURFACE";
  case EGL_BAD_DISPLAY:
    return "EGL_BAD_DISPLAY";
  case EGL_BAD_SURFACE:
    return "EGL_BAD_SURFACE";
  case EGL_BAD_MATCH:
    return "EGL_BAD_MATCH";
  case EGL_BAD_PARAMETER:
    return "EGL_BAD_PARAMETER";
  case EGL_BAD_NATIVE_PIXMAP:
    return "EGL_BAD_NATIVE_PIXMAP";
  case EGL_BAD_NATIVE_WINDOW:
    return "EGL_BAD_NATIVE_WINDOW";
  case EGL_CONTEXT_LOST:
    return "EGL_CONTEXT_LOST";
  default:
    return "Unknown EGL error";
  }
}

bool _egl_gl_import_buffer_shm(struct vt_renderer_t *r, struct vt_shm_attr_t *a,
                               struct vt_buffer_t      *buf,
                               struct vt_egl_buffer_t  *egl_buf,
                               const pixman_region32_t *damage) {
  VT_PROFILE_SCOPE();
  if (!buf || !a || !r || !egl_buf || !a->data)
    return false;

  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);

  if (!egl)
    return false;

  int      width = a->width;
  int      height = a->height;
  int      stride = a->stride;
  uint32_t fmt = a->format;

  GLenum format = GL_BGRA;
  GLenum type = GL_UNSIGNED_INT_8_8_8_8_REV;
  GLenum internal_format = GL_RGBA8;

  switch (fmt) {
  case WL_SHM_FORMAT_ARGB8888:
  case WL_SHM_FORMAT_XRGB8888:
    break;
  default:
    VT_WARN(r->comp->log, "Unsupported wl_shm format %u", fmt);
    return false;
  }

  if (width <= 0 || height <= 0 || stride <= 0 ||
      (uint64_t)stride < (uint64_t)width * 4 || (stride % 4) != 0)
    return false;

  bool need_buf_regen = egl_buf->tex.id == 0 ||
                        egl_buf->tex.width != (uint32_t)width ||
                        egl_buf->tex.height != (uint32_t)height;
  bool format_changed = egl_buf->shm_format != fmt;

  /* a format change can make the old texture's alpha bytes invalid */
  int x = 0, y = 0, upload_width = width, upload_height = height;
  if (!need_buf_regen && !format_changed && egl_buf->rn_img_registered &&
      damage) {
    if (!pixman_region32_not_empty(damage))
      return true;

    const pixman_box32_t *box = pixman_region32_extents(damage);
    x = VT_MAX(0, box->x1);
    y = VT_MAX(0, box->y1);
    int right = VT_MIN(width, box->x2);
    int bottom = VT_MIN(height, box->y2);
    if (right <= x || bottom <= y)
      return true;

    upload_width = right - x;
    upload_height = bottom - y;
  }

  if (egl_buf->tex.id == 0) {
    VT_TRACE(r->comp->log,
             "Regenerating OpenGL texture for SHM-backend EGL buffer %p. Old "
             "dimensions: "
             "[%ix%i], new dimensions: [%ix%i]",
             (void *)egl_buf, egl_buf->tex.width, egl_buf->tex.height, width,
             height);
    glGenTextures(1, &egl_buf->tex.id);
    if (!egl_buf->tex.id)
      return false;
  }

  /* this context belongs to the renderer and Runara binds its draw textures */
  glBindTexture(GL_TEXTURE_2D, egl_buf->tex.id);

  /* rows are four-byte aligned, which works with GL's default alignment of
   * 4 and Runara's alignment of 1. leave the unpack row length at zero. */
  int row_length = stride / 4;
  bool set_row_length = upload_height > 1 && row_length != upload_width;
  if (set_row_length)
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row_length);

  if (need_buf_regen) {
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format, width, height, 0, format,
                 type, a->data);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  } else {
    const uint8_t *pixels =
        (const uint8_t *)a->data + (size_t)y * stride + (size_t)x * 4;
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, upload_width, upload_height,
                    format, type, pixels);
  }

  if (need_buf_regen || format_changed)
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A,
                    fmt == WL_SHM_FORMAT_XRGB8888 ? GL_ONE : GL_ALPHA);

  if (set_row_length)
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

  GLenum upload_error;
  {
    VT_PROFILE_SCOPE_NAMED("EGL: SHM upload error check");
    upload_error = glGetError();
  }

  if (upload_error != GL_NO_ERROR) {
    VT_ERROR(r->comp->log, "SHM texture upload failed: GL 0x%x", upload_error);
    return false;
  }

  egl_buf->tex.width = (uint32_t)width;
  egl_buf->tex.height = (uint32_t)height;

  if (!egl_buf->rn_img_registered) {
    rn_result_t result =
        rn_image_from_gl_texture(r->runara, egl_buf->tex.id, egl_buf->tex.width,
                                 egl_buf->tex.height, &egl_buf->rn_img);

    if (result != RN_OK) {
      VT_ERROR(r->comp->log,
               "Failed to create Runara image from GL texture (ID: %i): %s",
               egl_buf->tex.id, rn_result_to_str(result));
      return false;
    }

    egl_buf->rn_img_registered = true;
  }
  egl_buf->rn_img.width = (uint32_t)width;
  egl_buf->rn_img.height = (uint32_t)height;
  egl_buf->shm_format = fmt;
  egl_buf->rn_img.opaque = fmt == WL_SHM_FORMAT_XRGB8888;

  return true;
}

#define _VT_DRM_FORMAT_MOD_INVALID 0x00FFFFFFFFFFFFFF
#define _VT_DRM_FORMAT_MOD_LINEAR  0x0000000000000000

bool _egl_gl_import_buffer_dmabuf(struct vt_renderer_t    *r,
                                  struct vt_dmabuf_attr_t *a,
                                  struct vt_buffer_t      *buf,
                                  struct vt_egl_buffer_t  *egl_buf) {
  VT_PROFILE_SCOPE();
  (void)buf;
  if (!r || !r->user_data || !a || !egl_buf)
    return false;

  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);

  if (!a->num_planes || a->num_planes > VT_DMABUF_PLANES_CAP || a->width <= 0 ||
      a->height <= 0) {
    VT_ERROR(r->comp->log, "Invalid dmabuf attributes for import.");
    return false;
  }
  if (!egl->has_dmabuf_support || !egl->has_gl_image_import_support ||
      !eglCreateImageKHR_ptr || !eglDestroyImageKHR_ptr) {
    VT_WARN(r->comp->log, "Desktop GL EGLImage dma-buf import unavailable.");
    return false;
  }

  if (a->mod != _VT_DRM_FORMAT_MOD_INVALID &&
      a->mod != _VT_DRM_FORMAT_MOD_LINEAR &&
      !egl->has_dmabuf_modifiers_support) {
    VT_ERROR(r->comp->log, "No support for DMABUF modifiers, skipping import.");
    return false;
  }

  /* Reuse the EGLImage and Runara registration for a buffer of the same
   * dimensions */
  if (egl_buf->egl_img != EGL_NO_IMAGE_KHR && egl_buf->tex.id != 0 &&
      egl_buf->rn_img_registered && egl_buf->tex.width == (uint32_t)a->width &&
      egl_buf->tex.height == (uint32_t)a->height)
    return true;

  bool                    found_format = false;
  bool                    found_modifier = false;
  bool                    is_external_only = false;
  struct vt_drm_format_t *fmt;
  wl_array_for_each(fmt, &egl->formats) {
    if (fmt->format != a->format)
      continue;
    found_format = true;
    struct vt_drm_format_modifier_t *mod = vt_drm_format_get_mod(fmt, a->mod);
    if (!mod)
      continue;
    found_modifier = true;
    is_external_only = mod->_egl_ext_only;
    break;
  }

  /* External only modifiers require GLES external texture sampling.
   * Runara samples GL_TEXTURE_2D instead, so we reject those */
  if (is_external_only) {
    VT_WARN(r->comp->log, "DMA-BUF modifier requires GLES external textures; "
                          "rejecting for desktop OpenGL 3.3.");
    return false;
  }

  /* If the queried capabilities are available, do not accept unadvertised
   * format/mod combinations. */
  if (egl->formats.size && a->mod != _VT_DRM_FORMAT_MOD_INVALID &&
      (!found_format || !found_modifier)) {
    VT_WARN(r->comp->log, "DMA-BUF format/modifier not advertised for import.");
    return false;
  }

  /* Prepare a complete replacement before releasing previously imported
   * texture and its Runara registration. */

  // https://gitlab.freedesktop.org/wlroots/wlroots/-/blob/master/render/egl.c#L750
  unsigned int atti = 0;
  EGLint       attribs[50];
  attribs[atti++] = EGL_WIDTH;
  attribs[atti++] = a->width;
  attribs[atti++] = EGL_HEIGHT;
  attribs[atti++] = a->height;
  attribs[atti++] = EGL_LINUX_DRM_FOURCC_EXT;
  attribs[atti++] = a->format;

  struct {
    EGLint fd;
    EGLint offset;
    EGLint pitch;
    EGLint mod_lo;
    EGLint mod_hi;
  } attr_names[VT_DMABUF_PLANES_CAP] = {
      {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT,
       EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
       EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
      {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
       EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
       EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
      {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT,
       EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
       EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
      {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT,
       EGL_DMA_BUF_PLANE3_PITCH_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
       EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT}};

  for (int i = 0; i < a->num_planes; i++) {
    attribs[atti++] = attr_names[i].fd;
    attribs[atti++] = a->fds[i];
    attribs[atti++] = attr_names[i].offset;
    attribs[atti++] = a->offsets[i];
    attribs[atti++] = attr_names[i].pitch;
    attribs[atti++] = a->strides[i];
    if (egl->has_dmabuf_modifiers_support &&
        a->mod != _VT_DRM_FORMAT_MOD_INVALID) {
      attribs[atti++] = attr_names[i].mod_lo;
      attribs[atti++] = a->mod & 0xFFFFFFFF;
      attribs[atti++] = attr_names[i].mod_hi;
      attribs[atti++] = a->mod >> 32;
    }
  }
  attribs[atti++] = EGL_IMAGE_PRESERVED_KHR;
  attribs[atti++] = EGL_TRUE;

  attribs[atti++] = EGL_NONE;
  assert(atti <= sizeof(attribs) / sizeof(attribs[0]));

  EGLImageKHR new_image = eglCreateImageKHR_ptr(
      egl->egl_dsp, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
  if (new_image == EGL_NO_IMAGE_KHR) {
    EGLint err = eglGetError();
    VT_ERROR(r->comp->log,
             "Failed to import dmabuf into EGLImage: error=0x%x "
             "(format=0x%x, mod=0x%016" PRIx64 ")",
             err, a->format, a->mod);
    return false;
  }

  GLenum target = GL_TEXTURE_2D;
  GLuint new_texture = 0;
  GLint  old_texture = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_texture);

  VT_TRACE(r->comp->log,
           "Regenerating OpenGL texture for DMABUF-backend EGL buffer %p. Old "
           "dimensions: "
           "[%i,%i], new dimensions: [%i, %i]",
           (void *)egl_buf, egl_buf->tex.width, egl_buf->tex.height,
           (uint32_t)a->width, (uint32_t)a->height);

  glGenTextures(1, &new_texture);
  if (!new_texture) {
    eglDestroyImageKHR_ptr(egl->egl_dsp, new_image);
    return false;
  }

  glBindTexture(target, new_texture);
  /* Prefer immutable EGLImage backed storage where supported, with the
   * legacy OES path as fallback. */
  if (glEGLImageTargetTexStorageEXT_ptr)
    glEGLImageTargetTexStorageEXT_ptr(target, (void *)new_image, NULL);
  else if (glEGLImageTargetTexture2DOES_ptr)
    glEGLImageTargetTexture2DOES_ptr(target, (void *)new_image);
  else {
    glBindTexture(target, (GLuint)old_texture);
    glDeleteTextures(1, &new_texture);
    eglDestroyImageKHR_ptr(egl->egl_dsp, new_image);
    return false;
  }

  bool opaque_format = a->format == DRM_FORMAT_XRGB8888 ||
                       a->format == DRM_FORMAT_XBGR8888 || a->format == DRM_FORMAT_RGB565;
  GLenum image_error = glGetError();
  if (image_error == GL_NO_ERROR) {
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    image_error = glGetError();

    if (opaque_format) {
      glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, GL_ONE);
    }
  }
  glBindTexture(target, (GLuint)old_texture);
  if (image_error != GL_NO_ERROR) {
    VT_ERROR(r->comp->log, "Desktop GL EGLImage texture import failed: 0x%x",
             image_error);
    glDeleteTextures(1, &new_texture);
    eglDestroyImageKHR_ptr(egl->egl_dsp, new_image);
    return false;
  }

  struct rn_image_t new_rn_image = {0};
  rn_result_t       result =
      rn_image_from_gl_texture(r->runara, new_texture, (uint32_t)a->width,
                               (uint32_t)a->height, &new_rn_image);
  if (result != RN_OK) {
    VT_ERROR(r->comp->log,
             "Failed to create Runara image from GL texture (ID: %u): %s",
             new_texture, rn_result_to_str(result));
    glDeleteTextures(1, &new_texture);
    eglDestroyImageKHR_ptr(egl->egl_dsp, new_image);
    return false;
  }

  /* we commit only after the EGLImage, the texture and Runara handle all exist.
   */
  if (egl_buf->rn_img_registered)
    rn_texture_release(r->runara, &egl_buf->rn_img);
  if (egl_buf->tex.id)
    glDeleteTextures(1, &egl_buf->tex.id);
  if (egl_buf->egl_img != EGL_NO_IMAGE_KHR)
    eglDestroyImageKHR_ptr(egl->egl_dsp, egl_buf->egl_img);

  egl_buf->egl_img = new_image;
  egl_buf->tex.id = new_texture;
  egl_buf->tex.width = (uint32_t)a->width;
  egl_buf->tex.height = (uint32_t)a->height;
  egl_buf->rn_img = new_rn_image;
  egl_buf->rn_img.opaque = opaque_format;
  egl_buf->rn_img_registered = true;

  VT_TRACE(r->comp->log,
           "Imported dmabuf %ux%u fmt=0x%x mod=0x%016" PRIx64 " (%s)", a->width,
           a->height, a->format, a->mod, is_external_only ? "external" : "2D");
  return true;
}

bool _egl_pick_config_from_format(struct vt_compositor_t     *c,
                                  struct egl_backend_state_t *egl,
                                  uint32_t                    format) {
  const EGLint attrs[] = {EGL_STENCIL_SIZE,
                          8,
                          EGL_SURFACE_TYPE,
                          EGL_WINDOW_BIT,
                          EGL_RENDERABLE_TYPE,
                          EGL_OPENGL_BIT,
                          EGL_NONE};
  EGLint       num = 0;
  if (!eglChooseConfig(egl->egl_dsp, attrs, NULL, 0, &num) || num <= 0) {
    VT_ERROR(c->log, "no OpenGL window configs with an 8-bit stencil for DRM");
    return false;
  }

  EGLConfig *configs = VT_ALLOC(c, sizeof(EGLConfig) * num);
  if (!configs || !eglChooseConfig(egl->egl_dsp, attrs, configs, num, &num)) {
    VT_ERROR(c->log, "failed to retrieve DRM EGL configs");
    return false;
  }

  EGLConfig match = NULL;
  EGLint    vis;
  for (int i = 0; i < num; i++) {
    if (!eglGetConfigAttrib(egl->egl_dsp, configs[i], EGL_NATIVE_VISUAL_ID,
                            &vis))
      continue;
    if ((uint32_t)vis == format) {
      match = configs[i];
      break;
    }
  }

  if (!match) {
    VT_ERROR(c->log, "no OpenGL window config with stencil for GBM format 0x%x",
             format);
    return false;
  }

  egl->egl_conf = match;
  VT_TRACE(c->log, "picked config with visual 0x%x", vis);
  egl->egl_native_vis = vis;

  return true;
}

bool _egl_pick_config(struct vt_compositor_t     *comp,
                      struct egl_backend_state_t *egl,
                      struct vt_backend_t        *backend) {
  switch (backend->platform) {
  case VT_BACKEND_DRM_GBM: {
    // DRM/GBM backend: use DRM fourcc to pick config
    uint32_t fmt = _VT_GBM_FORMAT_XRGB8888;
    return _egl_pick_config_from_format(comp, egl, fmt);
  }

  case VT_BACKEND_X11:
  case VT_BACKEND_WAYLAND: {
    // Nested backend: use standard window attributes
    EGLint attrs[] = {EGL_STENCIL_SIZE,
                      8,
                      EGL_SURFACE_TYPE,
                      EGL_WINDOW_BIT,
                      EGL_RED_SIZE,
                      8,
                      EGL_GREEN_SIZE,
                      8,
                      EGL_BLUE_SIZE,
                      8,
                      EGL_ALPHA_SIZE,
                      0,
                      EGL_RENDERABLE_TYPE,
                      EGL_OPENGL_BIT,
                      EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(egl->egl_dsp, attrs, &egl->egl_conf, 1, &n) ||
        n == 0) {
      VT_ERROR(comp->log, "no OpenGL window configs with an 8-bit stencil "
                          "for the nested backend");
      return false;
    }
    eglGetConfigAttrib(egl->egl_dsp, egl->egl_conf, EGL_NATIVE_VISUAL_ID,
                       &egl->egl_native_vis);
    return true;
  }

  case VT_BACKEND_SURFACELESS: {
    EGLint attrs[] = {EGL_SURFACE_TYPE,
                      EGL_PBUFFER_BIT,
                      EGL_RED_SIZE,
                      8,
                      EGL_GREEN_SIZE,
                      8,
                      EGL_BLUE_SIZE,
                      8,
                      EGL_RENDERABLE_TYPE,
                      EGL_OPENGL_BIT,
                      EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(egl->egl_dsp, attrs, &egl->egl_conf, 1, &n) || n == 0)
      return false;
    eglGetConfigAttrib(egl->egl_dsp, egl->egl_conf, EGL_NATIVE_VISUAL_ID,
                       &egl->egl_native_vis);
    return true;
  }

  default:
    VT_ERROR(comp->log, "unsupported backend platform");
    return false;
  }
}

bool _egl_buffer_use_is_ready(struct vt_renderer_t   *renderer,
                              struct vt_buffer_use_t *use) {
  VT_PROFILE_SCOPE();
  if (!renderer || !use)
    return false;

  if (vt_buffer_use_acquire_fence(use) < 0)
    return true;

  struct egl_backend_state_t *egl =
      BACKEND_DATA(renderer, struct egl_backend_state_t);

  if (!renderer->comp->have_proto_dmabuf_explicit_sync ||
      !egl->has_explicit_sync_support)
    return true;

  // a pending fence here makes the compositer wait on the client's GPU work
  struct pollfd pfd = {.fd = use->acquire_fence_fd, .events = POLLIN};
  egl->fenced_draws++;
  int ready;
  {
    VT_PROFILE_SCOPE_NAMED("EGL acquire fence: poll FD");
    ready = poll(&pfd, 1, 0);
  }

  if (ready > 0 && (pfd.revents & POLLIN)) {
    /* A completed acquire fence needs no GPU-side import or wait. */
    close(use->acquire_fence_fd);
    use->acquire_fence_fd = -1;
    return true;
  }
  if (ready == 0)
    egl->fence_pending_draws++;

  EGLint attribs[] = {
      EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
      use->acquire_fence_fd,
      EGL_NONE,
  };

  EGLSyncKHR egl_sync;
  {
    VT_PROFILE_SCOPE_NAMED("EGL acquire fence: import FD");
    egl_sync = eglCreateSyncKHR_ptr(egl->egl_dsp, EGL_SYNC_NATIVE_FENCE_ANDROID,
                                    attribs);
  }

  /* eglCreateSyncKHR takes ownership of the supplied native fence FD. */
  use->acquire_fence_fd = -1;

  if (egl_sync == EGL_NO_SYNC_KHR)
    return false;

  EGLint ret;
  {
    VT_PROFILE_SCOPE_NAMED("EGL acquire fence: enqueue wait");
    ret = eglWaitSyncKHR_ptr(egl->egl_dsp, egl_sync, 0);
  }

  {
    VT_PROFILE_SCOPE_NAMED("EGL acquire fence: destroy sync");
    eglDestroySyncKHR_ptr(egl->egl_dsp, egl_sync);
  }

  return ret == EGL_TRUE;
}

static void _egl_record_surface_release_fences(struct vt_renderer_t *renderer,
                                               struct vt_output_t   *output,
                                               EGLSyncKHR            end_sync) {
  VT_PROFILE_SCOPE();
  struct egl_backend_state_t *egl =
      BACKEND_DATA(renderer, struct egl_backend_state_t);

  struct egl_output_state_t *egl_output = output->user_data_render;
  int                        fence_fd = -1;
  if (end_sync != EGL_NO_SYNC_KHR) {
    {
      VT_PROFILE_SCOPE_NAMED("EGL release fence: flush");
      glFlush();
    }

    {
      VT_PROFILE_SCOPE_NAMED("EGL release fence: export FD");
      fence_fd = eglDupNativeFenceFDANDROID_ptr(egl->egl_dsp, end_sync);
    }
    {
      VT_PROFILE_SCOPE_NAMED("EGL release fence: destroy sync");
      eglDestroySyncKHR_ptr(egl->egl_dsp, end_sync);
    }

    if (fence_fd < 0) {
      VT_ERROR(renderer->comp->log, "Failed to export EGL release fence.");
      glFinish();
    }
  }

  struct egl_rendered_buffer_use_t *entry, *tmp;

  wl_list_for_each_safe(entry, tmp, &egl_output->rendered_buffer_uses, link) {
    VT_PROFILE_SCOPE_NAMED("EGL release fence: retire buffer use");
    struct vt_buffer_use_t *use = entry->use;

    if (use && fence_fd >= 0 && vt_buffer_release_needs_fence(use->release) &&
        !vt_buffer_use_set_release_fence_fd(use, fence_fd)) {
      glFinish();
    }

    if (use)
      vt_buffer_use_unref(&entry->use);
    wl_list_remove(&entry->link);
    free(entry);
  }

  if (fence_fd >= 0)
    close(fence_fd);
}

EGLDisplay _egl_create_display(struct vt_compositor_t    *comp,
                               enum vt_backend_platform_t platform,
                               void *native_handle, bool log_error) {
  PFNEGLGETPLATFORMDISPLAYEXTPROC eglGetPlatformDisplayEXT =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress(
          "eglGetPlatformDisplayEXT");
  if (!eglGetPlatformDisplayEXT) {
    if (log_error)
      VT_ERROR(comp->log, "EGL_EXT_platform_base not supported.");
    return NULL;
  }

  int32_t egl_platform = -1;
  switch (platform) {
  case VT_BACKEND_DRM_GBM:
    egl_platform = EGL_PLATFORM_GBM_KHR;
    break;
  case VT_BACKEND_WAYLAND:
    egl_platform = EGL_PLATFORM_WAYLAND_KHR;
    break;
  case VT_BACKEND_X11:
    egl_platform = EGL_PLATFORM_X11_EXT;
    break;
  case VT_BACKEND_SURFACELESS:
    egl_platform = EGL_PLATFORM_SURFACELESS_MESA;
    break;
  default: {
    log_fatal(comp->log, "Using invalid compositor backend.");
    return NULL;
  }
  }
  EGLDisplay dsp = eglGetPlatformDisplayEXT(egl_platform, native_handle, NULL);
  if (dsp == EGL_NO_DISPLAY) {
    if (log_error) {
      EGLint err = eglGetError();
      VT_ERROR(comp->log, "eglGetPlatformDisplayEXT failed: 0x%04x (%s)", err,
               _egl_err_str(err));
    }
    return NULL;
  }

  if (!eglInitialize(dsp, NULL, NULL)) {
    EGLint err = eglGetError();
    if (log_error)
      VT_ERROR(comp->log, "eglInitialize failed: 0x%04x (%s)", err,
               _egl_err_str(err));
    return NULL;
  }

  return dsp;
}

bool _egl_create_renderer(struct vt_renderer_t      *renderer,
                          enum vt_backend_platform_t platform,
                          void *native_handle, bool log_error) {
  if (!native_handle)
    return false;

  renderer->user_data =
      VT_ALLOC(renderer->comp, sizeof(struct egl_backend_state_t));
  struct egl_backend_state_t *egl =
      BACKEND_DATA(renderer, struct egl_backend_state_t);

  egl->clear_color_valid = false;
  egl->native_display = native_handle;
  wl_array_init(&egl->formats);
  wl_list_init(&egl->surface_textures);

  if (!(egl->egl_dsp = _egl_create_display(renderer->comp, platform,
                                           native_handle, log_error))) {
    VT_ERROR(renderer->comp->log, "Failed to create EGL display.");
    return false;
  }
  return true;
}

static void _egl_buffer_attachment_destroy(struct vt_buffer_t *buf,
                                           const void *owner, void *data) {
  VT_PROFILE_SCOPE();
  (void)owner;
  (void)buf;

  if (!data) {
    VT_PARAM_CHECK_FAIL_HEADLESS();
    return;
  }

  struct vt_egl_buffer_t *egl_buf = data;

  struct vt_renderer_t *r = egl_buf->renderer;
  if (!r) {

    VT_PARAM_CHECK_FAIL_HEADLESS();
    return;
  }

  if (egl_buf->rn_img_registered) {
    rn_texture_release(r->runara, &egl_buf->rn_img);
    egl_buf->rn_img_registered = false;
  }

  if (egl_buf->tex.id) {
    glDeleteTextures(1, &egl_buf->tex.id);
    egl_buf->tex.id = 0;
  }

  VT_TRACE(r->comp->log, "Deleted OpenGL texture for buffer %p", (void *)buf);

  if (egl_buf->egl_img != EGL_NO_IMAGE_KHR) {
    struct egl_backend_state_t *egl =
        BACKEND_DATA(r, struct egl_backend_state_t);
    eglDestroyImageKHR_ptr(egl->egl_dsp, (EGLImageKHR)egl_buf->egl_img);
    egl_buf->egl_img = EGL_NO_IMAGE_KHR;
  }

  egl_buf->tex.id = 0;
  egl_buf->tex.width = 0;
  egl_buf->tex.height = 0;

  VT_TRACE(r->comp->log, "Destroyed EGL Image handle for buffer %p",
           (void *)buf);
}

static void _egl_surface_texture_destroy(struct vt_surface_addon_t *addon) {
  VT_PROFILE_SCOPE();
  struct egl_surface_texture_t *texture =
      wl_container_of(addon, texture, addon);
  _egl_buffer_attachment_destroy(NULL, NULL, &texture->buffer);
  wl_list_remove(&texture->link);
  free(texture);
}

static struct egl_surface_texture_t *
_egl_surface_texture(struct vt_renderer_t *r, struct vt_surface_t *surface) {
  VT_PROFILE_SCOPE();
  struct vt_surface_addon_t *addon;
  wl_list_for_each(addon, &surface->addons, link) {
    if (addon->impl.destroy != _egl_surface_texture_destroy)
      continue;
    struct egl_surface_texture_t *texture =
        wl_container_of(addon, texture, addon);
    if (texture->buffer.renderer == r)
      return texture;
  }
  struct egl_surface_texture_t *texture = calloc(1, sizeof(*texture));
  if (!texture)
    return NULL;
  texture->addon.impl.name = "egl-surface-texture";
  texture->addon.impl.destroy = _egl_surface_texture_destroy;
  texture->buffer.renderer = r;
  wl_list_insert(&surface->addons, &texture->addon.link);
  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  wl_list_insert(&egl->surface_textures, &texture->link);
  return texture;
}

static bool _egl_track_rendered_buffer_use(struct vt_output_t     *output,
                                           struct vt_buffer_use_t *use) {
  VT_PROFILE_SCOPE();
  assert(output && use && use->buf);

  struct egl_output_state_t *egl_output =
      (struct egl_output_state_t *)output->user_data_render;

  assert(egl_output);

  bool needs_fence = use->release && vt_buffer_release_needs_fence(use->release);
  struct egl_rendered_buffer_use_t *egl_use = calloc(1, sizeof(*egl_use));
  if (!egl_use) {
    egl_output->release_finish_needed |= needs_fence;
    return false;
  }

  egl_use->use = vt_buffer_use_ref(use);

  wl_list_insert(egl_output->rendered_buffer_uses.prev, &egl_use->link);
  egl_output->release_fence_needed |= needs_fence;

  return true;
}

static bool _egl_gl_has_extension(const char *name) {
  GLint count = 0;
  glGetIntegerv(GL_NUM_EXTENSIONS, &count);
  for (GLint i = 0; i < count; i++) {
    const char *ext = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
    if (ext && strcmp(ext, name) == 0)
      return true;
  }
  return false;
}

static bool _egl_has_extension(const char *exts, const char *name) {
  if (!exts || !name || !*name)
    return false;
  size_t len = strlen(name);
  for (const char *p = exts; (p = strstr(p, name)); p += len) {
    if ((p == exts || p[-1] == ' ') && (p[len] == ' ' || p[len] == '\0'))
      return true;
  }
  return false;
}

static inline rn_color_t _hex_to_rn_color(uint32_t col) {
  VT_PROFILE_SCOPE();
  return (rn_color_t){
      .r = ((col >> 16) & 0xFF) / 255.0f,
      .g = ((col >> 24) & 0xFF) / 255.0f,
      .b = ((col >> 8) & 0xFF) / 255.0f,
      .a = (col & 0xFF) / 255.0f,
  };
}

// ===================================================
// =================== PUBLIC API ====================
// ===================================================

bool renderer_init_egl(struct vt_backend_t *backend, struct vt_renderer_t *r,
                       void *native_handle) {
  if (!r || !native_handle)
    return false;

  r->backend = backend;
  r->rendering_backend = VT_RENDERING_BACKEND_EGL_OPENGL;

  if (!r->user_data) {
    if (!_egl_create_renderer(r, backend->platform, native_handle, true))
      return false;
  }

  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);

  eglBindAPI(EGL_OPENGL_API);

  if (!_egl_pick_config(backend->comp, egl, backend))
    return false;

  r->_desired_render_buffer_format = egl->egl_native_vis;

  EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION,
                       3,
                       EGL_CONTEXT_MINOR_VERSION,
                       3,
                       EGL_CONTEXT_OPENGL_PROFILE_MASK,
                       EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
                       EGL_NONE};

  egl->egl_ctx =
      eglCreateContext(egl->egl_dsp, egl->egl_conf, EGL_NO_CONTEXT, ctx_attr);
  if (egl->egl_ctx == EGL_NO_CONTEXT) {
    EGLint err = eglGetError();
    VT_ERROR(r->comp->log, "eglCreateContext failed: 0x%04x (%s)", err,
             _egl_err_str(err));
    return false;
  }

  const char *vendor = eglQueryString(egl->egl_dsp, EGL_VENDOR);
  const char *version = eglQueryString(egl->egl_dsp, EGL_VERSION);

  const char *exts = eglQueryString(egl->egl_dsp, EGL_EXTENSIONS);
  if (!exts) {
    VT_ERROR(r->comp->log, "Failed to query EGL extensions.");
    return false;
  }

  egl->has_dmabuf_support =
      _egl_has_extension(exts, "EGL_EXT_image_dma_buf_import");
  egl->has_dmabuf_modifiers_support =
      _egl_has_extension(exts, "EGL_EXT_image_dma_buf_import_modifiers");
  egl->has_explicit_sync_support = true;
  /* GL extensions cannot be checked until EGL is current and Runara has
   * initialized its GLAD. See renderer_setup_renderable_output_egl(). */
  egl->has_gl_image_import_support = false;
  if (!egl->has_dmabuf_support)
    VT_WARN(backend->comp->log, "EGL_EXT_image_dma_buf_import unavailable.");

  if (_egl_has_extension(exts, "EGL_KHR_image_base") ||
      _egl_has_extension(exts, "EGL_KHR_image")) {
    eglCreateImageKHR_ptr =
        (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    eglDestroyImageKHR_ptr =
        (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    if (!eglCreateImageKHR_ptr || !eglDestroyImageKHR_ptr) {
      VT_ERROR(
          backend->comp->log,
          "Failed to load DMABUF procs, DMABUF imports will not be supported.");
      egl->has_dmabuf_support = false;
    }
  } else {
    VT_ERROR(backend->comp->log, "EGL_KHR_image_base extension not supported, "
                                 "DMABUF imports will not be supported.");
    egl->has_dmabuf_support = false;
  }

  if (egl->has_explicit_sync_support &&
      _egl_has_extension(exts, "EGL_KHR_fence_sync") &&
      _egl_has_extension(exts, "EGL_ANDROID_native_fence_sync")) {
    eglCreateSyncKHR_ptr =
        (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
    eglDestroySyncKHR_ptr =
        (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
    eglWaitSyncKHR_ptr =
        (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
    eglDupNativeFenceFDANDROID_ptr =
        (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress(
            "eglDupNativeFenceFDANDROID");

    if (!eglCreateSyncKHR_ptr || !eglDestroySyncKHR_ptr ||
        !eglWaitSyncKHR_ptr || !eglDupNativeFenceFDANDROID_ptr) {
      VT_ERROR(backend->comp->log, "Failed to load explicit sync procs, "
                                   "explicit sync will not be used.");
      egl->has_explicit_sync_support = false;
    }
  } else {
    VT_WARN(backend->comp->log, "Explicit sync extensions (EGL_KHR_fence_sync, "
                                "EGL_ANDROID_native_fence_sync) not supported, "
                                "explicit sync will not be used.");
    egl->has_explicit_sync_support = false;
  }
  VT_TRACE(r->comp->log, "EGL extensions: %s", exts);
  VT_TRACE(r->comp->log,
           "initialized (vendor=%s, version=%s) with EGL display %p", vendor,
           version, egl->egl_dsp);

  return true;
}

bool renderer_is_handle_renderable_egl(struct vt_renderer_t *renderer,
                                       void                 *native_handle) {
  if (!renderer || !renderer->comp || !renderer->comp->backend ||
      !native_handle)
    return false;
  if (renderer->user_data) {
    struct egl_backend_state_t *egl =
        BACKEND_DATA(renderer, struct egl_backend_state_t);
    if (egl->native_display == native_handle)
      return egl->egl_dsp != EGL_NO_DISPLAY;

    EGLDisplay display =
        _egl_create_display(renderer->comp, renderer->comp->backend->platform,
                            native_handle, false);
    if (display == EGL_NO_DISPLAY)
      return false;
    if (display != egl->egl_dsp)
      eglTerminate(display);
    return true;
  }
  return _egl_create_renderer(renderer, renderer->comp->backend->platform,
                              native_handle, false);
}

static bool _egl_load_dmabuf_query_procs(void) {
  if (!eglQueryDmaBufFormatsEXT_ptr)
    eglQueryDmaBufFormatsEXT_ptr =
        (PFNEGLQUERYDMABUFFORMATSEXTPROC)eglGetProcAddress(
            "eglQueryDmaBufFormatsEXT");
  if (!eglQueryDmaBufModifiersEXT_ptr)
    eglQueryDmaBufModifiersEXT_ptr =
        (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress(
            "eglQueryDmaBufModifiersEXT");

  return eglQueryDmaBufFormatsEXT_ptr && eglQueryDmaBufModifiersEXT_ptr;
}

static bool _egl_query_dmabuf_formats(struct vt_compositor_t *comp,
                                      EGLDisplay              egl_dsp,
                                      struct wl_array        *formats) {
  assert(comp && formats);

  bool skip_dcc_retile = comp->backend->platform == VT_BACKEND_DRM_GBM &&
                         getenv("VT_GL_DRM_NO_DCC_RETILE");
  wl_array_init(formats);

  // Query the available DMABUF formats
  EGLint n_formats = 0;
  /*
     we set max_formats to 0 to count the formats without retrieving them:
   *      If <max_formats> is 0, no formats are returned, but the total number
          of formats is returned in <num_formats>, and no error is generated.
    */
  if (!eglQueryDmaBufFormatsEXT_ptr(egl_dsp, 0 /*max_formats*/, NULL,
                                    &n_formats) ||
      n_formats <= 0) {
    VT_ERROR(comp->log, "No DMABUF formats available, falling back to SHM.\n");
    return false;
  }

  EGLint *dmabuf_formats = calloc((size_t)n_formats, sizeof(*dmabuf_formats));
  if (!dmabuf_formats)
    return false;

  EGLint returned_formats = 0;
  if (!eglQueryDmaBufFormatsEXT_ptr(egl_dsp, n_formats, dmabuf_formats,
                                    &returned_formats)) {
    free(dmabuf_formats);
    return false;
  }

  // query the available modifiers of each format
  for (EGLint i = 0; i < returned_formats; i++) {
    struct wl_array mods;
    wl_array_init(&mods);

    EGLint n_mods = 0;
    /* we set max_modifiers to 0 to count the modifiers without retrieving them:
     *    If <max_modifiers> is 0, no modifiers are returned, but the total
          number of modifiers is returned in <num_modifiers>, and no error is
          generated. */
    if (!eglQueryDmaBufModifiersEXT_ptr(egl_dsp, dmabuf_formats[i], 0, NULL,
                                        NULL, &n_mods) ||
        n_mods <= 0) {
      wl_array_release(&mods);
      continue;
    }

    EGLuint64KHR *egl_mods = calloc((size_t)n_mods, sizeof(*egl_mods));
    // We need to store ext_only per modifier to know if
    // the requested format-modifier combination is only
    // supported for use with the GL_TEXTURE_EXTERNAL_OES flag when importing
    // the DMABUF into a GL texture later.

    EGLBoolean *egl_ext_only = calloc((size_t)n_mods, sizeof(*egl_ext_only));

    if (!egl_mods || !egl_ext_only) {
      free(egl_mods);
      free(egl_ext_only);
      wl_array_release(&mods);
      continue;
    }

    EGLint returned_mods = 0;

    if (!eglQueryDmaBufModifiersEXT_ptr(egl_dsp, dmabuf_formats[i], n_mods,
                                        egl_mods, egl_ext_only,
                                        &returned_mods)) {
      free(egl_mods);
      free(egl_ext_only);
      wl_array_release(&mods);
      continue;
    }

    for (EGLint j = 0; j < returned_mods; j++) {
      // Desktop OpenGL Core cannot sample GL_TEXTURE_EXTERNAL_OES.
      if (egl_ext_only[j])
        continue;

      /* let us test the client layout without changing the GL render target */
      if (skip_dcc_retile && IS_AMD_FMT_MOD(egl_mods[j]) &&
          AMD_FMT_MOD_GET(DCC_RETILE, egl_mods[j]))
        continue;

      struct vt_drm_format_modifier_t *mod = wl_array_add(&mods, sizeof(*mod));

      if (!mod) {
        free(egl_mods);
        free(egl_ext_only);
        wl_array_release(&mods);
        free(dmabuf_formats);
        vt_drm_format_array_free(formats);
        return false;
      }

      mod->mod = (uint64_t)egl_mods[j];
      mod->_egl_ext_only = egl_ext_only[j] == EGL_TRUE;
    }

    free(egl_mods);
    free(egl_ext_only);

    if (mods.size == 0) {
      wl_array_release(&mods);
      continue;
    }

    struct vt_drm_format_t fmt = {0};
    vt_drm_format_init(&fmt, dmabuf_formats[i]);
    fmt.mods = mods;

    /* deep copies fmt->mods */
    if (!vt_drm_format_array_push(formats, &fmt)) {
      vt_drm_format_fini(&fmt);
      free(dmabuf_formats);
      vt_drm_format_array_free(formats);
      return false;
    }

    /* releases fmt->mods */
    vt_drm_format_fini(&fmt);
  }

  free(dmabuf_formats);
  return true;
}

bool renderer_query_dmabuf_formats_egl(struct vt_compositor_t *comp,
                                       void                   *native_handle,
                                       struct wl_array        *formats) {
  if (!comp || !native_handle || !formats)
    return false;

  /* A separate display query cannot establish desktop GL interoperability.
   * Do not advertise DMA-BUFs unless the live renderer verified it. */
  struct vt_renderer_t *active = comp->renderer;
  if (!active || !active->user_data)
    return false;
  struct egl_backend_state_t *live =
      BACKEND_DATA(active, struct egl_backend_state_t);
  if (!live->has_dmabuf_support || !live->has_gl_image_import_support ||
      !live->has_dmabuf_modifiers_support || !_egl_load_dmabuf_query_procs())
    return false;

  EGLDisplay egl_dsp;
  if (!(egl_dsp = _egl_create_display(comp, comp->backend->platform,
                                      native_handle, false))) {
    VT_ERROR(comp->log, "Failed to create EGL display.");
    return false;
  }

  bool ret = _egl_query_dmabuf_formats(comp, egl_dsp, formats);

  eglTerminate(egl_dsp);
  return ret;
}

bool renderer_query_dmabuf_formats_with_renderer_egl(
    struct vt_renderer_t *renderer, struct wl_array *formats) {
  if (!renderer || !renderer->user_data || !formats)
    return false;

  struct egl_backend_state_t *egl =
      BACKEND_DATA(renderer, struct egl_backend_state_t);

  if (!egl->has_dmabuf_support || !egl->has_gl_image_import_support ||
      !egl->has_dmabuf_modifiers_support || !_egl_load_dmabuf_query_procs()) {
    VT_ERROR(renderer->comp->log,
             "DMABUF extensions not supported, falling back to SHM.\n");
    egl->has_dmabuf_modifiers_support = false;
    egl->has_dmabuf_support = false;
    return false;
  }

  vt_drm_format_array_free(&egl->formats);

  if (!_egl_query_dmabuf_formats(renderer->comp, egl->egl_dsp, &egl->formats))
    return false;

  if (formats == &egl->formats)
    return true;

  wl_array_init(formats);

  struct vt_drm_format_t *fmt;
  wl_array_for_each(fmt, &egl->formats) {
    struct vt_drm_format_modifier_t *mod;
    wl_array_for_each(mod, &fmt->mods) {
      /* Runara samples desktop GL_TEXTURE_2D, not external textures. */
      if (mod->_egl_ext_only)
        continue;
      if (!vt_drm_format_array_push_pair(formats, fmt->format, mod->mod)) {
        vt_drm_format_array_free(formats);
        return false;
      }
    }
  }

  return true;
}

bool renderer_setup_renderable_output_egl(struct vt_renderer_t *r,
                                          struct vt_output_t   *output) {
  if (!r || !output || !r->user_data || !output->native_window)
    return false;
  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);

  if (output->render_surface)
    return true;

  struct egl_output_state_t *egl_output = calloc(1, sizeof(*egl_output));
  if (!egl_output)
    return false;

  wl_list_init(&egl_output->rendered_buffer_uses);
  struct wl_egl_window *egl_window = NULL;
  if (r->backend->platform == VT_BACKEND_WAYLAND) {
    egl_window = wl_egl_window_create(output->native_window, output->width,
                                      output->height);
    if (!egl_window) {
      VT_ERROR(r->comp->log, "Failed to create a Wayland EGL window.");
      goto fail_window;
    }
  }

  EGLNativeWindowType window =
      (EGLNativeWindowType)(egl_window ? (void *)egl_window
                                       : output->native_window);
  EGLSurface egl_surf =
      eglCreateWindowSurface(egl->egl_dsp, egl->egl_conf, window, NULL);

  if (egl_surf == EGL_NO_SURFACE) {
    EGLint err = eglGetError();
    VT_ERROR(r->comp->log, "eglCreateWindowSurface failed: 0x%04x (%s)", err,
             _egl_err_str(err));
    goto fail_window;
  }

  // Set the EGL context to correctly initialize resources for the batch
  // renderer (runara)
  if (!eglMakeCurrent(egl->egl_dsp, egl_surf, egl_surf, egl->egl_ctx)) {
    EGLint err = eglGetError();
    VT_ERROR(r->comp->log, "eglMakeCurrent failed: 0x%04x (%s)", err,
             _egl_err_str(err));
    goto fail_surface;
  }

  /* we initialize runara lazily because it needs a current gl context */
  if (!r->runara) {
    struct rn_init_options_t opts = {
        .render_backend = RN_RENDER_BACKEND_OPENGL,
        .enable_damage = true,
        .gl_load_proc = (rn_gl_load_proc)eglGetProcAddress,
        .log = {.verbose = r->comp->log.verbose,
                .log_stream = r->comp->log.stream}};
    r->runara = rn_state_init(&opts);
    if (!r->runara) {
      VT_ERROR(r->comp->log, "Failed to initialize Runara rendering engine.");
      goto fail_context;
    }

    VT_TRACE(r->comp->log, "Initialized Runara rendering engine.");
  }

  rn_result_t result = rn_gl_egl_damage_target_create(
      r->runara, egl->egl_dsp, egl_surf, &egl_output->damage_target);
  if (result != RN_OK) {
    VT_ERROR(r->comp->log, "Failed to create Runara EGL damage target: %s",
             rn_result_to_str(result));
    goto fail_context;
  }

  // Check for EGLimage -> GL texture import funcs
  if (egl->has_dmabuf_support && !egl->has_gl_image_import_support) {
    bool has_storage = _egl_gl_has_extension("GL_EXT_EGL_image_storage");
    bool has_oes = _egl_gl_has_extension("GL_OES_EGL_image");
    if (has_storage) {
      glEGLImageTargetTexStorageEXT_ptr =
          (vt_gl_egl_image_target_tex_storage_proc)eglGetProcAddress(
              "glEGLImageTargetTexStorageEXT");
    }
    if (has_oes) {
      glEGLImageTargetTexture2DOES_ptr =
          (vt_gl_egl_image_target_texture_2d_proc)eglGetProcAddress(
              "glEGLImageTargetTexture2DOES");
    }
    egl->has_gl_image_import_support =
        glEGLImageTargetTexStorageEXT_ptr || glEGLImageTargetTexture2DOES_ptr;
    if (!egl->has_gl_image_import_support)
      VT_WARN(r->comp->log, "No supported desktop GL EGLImage texture import "
                            "extension. DMABUF textures cannot be imported.");
  }

  if (egl_window)
    output->native_window = egl_window;

  output->render_surface = (void *)egl_surf;
  output->user_data_render = egl_output;

  if (getenv("VT_GL_GPU_TIMING")) {
    glGenQueries(16, egl_output->gpu_queries);
    egl_output->gpu_timing = true;
  }

  pixman_region32_union_rect(&output->damage, &output->damage, 0, 0,
                             output->width, output->height);

  vt_comp_schedule_repaint(r->comp, output);

  VT_TRACE(r->comp->log, "Created EGL render surface %p for output %p (%ux%u)",
           egl_surf, (void *)output, output->width, output->height);
  return true;

fail_context:
  eglMakeCurrent(egl->egl_dsp, EGL_NO_SURFACE, EGL_NO_SURFACE, egl->egl_ctx);
fail_surface:
  eglDestroySurface(egl->egl_dsp, egl_surf);
fail_window:
  if (egl_window)
    wl_egl_window_destroy(egl_window);

  free(egl_output);
  return false;
}

bool renderer_resize_renderable_output_egl(struct vt_renderer_t *r,
                                           struct vt_output_t   *output,
                                           int32_t w, int32_t h) {
  if (!r || !output || !output->native_window || w == 0 || h == 0)
    return false;

  if (r->backend->platform != VT_BACKEND_WAYLAND &&
      r->backend->platform != VT_BACKEND_X11)
    return true;

  if (r->backend->platform == VT_BACKEND_WAYLAND)
    wl_egl_window_resize(output->native_window, w, h, 0, 0);

  pixman_region32_union_rect(&output->damage, &output->damage, 0, 0, w, h);

  return true;
}

bool renderer_destroy_renderable_output_egl(struct vt_renderer_t *r,
                                            struct vt_output_t   *output) {
  if (!r || !r->user_data || !output->render_surface ||
      r->backend->platform == VT_BACKEND_SURFACELESS)
    return false;

  if (r->rendering_backend != VT_RENDERING_BACKEND_EGL_OPENGL)
    return false;

  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);

  // Finish GPU access before releasing retained buffer uses and native windows.
  glFinish();
  struct egl_output_state_t *egl_output = output->user_data_render;
  if (egl_output) {
    struct egl_rendered_buffer_use_t *entry, *tmp;
    wl_list_for_each_safe(entry, tmp, &egl_output->rendered_buffer_uses, link) {
      if (entry->use)
        vt_buffer_use_unref(&entry->use);
      wl_list_remove(&entry->link);
      free(entry);
    }
    rn_damage_target_destroy(r->runara, egl_output->damage_target);
    if (egl_output->gpu_timing) {
      if (egl_output->gpu_query_active)
        glEndQuery(GL_TIME_ELAPSED);
      VT_INFO(
          r->comp->log,
          "GL GPU timing: samples=%" PRIu64 " mean_ns=%" PRIu64 " pending=%u",
          egl_output->gpu_samples,
          egl_output->gpu_samples ? egl_output->gpu_ns / egl_output->gpu_samples
                                  : 0,
          egl_output->gpu_pending);
      glDeleteQueries(16, egl_output->gpu_queries);
    }
    free(egl_output);
    output->user_data_render = NULL;
  }

  // A current EGL surface is only actually destroyed once it is unbound.
  if (!eglMakeCurrent(egl->egl_dsp, EGL_NO_SURFACE, EGL_NO_SURFACE,
                      egl->egl_ctx))
    return false;

  if (!eglDestroySurface(egl->egl_dsp, (EGLSurface)output->render_surface)) {
    int32_t err = eglGetError();
    VT_ERROR(r->comp->log, "eglDestroySurface() failed: 0x%04x (%s)\n", err,
             _egl_err_str(err));
    return false;
  }
  output->render_surface = NULL;

  if (r->backend->platform == VT_BACKEND_WAYLAND && output->native_window) {
    wl_egl_window_destroy((struct wl_egl_window *)output->native_window);
    output->native_window = NULL;
  }

  VT_TRACE(r->comp->log, "Destroyed render surface.");
  return true;
}

static struct vt_egl_buffer_t *
_egl_get_or_create_egl_buffer(struct vt_renderer_t *r,
                              struct vt_buffer_t   *buf) {
  VT_PROFILE_SCOPE();
  if (!r || !buf || !r->comp)
    return NULL;

  struct vt_buffer_attachment_t *attachment =
      vt_buffer_find_attachment(buf, r, &egl_buffer_attachment_impl);

  if (attachment)
    return attachment->data;

  struct vt_egl_buffer_t *egl = calloc(1, sizeof(*egl));

  if (!egl) {
    VT_ERROR(r->comp->log, "Out of memory.");
    return NULL;
  }

  egl->renderer = r;

  attachment =
      vt_buffer_add_attachment(buf, r, egl, &egl_buffer_attachment_impl);

  if (!attachment) {
    free(egl);
    return NULL;
  }

  wl_list_insert(&r->buffer_attachments, &attachment->link_owner);

  return egl;
}

static bool _egl_import_buffer_by_deduced_type(struct vt_renderer_t    *r,
                                               struct vt_buffer_t      *buf,
                                               struct vt_egl_buffer_t  *egl_buf,
                                               const pixman_region32_t *damage,
                                               bool has_dmabuf_support) {
  VT_PROFILE_SCOPE();
  struct vt_dmabuf_attr_t dmabuf_attr = {0};

  bool have_dmabuf = vt_buffer_get_dmabuf(buf, &dmabuf_attr);

  if (have_dmabuf && has_dmabuf_support) {
    // import dmabuf
    VT_TRACE(r->comp->log, "Importing buffer as DMABUF.");
    return _egl_gl_import_buffer_dmabuf(r, &dmabuf_attr, buf, egl_buf);
  }

  struct vt_shm_attr_t shm_attr = {0};

  bool have_shm = vt_buffer_get_shm(buf, &shm_attr);

  if (have_shm) {
    // import shm
    VT_TRACE(r->comp->log, "Importing buffer as SHM.");
    return _egl_gl_import_buffer_shm(r, &shm_attr, buf, egl_buf, damage);
  }

  VT_WARN(r->comp->log, "Unknown buffer import type for buffer %p",
          (void *)buf);
  return false;
}

bool renderer_import_buffer_egl(struct vt_renderer_t    *r,
                                struct vt_buffer_t      *buf,
                                const pixman_region32_t *damage) {
  VT_PROFILE_SCOPE();
  if (!buf)
    return false;

  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);

  VT_TRACE(r->comp->log, "Importing buffer to handle %p", (void *)buf);

  struct vt_egl_buffer_t *egl_buf = _egl_get_or_create_egl_buffer(r, buf);
  if (!egl_buf)
    return false;

  return _egl_import_buffer_by_deduced_type(r, buf, egl_buf, damage,
                                            egl->has_dmabuf_support);
}

bool renderer_supports_explicit_sync_egl(struct vt_renderer_t *r) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data)
    return false;
  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  return r->comp->have_proto_dmabuf_explicit_sync &&
         egl->has_explicit_sync_support;
}

bool renderer_drop_context_egl(struct vt_renderer_t *r) {
  if (!r || !r->impl.drop_context || !r->user_data) {
    VT_ERROR(r->comp->log,
             "Renderer backend not initialized before dropping context.");
    return false;
  }
  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  if (!eglMakeCurrent(egl->egl_dsp, EGL_NO_SURFACE, EGL_NO_SURFACE,
                      EGL_NO_CONTEXT)) {
    VT_ERROR(r->comp->log, "Cannot drop context: eglMakeCurrent() failed: %s",
             _egl_err_str(eglGetError()));
    return false;
  }
  return true;
}

void renderer_set_vsync_egl(struct vt_renderer_t *r, bool vsync) {
  if (!r || !r->impl.set_vsync || !r->user_data) {
    VT_ERROR(r->comp->log,
             "Renderer backend not initialized before setting vsync.");
    return;
  }
  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  eglSwapInterval(egl->egl_dsp, (EGLint)vsync);
}

void renderer_set_clear_color_egl(struct vt_renderer_t *r,
                                  struct vt_output_t *output, uint32_t col) {
  VT_PROFILE_SCOPE();
  (void)output;

  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  if (egl->clear_color_valid && egl->clear_color == col)
    return;
  egl->clear_color = col;
  egl->clear_color_valid = true;
  rn_color_t color = _hex_to_rn_color(col);
  /* Setting the clear color must not clear pixels outside the repair region. */
  glClearColor(color.r, color.g, color.b, color.a);
}

void renderer_clear_color_buffer_egl(struct vt_renderer_t *r,
                                     struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  if (!r->comp->session_lock.active && !egl->deferred_clear) {
    /* rn_end submits the queued quads, so opaque draws can cover the clear
     * before we have to issue it. start with this back buffer's repair. */
    egl->deferred_clear = true;
    egl->clear_region_valid = true;
    pixman_region32_init(&egl->remaining_clear);
    struct rn_damage_rect_t repair;
    for (size_t i = 0; rn_get_frame_damage_rect(r->runara, i, &repair); i++) {
      if (!pixman_region32_union_rect(&egl->remaining_clear, &egl->remaining_clear,
                                      repair.x, repair.y, repair.width, repair.height)) {
        egl->clear_region_valid = false;
        break;
      }
    }

    return;
  }

  (void)output;
  rn_result_t result = rn_clear_color_buffer(r->runara);
  if (result != RN_OK)
    VT_ERROR(r->comp->log, "rn_clear_color_buffer failed: %s",
             rn_result_to_str(result));
}

bool renderer_begin_frame_egl(struct vt_renderer_t     *r,
                              struct vt_output_t       *output,
                              const struct rn_damage_t *damage) {
  VT_PROFILE_SCOPE();
  if (!r || !r->runara || !output || !output->render_surface ||
      !output->width || !output->height)
    return false;

  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  struct egl_output_state_t  *egl_output = output->user_data_render;

  EGLSurface surface = (EGLSurface)output->render_surface;
  if (eglGetCurrentContext() != egl->egl_ctx ||
      eglGetCurrentDisplay() != egl->egl_dsp ||
      eglGetCurrentSurface(EGL_DRAW) != surface ||
      eglGetCurrentSurface(EGL_READ) != surface) {
    if (!eglMakeCurrent(egl->egl_dsp, surface, surface, egl->egl_ctx)) {
      EGLint err = eglGetError();
      VT_ERROR(
          r->comp->log,
          "eglMakeCurrent() failed (renderer_begin_frame_egl): 0x%04x (%s)",
          err, _egl_err_str(err));
      return false;
    }
  }

  const struct rn_box_u32_t canvas = {0, 0, output->width, output->height};
  rn_canvas_set_bounds(r->runara, &canvas);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  /* gbm needs a new front buffer whenever the drm backend composites an output
   */
  if (!damage->count && r->backend->platform == VT_BACKEND_DRM_GBM)
    damage = NULL;

  rn_result_t result =
      rn_damage_target_set(r->runara, egl_output->damage_target);
  if (result == RN_OK)
    result = rn_set_frame_damage(r->runara, damage);

  if (result == RN_OK)
    result = rn_begin(r->runara);

  if (result != RN_OK) {
    VT_ERROR(r->comp->log, "Failed to begin Runara frame: %s",
             rn_result_to_str(result));
    return false;
  }

  if (egl_output->gpu_timing && !rn_frame_skipped(r->runara)) {
    while (egl_output->gpu_pending) {
      unsigned oldest =
          (egl_output->gpu_next + 16 - egl_output->gpu_pending) % 16;
      GLint ready = GL_FALSE;
      glGetQueryObjectiv(egl_output->gpu_queries[oldest],
                         GL_QUERY_RESULT_AVAILABLE, &ready);
      if (!ready)
        break;
      GLuint64 ns = 0;
      glGetQueryObjectui64v(egl_output->gpu_queries[oldest], GL_QUERY_RESULT,
                            &ns);
      egl_output->gpu_ns += ns;
      egl_output->gpu_samples++;
      if (egl_output->gpu_samples % 600 == 0)
        VT_INFO(r->comp->log,
                "GL GPU timing: samples=%" PRIu64 " mean_ns=%" PRIu64,
                egl_output->gpu_samples,
                egl_output->gpu_ns / egl_output->gpu_samples);
      egl_output->gpu_pending--;
    }
    if (egl_output->gpu_pending < 16) {
      glBeginQuery(GL_TIME_ELAPSED,
                   egl_output->gpu_queries[egl_output->gpu_next]);
      egl_output->gpu_query_active = true;
    }
  }

  return true;
}

static bool _egl_draw_texture(struct vt_renderer_t *r,
                              struct vt_egl_buffer_t *egl_buf, const float uv[4],
                              bool swap_uv_axes, float alpha, bool opaque,
                              struct vt_box_t *dst_box) {
  VT_PROFILE_SCOPE();
  if (egl_buf->tex.id == 0)
    return false;

  struct rn_image_t image = egl_buf->rn_img;
  memcpy(image.uv, uv, sizeof(image.uv));
  image.swap_uv_axes = swap_uv_axes;
  image.opaque = image.opaque || opaque;

  struct rn_rect_t rect = {dst_box->x, dst_box->y, dst_box->width, dst_box->height};
  if (rn_draw_texture(r->runara, &image, rect, (rn_color_t){1, 1, 1, alpha}) != RN_OK)
    return false;

  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  if (image.opaque && alpha == 1.0f && egl->deferred_clear && egl->clear_region_valid &&
      pixman_region32_not_empty(&egl->remaining_clear)) {
    pixman_region32_t drawn;
    pixman_region32_init_rect(&drawn, dst_box->x, dst_box->y, dst_box->width, dst_box->height);
    egl->clear_region_valid = pixman_region32_subtract(&egl->remaining_clear,
                                                       &egl->remaining_clear, &drawn);
    pixman_region32_fini(&drawn);
  }

  return true;
}

static bool _egl_draw_buffer(struct vt_renderer_t *r, struct vt_buffer_t *buf,
                             const float uv[4], bool swap_uv_axes, float alpha, bool opaque,
                             struct vt_box_t *dst_box) {
  VT_PROFILE_SCOPE();
  struct vt_buffer_attachment_t *attachment =
      vt_buffer_find_attachment(buf, r, &egl_buffer_attachment_impl);
  return attachment &&
         _egl_draw_texture(r, attachment->data, uv, swap_uv_axes, alpha, opaque, dst_box);
}

void renderer_draw_buffer_egl(struct vt_renderer_t   *r,
                              struct vt_output_t     *output,
                              struct vt_buffer_use_t *use,
                              struct vt_box_t        *src_box,
                              struct vt_box_t        *dst_box) {
  VT_PROFILE_SCOPE();
  if (!use || !_egl_buffer_use_is_ready(r, use))
    return;

  struct vt_egl_buffer_t *buffer = _egl_get_or_create_egl_buffer(r, use->buf);
  if (!buffer)
    return;

  if (!buffer->rn_img_registered &&
      !renderer_import_buffer_egl(r, use->buf, NULL)) {
    VT_ERROR(r->comp->log, "Failed to import buffer layer %p.",
             (void *)use->buf);
    return;
  }

  float uv[4] = {(float)src_box->x / use->buf->width,
                 (float)src_box->y / use->buf->height,
                 (float)(src_box->x + src_box->width) / use->buf->width,
                 (float)(src_box->y + src_box->height) / use->buf->height};
  if (_egl_draw_texture(r, buffer, uv, false, 1.0f, false, dst_box))
    _egl_track_rendered_buffer_use(output, use);
}

void renderer_draw_surface_egl(struct vt_renderer_t *r,
                               struct vt_output_t   *output,
                               struct vt_surface_t  *surface,
                               struct vt_box_t      *src_box,
                               struct vt_box_t      *dst_box) {
  VT_PROFILE_SCOPE();
  VT_TRACE(r->comp->log,
           "DRAW ENTER: surf=%p current_use=%p mapped=%d effective_mapped=%d",
           (void *)surface, (void *)(surface ? surface->current_buf_use : NULL),
           surface ? surface->mapped : 0,
           surface ? vt_surface_effectively_mapped(surface) : 0);

  if (!surface)
    return;

  if (!surface->current_buf_use) {
    VT_TRACE(r->comp->log,
             "Not rendering surface %p, no active buffer use on surface.",
             (void *)surface);
    return;
  }

  if (!r || !r->impl.draw_surface || !r->user_data) {
    VT_ERROR(r->comp->log,
             "Renderer backend not initialized before rendering surface.");
    return;
  }

  struct vt_buffer_use_t *use = surface->current_buf_use;
  struct vt_buffer_t     *buf = use->buf;

  if (!buf) {
    VT_WARN(r->comp->log, "Trying to render surface with NULL buffer");
    return;
  }

  if (!surface->applied.width || !surface->applied.height)
    return;

  /* Install the client's acquire wait before touching its GPU storage. */
  if (!_egl_buffer_use_is_ready(r, use))
    return;

  float uv[4];
  bool swap_uv_axes = vt_surface_texture_uv(surface, src_box, uv);
  float alpha = vt_surface_alpha(surface);
  pixman_box32_t bounds = {0, 0, surface->applied.width, surface->applied.height};
  bool opaque = pixman_region32_contains_rectangle(
                    &surface->applied.opaque_region, &bounds) == PIXMAN_REGION_IN;
  struct vt_shm_attr_t shm = {0};
  if (vt_buffer_get_shm(buf, &shm)) {
    /* shm buffers get a per-surface texture that retains the shm buffer, beause
     * client damage describes differences from the previous surface buffer.
     * thus, we need to retain the previous surface buffer to get correct
     * damage-only importing. */
    struct egl_surface_texture_t *texture = _egl_surface_texture(r, surface);
    if (!texture || !_egl_gl_import_buffer_shm(
                        r, &shm, buf, &texture->buffer,
                        texture->valid ? &surface->applied.damage : NULL))
      return;
    texture->valid = true;
    pixman_region32_clear(&surface->applied.damage);
    if (!_egl_draw_texture(r, &texture->buffer, uv, swap_uv_axes, alpha, opaque, dst_box))
      return;
  } else {
    /* a later SHM commit must not reuse pixels from before this dmabuf, so we
     * invalidate the expired per-surface SHM-backed texture. */
    struct vt_surface_addon_t *addon;
    wl_list_for_each(addon, &surface->addons, link) {
      if (addon->impl.destroy == _egl_surface_texture_destroy) {
        struct egl_surface_texture_t *texture =
            wl_container_of(addon, texture, addon);
        texture->valid = false;
      }
    }

    if (!renderer_import_buffer_egl(r, buf, &surface->applied.damage)) {
      VT_ERROR(r->comp->log, "Failed to import buffer %p for surface %p.",
               (void *)buf, (void *)surface);
      return;
    }
    pixman_region32_clear(&surface->applied.damage);
    if (!_egl_draw_buffer(r, buf, uv, swap_uv_axes, alpha, opaque, dst_box))
      return;
  }

  if (!vt_output_track_presented_surface(output, surface)) {
    VT_ERROR(r->comp->log, "Failed to track presented surface %p on output %p.",
             (void *)surface, (void *)output);
  }

  if (!_egl_track_rendered_buffer_use(output, use)) {
    VT_ERROR(r->comp->log, "Failed to track EGL buffer use %p (buffer: %p).",
             (void *)use, (void *)buf);
  }

  surface->damaged = false;

  VT_TRACE(r->comp->log,
           "Presented surface %p "
           "src=[x:%d y:%d w:%u h:%u] "
           "dst=[x:%d y:%d w:%u h:%u].",
           (void *)surface, src_box->x, src_box->y, src_box->width,
           src_box->height, dst_box->x, dst_box->y, dst_box->width,
           dst_box->height);
}

void renderer_draw_surface_simple_egl(struct vt_renderer_t *r,
                                      struct vt_output_t   *output,
                                      struct vt_surface_t *surface, float x,
                                      float y) {
  VT_PROFILE_SCOPE();
  assert(r && output && surface);
  struct vt_box_t src = (struct vt_box_t){.x = 0,
                                          .y = 0,
                                          .width = surface->applied.width,
                                          .height = surface->applied.height};
  struct vt_box_t dst = (struct vt_box_t){.x = x,
                                          .y = y,
                                          .width = surface->applied.width,
                                          .height = surface->applied.height};

  renderer_draw_surface_egl(r, output, surface, &src, &dst);
}

void renderer_draw_rect_egl(struct vt_renderer_t *r, float x, float y, float w,
                            float h, uint32_t col) {
  VT_PROFILE_SCOPE();
  if (!r || !r->impl.draw_rect || !r->user_data) {
    VT_ERROR(r->comp->log,
             "Renderer backend not initialized before rendering rectangle.");
    return;
  }

  rn_draw_rect(r->runara,
               (struct rn_rect_t){.x = x, .y = y, .width = w, .height = h},
               _hex_to_rn_color(col));
}

bool renderer_end_frame_egl(struct vt_renderer_t *r,
                            struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);
  struct egl_output_state_t  *egl_output = output->user_data_render;

  bool skipped = rn_frame_skipped(r->runara);
  if (egl->deferred_clear) {
    if (!egl->clear_region_valid || pixman_region32_not_empty(&egl->remaining_clear)) {
      rn_result_t clear = rn_clear_color_buffer(r->runara);
      if (clear != RN_OK)
        VT_ERROR(r->comp->log, "rn_clear_color_buffer failed: %s", rn_result_to_str(clear));
    }

    pixman_region32_fini(&egl->remaining_clear);
    egl->deferred_clear = false;
  }

  rn_result_t result = rn_end(r->runara);
  if (egl_output->gpu_query_active) {
    glEndQuery(GL_TIME_ELAPSED);
    egl_output->gpu_query_active = false;
    egl_output->gpu_next = (egl_output->gpu_next + 1) % 16;
    egl_output->gpu_pending++;
  }

  EGLSyncKHR release_sync = EGL_NO_SYNC_KHR;
  if (egl_output->release_finish_needed) {
    glFinish();
  } else if (egl_output->release_fence_needed) {
    if (egl->has_explicit_sync_support) {
      VT_PROFILE_SCOPE_NAMED("EGL release fence: create sync");
      /* a fence after the swap also covers the texture reads from this frame */
      release_sync = eglCreateSyncKHR_ptr(
          egl->egl_dsp, EGL_SYNC_NATIVE_FENCE_ANDROID, (EGLint[]){EGL_NONE});
    }

    if (release_sync == EGL_NO_SYNC_KHR)
      glFinish();
  }

  egl_output->release_finish_needed = false;
  egl_output->release_fence_needed = false;
  _egl_record_surface_release_fences(r, output, release_sync);
  if (result != RN_OK) {
    VT_ERROR(r->comp->log, "rn_end failed: %s", rn_result_to_str(result));
    return false;
  }

  output->frame_rendered = !skipped;
  return true;
}

bool renderer_destroy_egl(struct vt_renderer_t *r) {
  if (!r || !r->impl.destroy || !r->user_data) {
    VT_ERROR(r->comp->log,
             "Renderer backend not initialized before destroying backend.");
    return false;
  }
  struct egl_backend_state_t *egl = BACKEND_DATA(r, struct egl_backend_state_t);

  vt_drm_format_array_free(&egl->formats);

  VT_INFO(r->comp->log,
          "%" PRIu64 " draws waited on an acquire fence, %" PRIu64
          " of them not yet signaled.",
          egl->fenced_draws, egl->fence_pending_draws);

  /* GL resources must be destroyed while the renderer's context is current. */
  if (eglGetCurrentContext() != egl->egl_ctx) {
    VT_ERROR(r->comp->log,
             "Cannot tear down Runara without current EGL context.");
    return false;
  }
  struct egl_surface_texture_t *texture, *tmp;
  wl_list_for_each_safe(texture, tmp, &egl->surface_textures, link)
      vt_surface_addon_destroy(&texture->addon);
  if (r->runara) {
    rn_state_fini(r->runara);
    r->runara = NULL;
  }

  eglMakeCurrent(egl->egl_dsp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (egl->egl_ctx != EGL_NO_CONTEXT) {
    if (!eglDestroyContext(egl->egl_dsp, egl->egl_ctx)) {
      VT_ERROR(r->comp->log, "eglDestroyContext() failed: %s",
               _egl_err_str(eglGetError()));
      return false;
    }
    egl->egl_ctx = EGL_NO_CONTEXT;
  }

  if (!eglTerminate(egl->egl_dsp)) {
    VT_ERROR(r->comp->log, "eglTerminate() failed: %s",
             _egl_err_str(eglGetError()));
    return false;
  }

  r->user_data = NULL;

  return true;
}
