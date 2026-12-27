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

#include "vt_keybinds.h"
#include "core/core_types.h"
#include "input/wl_seat.h"
#include "vt-keybinds-v1-server-protocol.h"
#include "vt_shell.h"
#include <stdlib.h>

struct vt_shell_keybind_t {
  struct wl_resource *res;
  struct wl_list      link;
  xkb_keysym_t        keysym;
  uint32_t            modifiers, held_key;
};

static void _keybind_destroy(struct wl_client *client, struct wl_resource *res);
static void _keybind_unbind(struct wl_resource *res);
static void _keybind_register(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, uint32_t keysym, uint32_t modifiers);
static void _keybinds_bind(struct wl_client *client, void *data,
                           uint32_t version, uint32_t id);

static const struct vt_keybinds_v1_interface manager_impl = {
    .destroy = _keybind_destroy,
    .bind = _keybind_register,
};

static const struct vt_keybind_v1_interface binding_impl = {
    .destroy = _keybind_destroy,
};

static void _keybind_destroy(struct wl_client   *client,
                             struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _keybind_unbind(struct wl_resource *res) {
  struct vt_shell_keybind_t *binding = wl_resource_get_user_data(res);

  if (!binding)
    return;

  wl_list_remove(&binding->link);
  wl_resource_set_user_data(res, NULL);
  free(binding);
}

static void _keybind_register(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, uint32_t keysym,
                              uint32_t modifiers) {
  struct vt_compositor_t *comp = wl_resource_get_user_data(res);

  if (!vt_proto_vt_shell_owns_client(&comp->wm, client)) {
    wl_resource_post_error(res, VT_KEYBINDS_V1_ERROR_NOT_SHELL,
                           "only the active shell can register shortcuts");
    return;
  }

  const uint32_t supported = VT_INPUT_MOD_SHIFT | VT_INPUT_MOD_CTRL |
                             VT_INPUT_MOD_ALT | VT_INPUT_MOD_SUPER;

  if (keysym == XKB_KEY_NoSymbol || (modifiers & ~supported)) {
    wl_resource_post_error(res, VT_KEYBINDS_V1_ERROR_INVALID_BINDING,
                           "invalid keysym or modifiers");
    return;
  }

  keysym = xkb_keysym_to_lower(keysym);
  struct vt_shell_keybind_t *binding;

  wl_list_for_each(binding, &comp->seat->shell_keybinds, link) {
    if (binding->keysym == keysym && binding->modifiers == modifiers) {
      wl_resource_post_error(res, VT_KEYBINDS_V1_ERROR_DUPLICATE_BINDING,
                             "shortcut already registered");
      return;
    }
  }

  binding = calloc(1, sizeof(*binding));

  if (!binding) {
    wl_client_post_no_memory(client);
    return;
  }

  binding->res = wl_resource_create(client, &vt_keybind_v1_interface, 1, id);

  if (!binding->res) {
    free(binding);
    wl_client_post_no_memory(client);
    return;
  }

  binding->keysym = keysym;
  binding->modifiers = modifiers;
  wl_list_insert(&comp->seat->shell_keybinds, &binding->link);
  wl_resource_set_implementation(binding->res, &binding_impl, binding,
                                 _keybind_unbind);
}

static void _keybinds_bind(struct wl_client *client, void *data,
                           uint32_t version, uint32_t id) {
  struct wl_resource *res =
      wl_resource_create(client, &vt_keybinds_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, data, NULL);
}

bool vt_proto_vt_keybinds_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &vt_keybinds_v1_interface, 1, comp,
                          _keybinds_bind) != NULL;
}

bool vt_proto_vt_keybinds_press(struct vt_seat_t *seat, uint32_t keycode,
                                uint32_t depressed) {
  if (wl_list_empty(&seat->shell_keybinds))
    return false;

  struct vt_input_backend_t *input = seat->comp->input_backend;
  /* use the base symbol so shift and caps lock don't change the binding */
  xkb_layout_index_t layout =
      xkb_state_key_get_layout(input->kb_state, keycode);
  const xkb_keysym_t *syms;

  if (layout == XKB_LAYOUT_INVALID ||
      xkb_keymap_key_get_syms_by_level(input->keymap, keycode, layout, 0,
                                       &syms) != 1)
    return false;

  xkb_keysym_t keysym = xkb_keysym_to_lower(syms[0]);
  uint32_t     modifiers = vt_input_modifiers(&input->mods, depressed);
  struct vt_shell_keybind_t *binding;

  wl_list_for_each(binding, &seat->shell_keybinds, link) {
    if (binding->keysym != keysym || binding->modifiers != modifiers ||
        binding->held_key)
      continue;

    binding->held_key = keycode;
    vt_keybind_v1_send_pressed(binding->res);
    return true;
  }

  return false;
}

void vt_proto_vt_keybinds_release(struct vt_seat_t *seat, uint32_t keycode) {
  struct vt_shell_keybind_t *binding;

  wl_list_for_each(binding, &seat->shell_keybinds, link) {
    if (!binding->held_key || (keycode && binding->held_key != keycode))
      continue;

    binding->held_key = 0;
    vt_keybind_v1_send_released(binding->res);

    if (keycode)
      return;
  }
}

void vt_proto_vt_keybinds_clear(struct vt_seat_t *seat) {
  struct vt_shell_keybind_t *binding, *tmp;

  wl_list_for_each_safe(binding, tmp, &seat->shell_keybinds, link) {
    _keybind_unbind(binding->res);
  }
}
