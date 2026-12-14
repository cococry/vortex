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

#include "xdg_dialog.h"
#include "src/core/core_types.h"
#include "xdg-dialog-v1-server-protocol.h"
#include "xdg_shell.h"

#include <wayland-server.h>

static void _dialog_destroy(struct wl_client *client, struct wl_resource *res);

static void _dialog_unbind(struct wl_resource *res);

static void _dialog_set_modal(struct wl_client *client, struct wl_resource *res);

static void _dialog_unset_modal(struct wl_client *client, struct wl_resource *res);

static void _dialog_get(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *toplevel);

static void _dialog_bind(struct wl_client *client, void *data, uint32_t version,
                          uint32_t id);

static const struct xdg_dialog_v1_interface dialog_impl = {
    .destroy = _dialog_destroy,
    .set_modal = _dialog_set_modal,
    .unset_modal = _dialog_unset_modal,
};

static const struct xdg_wm_dialog_v1_interface manager_impl = {
    .destroy = _dialog_destroy,
    .get_xdg_dialog = _dialog_get,
};

static void _dialog_destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _dialog_unbind(struct wl_resource *res) {
  struct vt_xdg_toplevel_t *top = wl_resource_get_user_data(res);
  if (!top)
    return;

  top->dialog = NULL;
  top->modal = false;
}

static void _dialog_set_modal(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_xdg_toplevel_t *top = wl_resource_get_user_data(res);
  if (!top || top->modal)
    return;

  top->modal = true;
  vt_proto_xdg_dialog_parent_changed(top);
}

static void _dialog_unset_modal(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_xdg_toplevel_t *top = wl_resource_get_user_data(res);
  if (top)
    top->modal = false;
}

static void _dialog_get(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *toplevel) {
  struct vt_xdg_toplevel_t *top = wl_resource_get_user_data(toplevel);
  if (top && top->dialog) {
    wl_resource_post_error(res, XDG_WM_DIALOG_V1_ERROR_ALREADY_USED,
                           "the xdg_toplevel already has a dialog object");
    return;
  }

  struct wl_resource *dialog = wl_resource_create(
      client, &xdg_dialog_v1_interface, wl_resource_get_version(res), id);
  if (!dialog) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (top)
    top->dialog = dialog;

  wl_resource_set_implementation(dialog, &dialog_impl, top, _dialog_unbind);
}

static void _dialog_bind(struct wl_client *client, void *data, uint32_t version,
                          uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &xdg_wm_dialog_v1_interface, version, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_xdg_dialog_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &xdg_wm_dialog_v1_interface, 1, NULL,
                          _dialog_bind) != NULL;
}

void vt_proto_xdg_dialog_toplevel_fini(struct vt_xdg_toplevel_t *top) {
  if (!top->dialog)
    return;

  wl_resource_set_user_data(top->dialog, NULL);
  top->dialog = NULL;
  top->modal = false;
}

void vt_proto_xdg_dialog_parent_changed(struct vt_xdg_toplevel_t *top) {
  if (!top->modal || !top->window || !top->parent || !top->parent->window)
    return;

  struct vt_window_manager_t *wm = top->window->wm;
  if (wm->focused_window == top->parent->window)
    vt_window_manager_focus_window(wm, wm->focused_window);
}
