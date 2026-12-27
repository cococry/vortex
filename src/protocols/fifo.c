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

#include "fifo.h"
#include "fifo-v1-server-protocol.h"
#include "src/core/compositor.h"
#include "src/core/content_update.h"
#include "src/core/scene.h"
#include "src/core/surface.h"

#include <wayland-server.h>

#define FIFO_FALLBACK_DELAY_MS 250

static void _fifo_destroy(struct wl_client *client, struct wl_resource *res);

static void _fifo_unbind(struct wl_resource *res);

static struct vt_surface_t *_fifo_get_surface(struct wl_resource *res);

static void _fifo_set_barrier(struct wl_client   *client,
                              struct wl_resource *res);

static void _fifo_wait_barrier(struct wl_client   *client,
                               struct wl_resource *res);

static void _fifo_get(struct wl_client *client, struct wl_resource *res,
                      uint32_t id, struct wl_resource *surface);

static void _fifo_bind(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id);

static void _fifo_clear_barrier(struct vt_surface_t *surf);

static int _fifo_fallback(void *data);

static const struct wp_fifo_manager_v1_interface manager_impl = {
    .destroy = _fifo_destroy,
    .get_fifo = _fifo_get,
};

static const struct wp_fifo_v1_interface fifo_impl = {
    .destroy = _fifo_destroy,
    .set_barrier = _fifo_set_barrier,
    .wait_barrier = _fifo_wait_barrier,
};

static void _fifo_destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _fifo_unbind(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (surf)
    surf->fifo.res = NULL;
}

static struct vt_surface_t *_fifo_get_surface(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (!surf)
    wl_resource_post_error(res, WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                           "fifo surface has been destroyed");

  return surf;
}

static void _fifo_set_barrier(struct wl_client   *client,
                              struct wl_resource *res) {
  (void)client;
  struct vt_surface_t *surf = _fifo_get_surface(res);

  if (surf)
    surf->pending.fifo_set_barrier = true;
}

static void _fifo_wait_barrier(struct wl_client   *client,
                               struct wl_resource *res) {
  (void)client;
  struct vt_surface_t *surf = _fifo_get_surface(res);

  if (surf)
    surf->pending.fifo_wait_barrier = true;
}

static void _fifo_get(struct wl_client *client, struct wl_resource *res,
                      uint32_t id, struct wl_resource *surface) {
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (surf && surf->fifo.res) {
    wl_resource_post_error(res, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS,
                           "surface already has a fifo object");
    return;
  }

  struct wl_resource *fifo = wl_resource_create(
      client, &wp_fifo_v1_interface, wl_resource_get_version(res), id);

  if (!fifo) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (surf)
    surf->fifo.res = fifo;

  wl_resource_set_implementation(fifo, &fifo_impl, surf, _fifo_unbind);
}

static void _fifo_bind(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &wp_fifo_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

static void _fifo_clear_barrier(struct vt_surface_t *surf) {
  if (!surf->fifo.fallback)
    return;

  wl_event_source_remove(surf->fifo.fallback);
  surf->fifo.fallback = NULL;
  wl_list_remove(&surf->fifo.link);
  wl_list_init(&surf->fifo.link);
}

static int _fifo_fallback(void *data) {
  struct vt_surface_t *surf = data;
  _fifo_clear_barrier(surf);
  vt_content_update_resume_surface(surf);
  return 0;
}

bool vt_proto_fifo_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &wp_fifo_manager_v1_interface, 1, NULL,
                          _fifo_bind) != NULL;
}

void vt_proto_fifo_apply(struct vt_surface_t *surf) {
  if (!surf->scene_node || !vt_surface_effectively_mapped(surf))
    return;

  struct vt_output_t *output =
      vt_scene_node_primary_output(surf->comp, surf->scene_node);

  if (!output || !output->proto.global)
    return;

  if (!surf->fifo.fallback) {
    surf->fifo.fallback =
        wl_event_loop_add_timer(surf->comp->wl.evloop, _fifo_fallback, surf);

    if (!surf->fifo.fallback)
      return;
  }

  if (wl_event_source_timer_update(surf->fifo.fallback,
                                   FIFO_FALLBACK_DELAY_MS) < 0) {
    _fifo_clear_barrier(surf);
    return;
  }

  wl_list_remove(&surf->fifo.link);
  wl_list_insert(&output->fifo_pending, &surf->fifo.link);

  if (!output->needs_repaint &&
      !vt_scene_surface_occluded_on_output(surf, output)) {
    const struct vt_box_t *box =
        vt_scene_node_get_global_bounds(surf->scene_node);
    int32_t x = VT_MAX(box->x, output->x) - output->x;
    int32_t y = VT_MAX(box->y, output->y) - output->y;
    vt_output_damage_logical(output, (struct vt_box_t){x, y, 1, 1});
    vt_comp_schedule_repaint(surf->comp, output);
  }
}

void vt_proto_fifo_output_latch(struct vt_output_t *output) {
  if (wl_list_empty(&output->fifo_pending))
    return;

  wl_list_insert_list(output->fifo_inflight.prev, &output->fifo_pending);
  wl_list_init(&output->fifo_pending);
}

void vt_proto_fifo_output_presented(struct vt_output_t *output) {
  while (!wl_list_empty(&output->fifo_inflight)) {
    struct vt_surface_t *surf =
        wl_container_of(output->fifo_inflight.next, surf, fifo.link);
    _fifo_clear_barrier(surf);
    vt_content_update_resume_surface(surf);
  }
}

void vt_proto_fifo_output_removed(struct vt_output_t *output) {
  vt_proto_fifo_output_latch(output);
  vt_proto_fifo_output_presented(output);
}

void vt_proto_fifo_surface_destroy(struct vt_surface_t *surf) {
  if (surf->fifo.res) {
    wl_resource_set_user_data(surf->fifo.res, NULL);
    surf->fifo.res = NULL;
  }

  _fifo_clear_barrier(surf);
}
