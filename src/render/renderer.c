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

#include "renderer.h"
#include "config.h"
#include "core/util.h"
#include <runara/runara.h>

#if VT_HAS_OPENGL
#include "gl/egl_gl.h"
#endif

#if VT_HAS_VULKAN
#include "vk/vulkan.h"
#endif

#define _SUBSYS_NAME "RENDERER"

bool vt_renderer_defer_clear(struct vt_renderer_t *r) {
  if (r->comp->session_lock.active || r->deferred_clear)
    return false;

  /* rn_end submits the queued quads, so opaque draws can cover the clear
   * before we have to issue it. start with this back buffer's repair. */
  r->deferred_clear = true;
  r->clear_region_valid = true;
  pixman_region32_init(&r->remaining_clear);
  struct rn_damage_rect_t repair;

  for (size_t i = 0; rn_get_frame_damage_rect(r->runara, i, &repair); i++) {
    if (!pixman_region32_union_rect(&r->remaining_clear, &r->remaining_clear,
                                    repair.x, repair.y, repair.width,
                                    repair.height)) {
      r->clear_region_valid = false;
      break;
    }
  }

  return true;
}

void vt_renderer_cover_clear(struct vt_renderer_t  *r,
                             const struct vt_box_t *dst) {
  if (!r->deferred_clear || !r->clear_region_valid ||
      !pixman_region32_not_empty(&r->remaining_clear))
    return;

  pixman_region32_t drawn;
  pixman_region32_init_rect(&drawn, dst->x, dst->y, dst->width, dst->height);
  r->clear_region_valid = pixman_region32_subtract(&r->remaining_clear,
                                                   &r->remaining_clear, &drawn);
  pixman_region32_fini(&drawn);
}

bool vt_renderer_finish_clear(struct vt_renderer_t *r) {
  if (!r->deferred_clear)
    return false;

  bool needed =
      !r->clear_region_valid || pixman_region32_not_empty(&r->remaining_clear);
  pixman_region32_fini(&r->remaining_clear);
  r->deferred_clear = false;
  return needed;
}

void vt_renderer_implement(struct vt_renderer_t       *renderer,
                           enum vt_rendering_backend_t backend) {
#if VT_HAS_OPENGL
  if (backend == VT_RENDERING_BACKEND_EGL_OPENGL) {
    renderer->impl = (struct vt_renderer_interface_t){
        .init = renderer_init_egl,
        .is_handle_renderable = renderer_is_handle_renderable_egl,
        .query_dmabuf_formats = renderer_query_dmabuf_formats_egl,
        .query_dmabuf_formats_with_renderer =
            renderer_query_dmabuf_formats_with_renderer_egl,
        .setup_renderable_output = renderer_setup_renderable_output_egl,
        .resize_renderable_output = renderer_resize_renderable_output_egl,
        .destroy_renderable_output = renderer_destroy_renderable_output_egl,
        .prepare_layer = renderer_prepare_layer_egl,
        .drop_context = renderer_drop_context_egl,
        .supports_explicit_sync = renderer_supports_explicit_sync_egl,
        .set_vsync = renderer_set_vsync_egl,
        .set_clear_color = renderer_set_clear_color_egl,
        .clear_color_buffer = renderer_clear_color_buffer_egl,
        .begin_frame = renderer_begin_frame_egl,
        .draw_buffer = renderer_draw_buffer_egl,
        .draw_surface = renderer_draw_surface_egl,
        .draw_surface_simple = renderer_draw_surface_simple_egl,
        .draw_rect = renderer_draw_rect_egl,
        .end_frame = renderer_end_frame_egl,
        .destroy = renderer_destroy_egl};
    VT_INFO(renderer->comp->log,
            "Implemented OpenGL renderer (Runara %s, OpenGL 3.3 backend).",
            VT_RUNARA_VERSION);
  }
#endif
#if VT_HAS_VULKAN
  if (backend == VT_RENDERING_BACKEND_VULKAN) {
    renderer->impl = (struct vt_renderer_interface_t){
        .init = renderer_init_vk,
        .query_render_formats = renderer_query_render_formats_vk,
        .is_handle_renderable = renderer_is_handle_renderable_vk,
        .query_dmabuf_formats = renderer_query_dmabuf_formats_vk,
        .query_dmabuf_formats_with_renderer =
            renderer_query_dmabuf_formats_with_renderer_vk,
        .setup_renderable_output = renderer_setup_renderable_output_vk,
        .resize_renderable_output = renderer_resize_renderable_output_vk,
        .destroy_renderable_output = renderer_destroy_renderable_output_vk,
        .import_buffer = renderer_import_buffer_vk,
        .is_dmabuf_importable = renderer_is_dmabuf_importable_vk,
        .drop_context = renderer_drop_context_vk,
        .supports_explicit_sync = renderer_supports_explicit_sync_vk,
        .set_vsync = renderer_set_vsync_vk,
        .set_clear_color = renderer_set_clear_color_vk,
        .clear_color_buffer = renderer_clear_color_buffer_vk,
        .begin_frame = renderer_begin_frame_vk,
        .draw_buffer = renderer_draw_buffer_vk,
        .draw_surface = renderer_draw_surface_vk,
        .draw_surface_simple = renderer_draw_surface_simple_vk,
        .draw_rect = renderer_draw_rect_vk,
        .end_frame = renderer_end_frame_vk,
        .destroy = renderer_destroy_vk};
    VT_INFO(renderer->comp->log,
            "Implemented Vulkan renderer (Runara %s, Vulkan backend).",
            VT_RUNARA_VERSION);
  }
#elif !VT_HAS_OPENGL
#error "No renderer is enabled."
#endif
}

bool vt_renderer_try_fallback(struct vt_renderer_t *renderer,
                              void                 *backend_handle) {
  assert(renderer);

#if VT_HAS_VULKAN && VT_HAS_OPENGL
  struct vt_compositor_t *c = renderer->comp;
  struct vt_backend_t    *backend = renderer->comp->backend;
  VT_INFO(c->log,
          "Primary renderer failed to initialize, trying secondary options.");
  // Try all other built renderers

  for (enum vt_rendering_backend_t try = VT_RENDERING_BACKEND_EGL_OPENGL;
       try < VT_RENDERING_BACKEND_VULKAN; try++) {
    if (try == backend->comp->renderer->rendering_backend) {
      continue;
    }
    // Try again with different backend
    vt_renderer_implement(backend->comp->renderer, try);

    if (!backend->comp->renderer->impl.init(
            c->backend, c->backend->comp->renderer, backend_handle)) {
      log_fatal(c->log, "All available renderers failed to initialize.");
      return false;
    }
    return true;
  }
#else
  (void)renderer;
  (void)backend_handle;
  return false;
#endif
  return false;
}
