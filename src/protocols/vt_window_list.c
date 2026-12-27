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

#include "vt_window_list.h"
#include "core/core_types.h"
#include "core/scene.h"
#include "core/surface.h"
#include "foreign_toplevel_list.h"
#include "vt-window-list-v1-server-protocol.h"
#include "vt_surface.h"
#include "xdg_shell.h"
#include <stdlib.h>

struct vt_window_list_t {
  struct wl_resource         *res;
  struct vt_window_manager_t *wm;
  struct wl_list              link, handles;
  uint32_t                    events;
};

struct vt_window_info_t {
  struct wl_resource      *res;
  struct vt_window_list_t *list;
  struct vt_window_t      *win;
  struct wl_list           list_link, window_link;
  struct vt_box_t          geometry;
  uint32_t                 mode;
  bool                     minimized;
};

static void _list_destroy(struct wl_client *client, struct wl_resource *res);
static void _list_unbind(struct wl_resource *res);
static void _info_unbind(struct wl_resource *res);
static void _info_metadata(struct vt_window_info_t  *info,
                           struct vt_xdg_toplevel_t *top);
static void _info_state(struct vt_window_info_t  *info,
                        struct vt_xdg_toplevel_t *top);
static void _list_add(struct vt_window_list_t  *list,
                      struct vt_xdg_toplevel_t *top);
static void _list_focus(struct vt_window_list_t *list);
static void _list_subscribe(struct wl_client *client, struct wl_resource *res,
                            uint32_t events);
static void _list_bind(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id);

static const struct vt_window_list_v1_interface list_impl = {
    .destroy = _list_destroy,
    .subscribe = _list_subscribe,
};

static void _get_surfaces(struct wl_client *client, struct wl_resource *res,
                          uint32_t id);

static const struct vt_window_info_v1_interface info_impl = {
    .get_surfaces = _get_surfaces,
    .destroy = _list_destroy,
};

static void _list_destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _list_unbind(struct wl_resource *res) {
  struct vt_window_list_t *list = wl_resource_get_user_data(res);
  struct vt_window_info_t *info, *tmp;

  wl_list_for_each_safe(info, tmp, &list->handles, list_link) {
    _info_unbind(info->res);
  }

  wl_list_remove(&list->link);
  free(list);
}

static void _info_unbind(struct wl_resource *res) {
  struct vt_window_info_t *info = wl_resource_get_user_data(res);

  if (!info)
    return;

  vt_proto_vt_surface_close(info->win, res);
  wl_list_remove(&info->list_link);
  wl_list_remove(&info->window_link);
  wl_resource_set_user_data(res, NULL);
  free(info);
}

static void _info_metadata(struct vt_window_info_t  *info,
                           struct vt_xdg_toplevel_t *top) {
  vt_window_info_v1_send_metadata(info->res, top->app_id ? top->app_id : "",
                                  top->title ? top->title : "");
}

static void _info_state(struct vt_window_info_t  *info,
                        struct vt_xdg_toplevel_t *top) {
  uint32_t mode = VT_WINDOW_INFO_V1_MODE_NORMAL;

  if (top->fullscreen)
    mode = VT_WINDOW_INFO_V1_MODE_FULLSCREEN;
  else if (top->maximized)
    mode = VT_WINDOW_INFO_V1_MODE_MAXIMIZED;

  bool minimized = top->window->node->hidden;

  if (info->mode == mode && info->minimized == minimized)
    return;

  info->mode = mode;
  info->minimized = minimized;
  vt_window_info_v1_send_state(info->res, mode, minimized);
}

static void _list_add(struct vt_window_list_t  *list,
                      struct vt_xdg_toplevel_t *top) {
  struct wl_client        *client = wl_resource_get_client(list->res);
  struct vt_window_info_t *info = calloc(1, sizeof(*info));

  if (!info) {
    wl_client_post_no_memory(client);
    return;
  }

  info->res = wl_resource_create(client, &vt_window_info_v1_interface,
                                 wl_resource_get_version(list->res), 0);

  if (!info->res) {
    free(info);
    wl_client_post_no_memory(client);
    return;
  }

  info->list = list;
  info->win = top->window;
  info->mode = UINT32_MAX;
  wl_list_insert(&list->handles, &info->list_link);
  wl_list_insert(&info->win->observers, &info->window_link);
  wl_resource_set_implementation(info->res, &info_impl, info, _info_unbind);

  char identifier[33];
  vt_proto_foreign_toplevel_identifier(top, identifier);
  vt_window_list_v1_send_window(list->res, info->res, identifier);

  if (list->events & VT_WINDOW_LIST_V1_EVENT_MASK_METADATA)
    _info_metadata(info, top);

  if (list->events & VT_WINDOW_LIST_V1_EVENT_MASK_GEOMETRY) {
    info->geometry = vt_window_manager_get_geometry(top);
    const struct vt_box_t *box = &info->geometry;
    vt_window_info_v1_send_geometry(info->res, box->x, box->y, box->width,
                                    box->height);
  }

  if (list->events & VT_WINDOW_LIST_V1_EVENT_MASK_STATE)
    _info_state(info, top);

  vt_window_info_v1_send_ready(info->res);
}

