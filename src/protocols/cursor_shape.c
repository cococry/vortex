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

#include "cursor_shape.h"
#include "cursor-shape-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "src/input/wl_seat.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_cursor_shape_device_t {
  struct wl_resource *pointer;
  struct wl_listener  pointer_destroy;
};

static const struct {
  const char *name, *fallback;
} shape_names[VT_CURSOR_SHAPE_COUNT] = {
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT] = {"default", "left_ptr"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CONTEXT_MENU] = {"context-menu",
                                                      "left_ptr"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP] = {"help", "question_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER] = {"pointer", "hand2"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS] = {"progress", "left_ptr_watch"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT] = {"wait", "watch"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL] = {"cell", "plus"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR] = {"crosshair", "cross"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT] = {"text", "xterm"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT] = {"vertical-text",
                                                       "xterm"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS] = {"alias", "dnd-link"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY] = {"copy", "dnd-copy"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE] = {"move", "fleur"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP] = {"no-drop", "dnd-none"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED] = {"not-allowed",
                                                     "crossed_circle"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB] = {"grab", "openhand"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING] = {"grabbing", "closedhand"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE] = {"e-resize", "right_side"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE] = {"n-resize", "top_side"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE] = {"ne-resize",
                                                   "top_right_corner"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE] = {"nw-resize",
                                                   "top_left_corner"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE] = {"s-resize", "bottom_side"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE] = {"se-resize",
                                                   "bottom_right_corner"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE] = {"sw-resize",
                                                   "bottom_left_corner"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE] = {"w-resize", "left_side"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE] = {"ew-resize",
                                                   "sb_h_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE] = {"ns-resize",
                                                   "sb_v_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE] = {"nesw-resize",
                                                     "fd_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE] = {"nwse-resize",
                                                     "bd_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE] = {"col-resize",
                                                    "sb_h_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE] = {"row-resize",
                                                    "sb_v_double_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL] = {"all-scroll", "fleur"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_IN] = {"zoom-in", "plus"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT] = {"zoom-out", "minus"},
#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK_SINCE_VERSION
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK] = {"dnd-ask", "question_arrow"},
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE] = {"all-resize", "fleur"},
#endif
};

static void _cursor_shape_destroy(struct wl_client   *client,
                                  struct wl_resource *res);

static void _cursor_shape_unbind(struct wl_resource *res);

static void _cursor_shape_pointer_destroy(struct wl_listener *listener,
                                          void               *data);

static void _cursor_shape_set(struct wl_client *client, struct wl_resource *res,
                              uint32_t serial, uint32_t shape);

static void _cursor_shape_get_pointer(struct wl_client   *client,
                                      struct wl_resource *res, uint32_t id,
                                      struct wl_resource *pointer);

static void _cursor_shape_get_tablet_tool(struct wl_client   *client,
                                          struct wl_resource *res, uint32_t id,
                                          struct wl_resource *tool);

static void _cursor_shape_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id);

static const struct wp_cursor_shape_device_v1_interface shape_device_impl = {
    .destroy = _cursor_shape_destroy,
    .set_shape = _cursor_shape_set,
};

static const struct wp_cursor_shape_manager_v1_interface shape_manager_impl = {
    .destroy = _cursor_shape_destroy,
    .get_pointer = _cursor_shape_get_pointer,
    .get_tablet_tool_v2 = _cursor_shape_get_tablet_tool,
};

static void _cursor_shape_destroy(struct wl_client   *client,
                                  struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _cursor_shape_unbind(struct wl_resource *res) {
  struct vt_cursor_shape_device_t *device = wl_resource_get_user_data(res);

  if (!device)
    return;

  wl_list_remove(&device->pointer_destroy.link);
  free(device);
}

static void _cursor_shape_pointer_destroy(struct wl_listener *listener,
                                          void               *data) {
  (void)data;
  struct vt_cursor_shape_device_t *device =
      wl_container_of(listener, device, pointer_destroy);
  wl_list_remove(&listener->link);
  wl_list_init(&listener->link);
  device->pointer = NULL;
}

static void _cursor_shape_set(struct wl_client *client, struct wl_resource *res,
                              uint32_t serial, uint32_t shape) {
  struct vt_cursor_shape_device_t *device = wl_resource_get_user_data(res);

  if (!device || !device->pointer)
    return;

  if (!wp_cursor_shape_device_v1_shape_is_valid(shape,
                                                wl_resource_get_version(res))) {
    wl_resource_post_error(res, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
                           "invalid cursor shape %u", shape);
    return;
  }

  struct vt_pointer_t *pointer = wl_resource_get_user_data(device->pointer);

  if (!pointer || !vt_seat_pointer_cursor_allowed(pointer, client, serial))
    return;

  vt_seat_pointer_set_shape(pointer, shape, shape_names[shape].name,
                            shape_names[shape].fallback);
}

static void _cursor_shape_get_pointer(struct wl_client   *client,
                                      struct wl_resource *res, uint32_t id,
                                      struct wl_resource *pointer) {
  struct vt_cursor_shape_device_t *device = calloc(1, sizeof(*device));

  if (!device) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct wl_resource *shape =
      wl_resource_create(client, &wp_cursor_shape_device_v1_interface,
                         wl_resource_get_version(res), id);

  if (!shape) {
    free(device);
    wl_resource_post_no_memory(res);
    return;
  }

  device->pointer = pointer;
  device->pointer_destroy.notify = _cursor_shape_pointer_destroy;
  wl_resource_add_destroy_listener(pointer, &device->pointer_destroy);
  wl_resource_set_implementation(shape, &shape_device_impl, device,
                                 _cursor_shape_unbind);
}

static void _cursor_shape_get_tablet_tool(struct wl_client   *client,
                                          struct wl_resource *res, uint32_t id,
                                          struct wl_resource *tool) {
  (void)tool;
  /* no tablet tools are advertised, so there is no tablet cursor to manage */
  struct wl_resource *shape =
      wl_resource_create(client, &wp_cursor_shape_device_v1_interface,
                         wl_resource_get_version(res), id);

  if (!shape) {
    wl_resource_post_no_memory(res);
    return;
  }

  wl_resource_set_implementation(shape, &shape_device_impl, NULL, NULL);
}

static void _cursor_shape_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &wp_cursor_shape_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &shape_manager_impl, NULL, NULL);
}

bool vt_proto_cursor_shape_init(struct vt_compositor_t *comp) {
#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK_SINCE_VERSION
  const int version = 2;
#else
  const int version = 1;
#endif
  return wl_global_create(comp->wl.dsp, &wp_cursor_shape_manager_v1_interface,
                          version, NULL, _cursor_shape_bind) != NULL;
}
