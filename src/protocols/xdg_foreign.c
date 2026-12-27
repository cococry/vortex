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

#include "xdg_foreign.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"
#include "xdg-foreign-unstable-v2-server-protocol.h"
#include "xdg-shell-protocol.h"
#include "xdg_shell.h"

#include <stdlib.h>
#include <string.h>
#include <wayland-server.h>

struct vt_xdg_foreign_export_t {
  struct vt_xdg_toplevel_t *top;
  struct wl_resource       *res;
  char                      handle[VT_RANDOM_TOKEN_SIZE];
  struct wl_list            link, toplevel_link, imports;
};

struct vt_xdg_foreign_import_t {
  struct vt_xdg_foreign_export_t *exported;
  struct wl_resource             *res;
  struct wl_list                  link, children;
};

static void _foreign_destroy(struct wl_client *client, struct wl_resource *res);

static struct vt_xdg_toplevel_t *_foreign_get_toplevel(struct wl_resource *res);

static void _foreign_revoke_import(struct vt_xdg_foreign_import_t *imported);

static void _foreign_import_unbind(struct wl_resource *res);

static void _foreign_revoke_export(struct vt_xdg_foreign_export_t *exported);

static void _foreign_export_unbind(struct wl_resource *res);

static void _foreign_set_parent_of(struct wl_client   *client,
                                   struct wl_resource *res,
                                   struct wl_resource *surface);

static void _foreign_export(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *surface);

static void _foreign_import(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, const char *handle);

static void _foreign_exporter_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id);

static void _foreign_importer_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id);

static struct wl_list _foreign_exports;

static const struct zxdg_exporter_v2_interface exporter_impl = {
    .destroy = _foreign_destroy,
    .export_toplevel = _foreign_export,
};

static const struct zxdg_importer_v2_interface importer_impl = {
    .destroy = _foreign_destroy,
    .import_toplevel = _foreign_import,
};

static const struct zxdg_exported_v2_interface exported_impl = {
    .destroy = _foreign_destroy,
};

static const struct zxdg_imported_v2_interface imported_impl = {
    .destroy = _foreign_destroy,
    .set_parent_of = _foreign_set_parent_of,
};

static void _foreign_destroy(struct wl_client   *client,
                             struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static struct vt_xdg_toplevel_t *
_foreign_get_toplevel(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (!surf || !vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL))
    return NULL;

  struct vt_xdg_surface_t *xdg = surf->role.data;
  return xdg ? xdg->toplevel : NULL;
}

static void _foreign_revoke_import(struct vt_xdg_foreign_import_t *imported) {
  struct vt_xdg_toplevel_t *child, *tmp;

  wl_list_for_each_safe(child, tmp, &imported->children, foreign_parent_link) {
    vt_proto_xdg_toplevel_set_parent(child, NULL);
  }

  wl_list_remove(&imported->link);
  free(imported);
}

static void _foreign_import_unbind(struct wl_resource *res) {
  struct vt_xdg_foreign_import_t *imported = wl_resource_get_user_data(res);

  if (imported)
    _foreign_revoke_import(imported);
}

static void _foreign_revoke_export(struct vt_xdg_foreign_export_t *exported) {
  struct vt_xdg_foreign_import_t *imported, *tmp;

  wl_list_for_each_safe(imported, tmp, &exported->imports, link) {
    zxdg_imported_v2_send_destroyed(imported->res);
    wl_resource_set_user_data(imported->res, NULL);
    _foreign_revoke_import(imported);
  }

  wl_list_remove(&exported->link);
  wl_list_remove(&exported->toplevel_link);
  free(exported);
}

static void _foreign_export_unbind(struct wl_resource *res) {
  struct vt_xdg_foreign_export_t *exported = wl_resource_get_user_data(res);

  if (exported)
    _foreign_revoke_export(exported);
}

