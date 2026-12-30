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

#include "fb.h"
#include "gbm_allocator.h"
#include "prime.h"
#include "src/core/profiling.h"
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drmMode.h>

#define _SUBSYS_NAME "DRM"

struct drm_gbm_fb_t {
  int                       drm_fd;
  uint32_t                  id;
  struct vt_drm_fb_layout_t layout;
};

static void _drm_fb_gbm_destroy(struct gbm_bo *bo, void *data);

static void _drm_fb_gbm_destroy(struct gbm_bo *bo, void *data) {
  (void)bo;
  struct drm_gbm_fb_t *fb = data;

  drmModeRmFB(fb->drm_fd, fb->id);
  free(fb);
}

static void _drm_fb_attachment_destroy(struct vt_buffer_t *buf,
                                       const void *owner, void *data) {
  (void)buf;

  drm_fb_finish((struct vt_drm_backend_state_t *)owner, data);
  free(data);
}

static const struct vt_buffer_attachment_implementation_t fb_attachment_impl = {
    .destroy = _drm_fb_attachment_destroy,
};

void drm_fb_cache_finish(struct vt_drm_backend_state_t *drm) {
  struct vt_buffer_attachment_t *attachment, *next;

  wl_list_for_each_safe(attachment, next, &drm->framebuffer_attachments,
                        link_owner) {

    wl_list_remove(&attachment->link_owner);
    wl_list_remove(&attachment->link_buf);
    _drm_fb_attachment_destroy(attachment->buf, drm, attachment->data);
    free(attachment);
  }
}

static bool _drm_fb_add(struct vt_drm_backend_state_t *drm,
                        struct vt_drm_framebuffer_t *fb, uint32_t width,
                        uint32_t height, uint32_t format, uint32_t handles[4],
                        uint32_t strides[4], uint32_t offsets[4],
                        uint64_t modifier, uint32_t num_planes) {
  VT_PROFILE_SCOPE();
  assert(drm && fb);
  assert(num_planes > 0 && num_planes <= 4);

  int      ret = -1;
  uint64_t fb_modifier = DRM_FORMAT_MOD_INVALID;

  if (drm->caps[VT_DRM_CAP_ADDFB2_MODIFIERS] &&
      modifier != DRM_FORMAT_MOD_INVALID) {
    uint64_t modifiers[4] = {0};

    for (uint32_t i = 0; i < num_planes; i++)
      modifiers[i] = modifier;

    ret = drmModeAddFB2WithModifiers(drm->drm_fd, width, height, format,
                                     handles, strides, offsets, modifiers,
                                     &fb->id, DRM_MODE_FB_MODIFIERS);

    if (ret == 0)
      fb_modifier = modifier;
  }

  if (ret != 0 && (modifier == DRM_FORMAT_MOD_INVALID ||
                   modifier == DRM_FORMAT_MOD_LINEAR)) {
    ret = drmModeAddFB2(drm->drm_fd, width, height, format, handles, strides,
                        offsets, &fb->id, 0);
  }

  if (ret != 0) {
    VT_ERROR(drm->comp->log,
             "Failed to create DRM framebuffer "
             "(%ux%u, format=0x%08x, modifier=0x%016" PRIx64 ", planes=%u): %s",
             width, height, format, modifier, num_planes, strerror(errno));

    for (uint32_t i = 0; i < num_planes; i++) {
      VT_ERROR(drm->comp->log, "  plane %u: handle=%u stride=%u offset=%u", i,
               handles[i], strides[i], offsets[i]);
    }
    return false;
  }

  fb->layout = (struct vt_drm_fb_layout_t){
      .modifier = fb_modifier,
      .width = width,
      .height = height,
      .format = format,
      .num_planes = num_planes,
  };
  memcpy(fb->layout.strides, strides, num_planes * sizeof(*strides));
  memcpy(fb->layout.offsets, offsets, num_planes * sizeof(*offsets));
  return true;
}

static bool _drm_fb_import_buffer(struct vt_drm_backend_state_t *drm,
                                  struct vt_drm_framebuffer_t   *fb,
                                  struct vt_buffer_t            *buf) {
  VT_PROFILE_SCOPE();

  if (!drm || !fb || !buf)
    return false;

  memset(fb, 0, sizeof(*fb));

  struct gbm_bo *bo = drm_gbm_buffer_allocator_get_bo(buf);

  if (bo) {
    /* PRIME imports through the same device that allocated the bo
     * only alias GBM's handle without a kernel reference. */
    if (!drm_fb_init_from_gbm(drm, fb, bo, NULL))
      return false;
    fb->buf = vt_buffer_ref(buf);
    return true;
  }

  struct vt_dmabuf_attr_t attr = {0};

  if (!vt_buffer_get_dmabuf(buf, &attr) || attr.num_planes <= 0 ||
      attr.num_planes > 4) {
    return false;
  }

  uint32_t handles[4] = {0};
  uint32_t strides[4] = {0};
  uint32_t offsets[4] = {0};

  if (!drm_prime_import_dmabuf(drm->drm_fd, &attr, handles))
    return false;

  for (int32_t i = 0; i < attr.num_planes; i++) {
    strides[i] = attr.strides[i];
    offsets[i] = attr.offsets[i];
  }

  bool added =
      _drm_fb_add(drm, fb, attr.width, attr.height, attr.format, handles,
                  strides, offsets, attr.mod, attr.num_planes);
  /* after AddFB2 the framebuffer holds its own reference to the buffer */
  drm_prime_close_handles(drm->drm_fd, handles);

  if (!added)
    return false;

  fb->buf = vt_buffer_ref(buf);

  return true;
}

