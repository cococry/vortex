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

#include "foreign_toplevel_list.h"
#include "ext-foreign-toplevel-list-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"
#include "src/protocols/xdg_shell.h"

#include <inttypes.h>
#include <stdlib.h>
#include <unistd.h>
#include <wayland-server.h>

struct vt_foreign_toplevel_list_t {
  struct wl_resource *res;
  struct wl_list      link;
};

struct vt_foreign_toplevel_handle_t {
  struct wl_resource *res;
  struct wl_list      link;
};

static void _foreign_toplevel_destroy(struct wl_client   *client,
                                      struct wl_resource *res);

static void _foreign_toplevel_list_unbind(struct wl_resource *res);

static void _foreign_toplevel_handle_unbind(struct wl_resource *res);

static void _foreign_toplevel_stop(struct wl_client   *client,
                                   struct wl_resource *res);

static void _foreign_toplevel_send(struct vt_foreign_toplevel_list_t *list,
                                   struct vt_xdg_toplevel_t          *top);

static void _foreign_toplevel_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id);

static const struct ext_foreign_toplevel_list_v1_interface list_impl = {
    .stop = _foreign_toplevel_stop,
    .destroy = _foreign_toplevel_destroy,
};

static const struct ext_foreign_toplevel_handle_v1_interface handle_impl = {
    .destroy = _foreign_toplevel_destroy,
};

static void _foreign_toplevel_destroy(struct wl_client   *client,
                                      struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _foreign_toplevel_list_unbind(struct wl_resource *res) {
  struct vt_foreign_toplevel_list_t *list = wl_resource_get_user_data(res);
  wl_list_remove(&list->link);
  free(list);
}

static void _foreign_toplevel_handle_unbind(struct wl_resource *res) {
  struct vt_foreign_toplevel_handle_t *handle = wl_resource_get_user_data(res);
  wl_list_remove(&handle->link);
  free(handle);
}

static void _foreign_toplevel_stop(struct wl_client   *client,
                                   struct wl_resource *res) {
  (void)client;
  struct vt_foreign_toplevel_list_t *list = wl_resource_get_user_data(res);

  if (wl_list_empty(&list->link))
    return;

  wl_list_remove(&list->link);
  wl_list_init(&list->link);
  ext_foreign_toplevel_list_v1_send_finished(res);
}

static void _foreign_toplevel_send(struct vt_foreign_toplevel_list_t *list,
                                   struct vt_xdg_toplevel_t          *top) {
  struct vt_foreign_toplevel_handle_t *handle = malloc(sizeof(*handle));

  if (!handle) {
    wl_resource_post_no_memory(list->res);
    return;
  }

  handle->res = wl_resource_create(wl_resource_get_client(list->res),
                                   &ext_foreign_toplevel_handle_v1_interface,
                                   wl_resource_get_version(list->res), 0);

  if (!handle->res) {
    free(handle);
    wl_resource_post_no_memory(list->res);
    return;
  }

  wl_list_insert(&top->list_handles, &handle->link);
  wl_resource_set_implementation(handle->res, &handle_impl, handle,
                                 _foreign_toplevel_handle_unbind);

  char identifier[33];
  vt_proto_foreign_toplevel_identifier(top, identifier);

  ext_foreign_toplevel_list_v1_send_toplevel(list->res, handle->res);
  ext_foreign_toplevel_handle_v1_send_identifier(handle->res, identifier);
  ext_foreign_toplevel_handle_v1_send_title(handle->res,
                                            top->title ? top->title : "");
  ext_foreign_toplevel_handle_v1_send_app_id(handle->res,
                                             top->app_id ? top->app_id : "");
  ext_foreign_toplevel_handle_v1_send_done(handle->res);
}

static void _foreign_toplevel_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id) {
  struct vt_compositor_t            *comp = data;
  struct vt_foreign_toplevel_list_t *list = malloc(sizeof(*list));

  if (!list) {
    wl_client_post_no_memory(client);
    return;
  }

  list->res = wl_resource_create(
      client, &ext_foreign_toplevel_list_v1_interface, version, id);

  if (!list->res) {
    free(list);
    wl_client_post_no_memory(client);
    return;
  }

  wl_list_init(&list->link);
  wl_resource_set_implementation(list->res, &list_impl, list,
                                 _foreign_toplevel_list_unbind);

  uid_t uid;
  wl_client_get_credentials(client, NULL, &uid, NULL);

  if (uid != geteuid()) {
    ext_foreign_toplevel_list_v1_send_finished(list->res);
    return;
  }

  wl_list_insert(&comp->foreign_toplevel_list.resources, &list->link);
  struct vt_surface_t *surf;

  wl_list_for_each(surf, &comp->surfaces, link) {
    if (!surf->mapped ||
        !vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL))
      continue;

    struct vt_xdg_surface_t *xdg = surf->role.data;

    if (xdg && xdg->toplevel && xdg->toplevel->list_id)
      _foreign_toplevel_send(list, xdg->toplevel);
  }
}

void vt_proto_foreign_toplevel_identifier(struct vt_xdg_toplevel_t *top,
                                          char identifier[33]) {
  struct vt_compositor_t *comp = top->xdg_surf->surf->comp;
  snprintf(identifier, 33, "%.16s%016" PRIx64,
           comp->foreign_toplevel_list.generation, top->list_id);
}

bool vt_proto_foreign_toplevel_list_init(struct vt_compositor_t *comp) {
  wl_list_init(&comp->foreign_toplevel_list.resources);

  if (!vt_util_random_token(comp->foreign_toplevel_list.generation))
    return false;

  return wl_global_create(comp->wl.dsp, &ext_foreign_toplevel_list_v1_interface,
                          1, comp, _foreign_toplevel_bind) != NULL;
}

void vt_proto_foreign_toplevel_list_map(struct vt_xdg_toplevel_t *top,
                                        bool                      mapped) {
  if (mapped) {
    struct vt_compositor_t *comp = top->xdg_surf->surf->comp;
    top->list_id = ++comp->foreign_toplevel_list.next_id;
    struct vt_foreign_toplevel_list_t *list;

    wl_list_for_each(list, &comp->foreign_toplevel_list.resources, link) {
      _foreign_toplevel_send(list, top);
    }

    return;
  }

  struct vt_foreign_toplevel_handle_t *handle, *tmp;

  wl_list_for_each_safe(handle, tmp, &top->list_handles, link) {
    ext_foreign_toplevel_handle_v1_send_closed(handle->res);
    wl_list_remove(&handle->link);
    wl_list_init(&handle->link);
  }

  top->list_id = 0;
}

void vt_proto_foreign_toplevel_list_update(struct vt_xdg_toplevel_t *top,
                                           bool title_changed) {
  struct vt_foreign_toplevel_handle_t *handle;

  wl_list_for_each(handle, &top->list_handles, link) {
    if (title_changed)
      ext_foreign_toplevel_handle_v1_send_title(handle->res, top->title);
    else
      ext_foreign_toplevel_handle_v1_send_app_id(handle->res, top->app_id);

    ext_foreign_toplevel_handle_v1_send_done(handle->res);
  }
}