static void _foreign_set_parent_of(struct wl_client   *client,
                                   struct wl_resource *res,
                                   struct wl_resource *surface) {
  (void)client;
  struct vt_xdg_foreign_import_t *imported = wl_resource_get_user_data(res);

  if (!imported)
    return;

  struct vt_xdg_toplevel_t *child = _foreign_get_toplevel(surface);

  if (!child) {
    wl_resource_post_error(res, ZXDG_IMPORTED_V2_ERROR_INVALID_SURFACE,
                           "only xdg_toplevel surfaces can be parented");
    return;
  }

  struct vt_xdg_toplevel_t *parent = imported->exported->top;

  if (!vt_proto_xdg_toplevel_set_parent(child, parent)) {
    wl_resource_post_error(child->xdg_toplevel_res,
                           XDG_TOPLEVEL_ERROR_INVALID_PARENT,
                           "foreign parent creates a cycle");
    return;
  }

  if (child->parent == parent)
    wl_list_insert(&imported->children, &child->foreign_parent_link);
}

static void _foreign_export(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *surface) {
  struct vt_xdg_toplevel_t *top = _foreign_get_toplevel(surface);

  if (!top) {
    wl_resource_post_error(res, ZXDG_EXPORTER_V2_ERROR_INVALID_SURFACE,
                           "only xdg_toplevel surfaces can be exported");
    return;
  }

  struct vt_xdg_foreign_export_t *exported = calloc(1, sizeof(*exported));

  if (!exported) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (!vt_util_random_token(exported->handle)) {
    free(exported);
    wl_client_post_implementation_error(client,
                                        "failed to generate export handle");
    return;
  }

  exported->res = wl_resource_create(client, &zxdg_exported_v2_interface,
                                     wl_resource_get_version(res), id);

  if (!exported->res) {
    free(exported);
    wl_resource_post_no_memory(res);
    return;
  }

  exported->top = top;
  wl_list_init(&exported->imports);
  wl_list_insert(&_foreign_exports, &exported->link);
  wl_list_insert(&top->foreign_exports, &exported->toplevel_link);

  wl_resource_set_implementation(exported->res, &exported_impl, exported,
                                 _foreign_export_unbind);
  zxdg_exported_v2_send_handle(exported->res, exported->handle);
}

static void _foreign_import(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, const char *handle) {
  struct wl_resource *import_res = wl_resource_create(
      client, &zxdg_imported_v2_interface, wl_resource_get_version(res), id);

  if (!import_res) {
    wl_resource_post_no_memory(res);
    return;
  }

  wl_resource_set_implementation(import_res, &imported_impl, NULL, NULL);
  struct vt_xdg_foreign_export_t *exported;

  wl_list_for_each(exported, &_foreign_exports, link) {
    if (strcmp(handle, exported->handle))
      continue;

    struct vt_xdg_foreign_import_t *imported = calloc(1, sizeof(*imported));

    if (!imported) {
      wl_resource_post_no_memory(import_res);
      return;
    }

    imported->exported = exported;
    imported->res = import_res;
    wl_list_init(&imported->children);
    wl_list_insert(&exported->imports, &imported->link);
    wl_resource_set_implementation(import_res, &imported_impl, imported,
                                   _foreign_import_unbind);
    return;
  }

  zxdg_imported_v2_send_destroyed(import_res);
}

static void _foreign_exporter_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &zxdg_exporter_v2_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &exporter_impl, NULL, NULL);
}

static void _foreign_importer_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &zxdg_importer_v2_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &importer_impl, NULL, NULL);
}

bool vt_proto_xdg_foreign_init(struct vt_compositor_t *comp) {
  wl_list_init(&_foreign_exports);

  struct wl_global *exporter =
      wl_global_create(comp->wl.dsp, &zxdg_exporter_v2_interface, 1, NULL,
                       _foreign_exporter_bind);

  if (!exporter)
    return false;

  if (!wl_global_create(comp->wl.dsp, &zxdg_importer_v2_interface, 1, NULL,
                        _foreign_importer_bind)) {
    wl_global_destroy(exporter);
    return false;
  }

  return true;
}

void vt_proto_xdg_foreign_forget_parent(struct vt_xdg_toplevel_t *top) {
  wl_list_remove(&top->foreign_parent_link);
  wl_list_init(&top->foreign_parent_link);
}

void vt_proto_xdg_foreign_toplevel_fini(struct vt_xdg_toplevel_t *top) {
  vt_proto_xdg_foreign_forget_parent(top);

  struct vt_xdg_foreign_export_t *exported, *tmp;

  wl_list_for_each_safe(exported, tmp, &top->foreign_exports, toplevel_link) {
    wl_resource_set_user_data(exported->res, NULL);
    _foreign_revoke_export(exported);
  }
}