bool drm_fb_init_from_buffer(struct vt_drm_backend_state_t *drm,
                             struct vt_drm_framebuffer_t   *fb,
                             struct vt_buffer_t            *buf) {
  VT_PROFILE_SCOPE();

  if (!drm || !fb || !buf || buf->retired_target)
    return false;

  memset(fb, 0, sizeof(*fb));

  if (buf->target) {
    struct vt_output_t           *output = buf->target->output;
    struct vt_drm_output_state_t *state = output->user_data;

    if (state->drm_backend != drm)
      return false;

    /* importing our own DMA-BUF would alias GBM's handle */
    *fb = state->render_fbs[buf->target - output->render_buffers];
    fb->cached = true;
    fb->buf = vt_buffer_ref(buf);
    return true;
  }

  struct vt_buffer_attachment_t *attachment =
      vt_buffer_find_attachment(buf, drm, &fb_attachment_impl);

  if (!attachment) {

    struct vt_drm_framebuffer_t *imported = calloc(1, sizeof(*imported));

    if (!imported)
      return false;

    if (!_drm_fb_import_buffer(drm, imported, buf)) {

      free(imported);
      return false;
    }

    attachment =
        vt_buffer_add_attachment(buf, drm, imported, &fb_attachment_impl);

    if (!attachment) {

      drm_fb_finish(drm, imported);
      free(imported);
      return false;
    }

    vt_buffer_unref(&imported->buf);
    wl_list_insert(&drm->framebuffer_attachments, &attachment->link_owner);
  }

  *fb = *(struct vt_drm_framebuffer_t *)attachment->data;
  fb->buf = vt_buffer_ref(buf);
  fb->cached = true;

  return true;
}

bool drm_fb_init_from_gbm(struct vt_drm_backend_state_t *drm,
                          struct vt_drm_framebuffer_t *fb, struct gbm_bo *bo,
                          struct gbm_surface *surf) {
  VT_PROFILE_SCOPE();

  if (!drm || !fb || !bo)
    return false;

  memset(fb, 0, sizeof(*fb));

  struct gbm_device   *device = gbm_bo_get_device(bo);
  bool                 import = gbm_device_get_fd(device) != drm->drm_fd;
  bool                 cacheable = surf && device == drm->native_handle;
  struct drm_gbm_fb_t *cached = cacheable ? gbm_bo_get_user_data(bo) : NULL;

  if (cached) {
    fb->id = cached->id;
    fb->layout = cached->layout;
    fb->cached = true;
    fb->_gbm_bo = bo;
    fb->_gbm_surface = surf;
    return true;
  }

  uint32_t width = gbm_bo_get_width(bo);
  uint32_t height = gbm_bo_get_height(bo);
  uint32_t format = gbm_bo_get_format(bo);
  uint64_t modifier = gbm_bo_get_modifier(bo);

  int plane_count = gbm_bo_get_plane_count(bo);

  if (plane_count <= 0 || plane_count > 4)
    return false;

  uint32_t handles[4] = {0};
  uint32_t strides[4] = {0};
  uint32_t offsets[4] = {0};

  if (import) {
    if (!drm_prime_import_gbm_bo(drm->drm_fd, bo, handles))
      return false;
  } else {
    for (int i = 0; i < plane_count; i++) {
      handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;

      if (handles[i] == 0)
        return false;
    }
  }

  for (int i = 0; i < plane_count; i++) {
    strides[i] = gbm_bo_get_stride_for_plane(bo, i);
    offsets[i] = gbm_bo_get_offset(bo, i);
  }

  bool added = _drm_fb_add(drm, fb, width, height, format, handles, strides,
                           offsets, modifier, plane_count);

  if (import)
    drm_prime_close_handles(drm->drm_fd, handles);

  if (!added)
    return false;

  if (cacheable) {
    cached = malloc(sizeof(*cached));

    if (cached) {
      /* the surface can hand us the same BO again after we unlock it */
      *cached = (struct drm_gbm_fb_t){
          .drm_fd = drm->drm_fd, .id = fb->id, .layout = fb->layout};
      gbm_bo_set_user_data(bo, cached, _drm_fb_gbm_destroy);
      fb->cached = true;
    }
  }

  fb->_gbm_bo = bo;
  fb->_gbm_surface = surf;

  return true;
}

void drm_fb_finish(struct vt_drm_backend_state_t *drm,
                   struct vt_drm_framebuffer_t   *fb) {
  VT_PROFILE_SCOPE();

  if (!drm || !fb)
    return;

  if (!fb->cached && fb->id != 0)
    drmModeRmFB(drm->drm_fd, fb->id);

  if (fb->buf)
    vt_buffer_unref(&fb->buf);

  if (fb->_gbm_bo && fb->_gbm_surface)
    gbm_surface_release_buffer(fb->_gbm_surface, fb->_gbm_bo);

  memset(fb, 0, sizeof(*fb));
}
