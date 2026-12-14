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

#include "xdg_decoration.h"
#include "src/core/content_update.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "xdg_shell.h"

#include <wayland-server.h>

static void _decoration_destroy(struct wl_client *client,
                                struct wl_resource *res);

static void _decoration_unbind(struct wl_resource *res);

static void _decoration_request_mode(struct vt_xdg_toplevel_t *top,
                                     uint32_t mode);

static void _decoration_set_mode(struct wl_client *client,
                                 struct wl_resource *res, uint32_t mode);

static void _decoration_unset_mode(struct wl_client *client,
                                   struct wl_resource *res);

static bool _decoration_has_buffer(struct vt_surface_t *surf);

static void _decoration_get(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *toplevel);

static void _decoration_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id);

static const struct zxdg_toplevel_decoration_v1_interface decoration_impl = {
    .destroy = _decoration_destroy,
    .set_mode = _decoration_set_mode,
    .unset_mode = _decoration_unset_mode,
};

static const struct zxdg_decoration_manager_v1_interface decoration_manager_impl = {
    .destroy = _decoration_destroy,
    .get_toplevel_decoration = _decoration_get,
};

static void _decoration_destroy(struct wl_client *client,
                                struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _decoration_unbind(struct wl_resource *res) {
  struct vt_xdg_toplevel_t *top = wl_resource_get_user_data(res);
  if (!top)
    return;

  top->decoration.res = NULL;
}

static void _decoration_request_mode(struct vt_xdg_toplevel_t *top,
                                     uint32_t mode) {
  if (!top || top->decoration.preference == mode)
    return;

  top->decoration.preference = mode;
  top->decoration.configure_pending = true;
  vt_proto_xdg_toplevel_configure(top);
}

static void _decoration_set_mode(struct wl_client *client,
                                 struct wl_resource *res, uint32_t mode) {
  (void)client;
  if (mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE &&
      mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE) {
    wl_resource_post_error(res, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE,
                           "invalid decoration mode %u", mode);
    return;
  }

  _decoration_request_mode(wl_resource_get_user_data(res), mode);
}

static void _decoration_unset_mode(struct wl_client *client,
                                   struct wl_resource *res) {
  (void)client;
  _decoration_request_mode(wl_resource_get_user_data(res), 0);
}

static bool _decoration_has_buffer(struct vt_surface_t *surf) {
  if (surf->pending.buf || vt_surface_get_buffer(surf))
    return true;

  struct vt_content_update_t *cu;
  wl_list_for_each(cu, &surf->content_updates, queue_link) {
    if (cu->state.buf || cu->buffer_use)
      return true;
  }

  return false;
}

static void _decoration_get(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *toplevel) {
  struct vt_xdg_toplevel_t *top = wl_resource_get_user_data(toplevel);
  if (!top || !top->xdg_surf || !top->xdg_surf->surf) {
    wl_resource_post_error(res, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED,
                           "decoration requires a live xdg_toplevel");
    return;
  }

  if (top->decoration.res) {
    wl_resource_post_error(res,
                           ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                           "xdg_toplevel already has a decoration object");
    return;
  }

  int version = wl_resource_get_version(res);
  if (version == 1 && _decoration_has_buffer(top->xdg_surf->surf)) {
    wl_resource_post_error(res,
                           ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER,
                           "xdg_toplevel already has a buffer");
    return;
  }

  struct wl_resource *decoration = wl_resource_create(
      client, &zxdg_toplevel_decoration_v1_interface, version, id);
  if (!decoration) {
    wl_client_post_no_memory(client);
    return;
  }

  top->decoration.res = decoration;
  top->decoration.preference = 0;
  top->decoration.configure_pending = true;
  top->decoration.configured = false;
  wl_resource_set_implementation(decoration, &decoration_impl, top,
                                 _decoration_unbind);

  vt_proto_xdg_toplevel_configure(top);
}

static void _decoration_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zxdg_decoration_manager_v1_interface, version, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &decoration_manager_impl, NULL, NULL);
}

bool vt_proto_xdg_decoration_init(struct vt_compositor_t *comp) {
  int version = zxdg_decoration_manager_v1_interface.version;
  return wl_global_create(comp->wl.dsp, &zxdg_decoration_manager_v1_interface,
                          version, NULL, _decoration_bind) != NULL;
}

bool vt_proto_xdg_decoration_validate_attach(struct vt_surface_t *surf) {
  if (!vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL))
    return true;

  struct vt_xdg_surface_t *xdg = surf->role.data;
  struct vt_xdg_toplevel_t *top = xdg ? xdg->toplevel : NULL;
  if (!top || !top->decoration.res || top->decoration.configured ||
      wl_resource_get_version(top->decoration.res) >= 2)
    return true;

  wl_resource_post_error(top->decoration.res,
                         ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER,
                         "buffer attached before decoration configure");
  return false;
}

bool vt_proto_xdg_decoration_validate_toplevel_destroy(
    struct vt_xdg_toplevel_t *top) {
  if (!top || !top->decoration.res)
    return true;

  wl_resource_post_error(top->decoration.res,
                         ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED,
                         "xdg_toplevel destroyed before its decoration");
  return false;
}

void vt_proto_xdg_decoration_send_configure(struct vt_xdg_toplevel_t *top) {
  if (!top->decoration.res || !top->decoration.configure_pending)
    return;

  /* we leave window decorations to the client */
  zxdg_toplevel_decoration_v1_send_configure(
      top->decoration.res, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
  top->decoration.configure_pending = false;
  top->decoration.configured = true;
}

void vt_proto_xdg_decoration_toplevel_fini(struct vt_xdg_toplevel_t *top) {
  if (!top->decoration.res)
    return;

  wl_resource_set_user_data(top->decoration.res, NULL);
  top->decoration.res = NULL;
}
