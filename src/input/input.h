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

#pragma once

#include "src/core/profiling.h"
#include <stdbool.h>
#include <xkbcommon/xkbcommon.h>

#include "../core/core_types.h"

static inline uint32_t vt_input_xkb_mod_mask(struct xkb_keymap *keymap,
                                             const char        *name) {
  VT_PROFILE_SCOPE();
  xkb_mod_index_t idx = xkb_keymap_mod_get_index(keymap, name);
  return idx == XKB_MOD_INVALID ? 0 : (1u << idx);
}

enum vt_input_backend_platform_t {
  VT_INPUT_LIBINPUT = 0,
  VT_INPUT_WAYLAND,
  VT_INPUT_X11,
  VT_INPUT_UNKNOWN
};

enum vt_input_key_state_t {
  VT_KEY_STATE_RELEASED = 0,
  VT_KEY_STATE_PRESSED = 1,
  VT_KEY_STATE_INVALID = 2
};

enum vt_input_pointer_state_t {
  VT_POINTER_STATE_RELEASED = 0,
  VT_POINTER_STATE_PRESSED = 1,
  VT_POINTER_STATE_INVALID = 2
};

enum vt_input_modifier_t {
  VT_INPUT_MOD_SHIFT = 1 << 0,
  VT_INPUT_MOD_CTRL = 1 << 1,
  VT_INPUT_MOD_ALT = 1 << 2,
  VT_INPUT_MOD_SUPER = 1 << 3,
};

struct vt_kb_modifiers_t {
  uint32_t shift;
  uint32_t ctrl;
  uint32_t alt;
  uint32_t super;
  uint32_t caps;
};

static inline uint32_t vt_input_modifiers(const struct vt_kb_modifiers_t *mods,
                                          uint32_t mask) {
  uint32_t result = 0;

  if (mask & mods->shift)
    result |= VT_INPUT_MOD_SHIFT;

  if (mask & mods->ctrl)
    result |= VT_INPUT_MOD_CTRL;

  if (mask & mods->alt)
    result |= VT_INPUT_MOD_ALT;

  if (mask & mods->super)
    result |= VT_INPUT_MOD_SUPER;

  return result;
}

struct vt_input_backend_t;

struct vt_input_backend_interface_t {
  bool (*init)(struct vt_input_backend_t *backend, void *native_handle);
  bool (*terminate)(struct vt_input_backend_t *backend);
  bool (*suspend)(struct vt_input_backend_t *backend);
  bool (*resume)(struct vt_input_backend_t *backend);
};

struct vt_input_backend_t {
  enum vt_input_backend_platform_t    platform;
  struct vt_input_backend_interface_t impl;

  struct vt_compositor_t *comp;
  void                   *user_data;

  struct vt_kb_modifiers_t mods;
  struct xkb_context      *kb_context;
  struct xkb_keymap       *keymap;
  struct xkb_state        *kb_state;
};

void vt_input_implement(struct vt_input_backend_t       *backend,
                        enum vt_input_backend_platform_t platform);
