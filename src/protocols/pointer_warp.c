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

#include "pointer_warp.h"
#include "pointer-warp-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "src/core/scene.h"
#include "src/core/surface.h"
#include "src/input/wl_seat.h"

#include <wayland-server.h>

static void _warp_destroy(struct wl_client *client, struct wl_resource *res);

static void _warp_pointer(struct wl_client *client, struct wl_resource *res,
                          struct wl_resource *surface,
                          struct wl_resource *pointer, wl_fixed_t x,
                          wl_fixed_t y, uint32_t serial);

static void _warp_bind(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id);

static const struct wp_pointer_warp_v1_interface warp_impl = {
    .destroy = _warp_destroy,
    .warp_pointer = _warp_pointer,
};

static void _warp_destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _warp_pointer(struct wl_client *client, struct wl_resource *res,
                          struct wl_resource *surface,
                          struct wl_resource *pointer, wl_fixed_t x,
                          wl_fixed_t y, uint32_t serial) {
  (void)res;
  struct vt_pointer_t *ptr = wl_resource_get_user_data(pointer);
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (!ptr || !surf || !vt_seat_pointer_cursor_allowed(ptr, client, serial))
    return;

  struct vt_seat_t *seat = ptr->seat;

  if (seat->ptr_focus.surf != surf || seat->pointer_constraint ||
      seat->drag.origin || !vt_surface_effectively_mapped(surf) ||
      !surf->scene_node)
    return;

  double sx = wl_fixed_to_double(x), sy = wl_fixed_to_double(y);

  if (sx < 0 || sy < 0 || sx >= surf->applied.width ||
      sy >= surf->applied.height)
    return;

  if (!surf->applied.input_region_infinite &&
      !pixman_region32_contains_point(&surf->applied.input_region, sx, sy,
                                      NULL))
    return;

  const struct vt_box_t *box =
      vt_scene_node_get_global_bounds(surf->scene_node);
  vt_seat_pointer_warp(seat, box->x + sx, box->y + sy);
}

static void _warp_bind(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &wp_pointer_warp_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &warp_impl, NULL, NULL);
}

bool vt_proto_pointer_warp_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &wp_pointer_warp_v1_interface, 1, NULL,
                          _warp_bind) != NULL;
}