static void _list_focus(struct vt_window_list_t *list) {
  if (!(list->events & VT_WINDOW_LIST_V1_EVENT_MASK_FOCUS))
    return;

  struct vt_window_t *win = list->wm->focused_window;

  if (win) {
    struct vt_window_info_t *info;

    wl_list_for_each(info, &win->observers, window_link) {
      if (info->list == list) {
        vt_window_list_v1_send_focused(list->res, info->res);
        return;
      }
    }
  }

  vt_window_list_v1_send_focused(list->res, NULL);
}

static void _list_subscribe(struct wl_client *client, struct wl_resource *res,
                            uint32_t events) {
  (void)client;
  struct vt_window_list_t *list = wl_resource_get_user_data(res);

  if (!wl_list_empty(&list->link)) {
    wl_resource_post_error(res, VT_WINDOW_LIST_V1_ERROR_ALREADY_SUBSCRIBED,
                           "window list already subscribed");
    return;
  }

  const uint32_t supported = VT_WINDOW_LIST_V1_EVENT_MASK_METADATA |
                             VT_WINDOW_LIST_V1_EVENT_MASK_GEOMETRY |
                             VT_WINDOW_LIST_V1_EVENT_MASK_STATE |
                             VT_WINDOW_LIST_V1_EVENT_MASK_FOCUS;

  if (events & ~supported) {
    wl_resource_post_error(res, VT_WINDOW_LIST_V1_ERROR_INVALID_MASK,
                           "unsupported window events");
    return;
  }

  list->events = events;
  wl_list_insert(&list->wm->window_lists, &list->link);
  struct vt_window_t *win;

  wl_list_for_each_reverse(win, &list->wm->windows, link) {
    if (!win->node || !win->node->surf || !win->node->surf->mapped)
      continue;

    struct vt_xdg_surface_t *xdg = win->node->surf->role.data;

    if (xdg && xdg->toplevel && xdg->toplevel->list_id)
      _list_add(list, xdg->toplevel);
  }

  _list_focus(list);
  vt_window_list_v1_send_done(res);
}

static void _list_bind(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id) {
  struct vt_compositor_t  *comp = data;
  struct vt_window_list_t *list = calloc(1, sizeof(*list));

  if (!list) {
    wl_client_post_no_memory(client);
    return;
  }

  list->res =
      wl_resource_create(client, &vt_window_list_v1_interface, version, id);

  if (!list->res) {
    free(list);
    wl_client_post_no_memory(client);
    return;
  }

  list->wm = &comp->wm;
  wl_list_init(&list->link);
  wl_list_init(&list->handles);
  wl_resource_set_implementation(list->res, &list_impl, list, _list_unbind);
}

bool vt_proto_vt_window_list_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &vt_window_list_v1_interface, 3, comp,
                          _list_bind) != NULL;
}

void vt_proto_vt_window_list_map(struct vt_xdg_toplevel_t *top, bool mapped) {
  if (!top || !top->window)
    return;

  if (!mapped) {
    vt_proto_vt_window_list_close(top->window);
    return;
  }

  struct vt_window_list_t *list;

  wl_list_for_each(list, &top->window->wm->window_lists, link) {
    _list_add(list, top);
  }
}

void vt_proto_vt_window_list_close(struct vt_window_t *win) {
  struct vt_window_info_t *info, *tmp;

  wl_list_for_each_safe(info, tmp, &win->observers, window_link) {
    vt_window_info_v1_send_closed(info->res);
    _info_unbind(info->res);
  }
}

void vt_proto_vt_window_list_metadata(struct vt_xdg_toplevel_t *top) {
  if (!top || !top->window)
    return;

  struct vt_window_info_t *info;

  wl_list_for_each(info, &top->window->observers, window_link) {
    if (info->list->events & VT_WINDOW_LIST_V1_EVENT_MASK_METADATA)
      _info_metadata(info, top);
  }
}

void vt_proto_vt_window_list_geometry(struct vt_window_t    *win,
                                      const struct vt_box_t *box) {
  struct vt_window_info_t *info;

  wl_list_for_each(info, &win->observers, window_link) {
    if (!(info->list->events & VT_WINDOW_LIST_V1_EVENT_MASK_GEOMETRY))
      continue;

    const struct vt_box_t *old = &info->geometry;

    if (old->x == box->x && old->y == box->y && old->width == box->width &&
        old->height == box->height)
      continue;

    info->geometry = *box;
    vt_window_info_v1_send_geometry(info->res, box->x, box->y, box->width,
                                    box->height);
  }
}

void vt_proto_vt_window_list_state(struct vt_xdg_toplevel_t *top) {
  if (!top || !top->window)
    return;

  struct vt_window_info_t *info;

  wl_list_for_each(info, &top->window->observers, window_link) {
    if (info->list->events & VT_WINDOW_LIST_V1_EVENT_MASK_STATE)
      _info_state(info, top);
  }
}

void vt_proto_vt_window_list_focus(struct vt_window_manager_t *wm) {
  struct vt_window_list_t *list;

  wl_list_for_each(list, &wm->window_lists, link) { _list_focus(list); }
}

static void _get_surfaces(struct wl_client *client, struct wl_resource *res,
                          uint32_t id) {
  (void)client;
  struct vt_window_info_t *handle = wl_resource_get_user_data(res);
  vt_proto_vt_surface_subscribe(res, id,
                                wl_resource_get_version(res) >= 3 ? 2 : 1,
                                handle ? handle->win : NULL);
}
