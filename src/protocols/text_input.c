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

#define _POSIX_C_SOURCE 200809L
#include "text_input.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"
#include "text-input-unstable-v3-server-protocol.h"

#include <stdlib.h>
#include <string.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon-compose.h>

enum vt_text_input_change_t {
  VT_TEXT_INPUT_UNCHANGED,
  VT_TEXT_INPUT_ENABLE,
  VT_TEXT_INPUT_DISABLE,
};

struct vt_text_input_state_t {
  char           *surrounding;
  uint32_t        cursor, anchor;
  uint32_t        hint, purpose, cause, actions;
  struct vt_box_t rect;
};

struct vt_text_input_t {
  struct wl_resource          *res;
  struct vt_seat_t            *seat;
  struct wl_list               link;
  struct vt_surface_t         *focus;
  struct vt_text_input_state_t state, pending;
  struct vt_box_t              committed_rect;
  uint32_t                     serial;
  enum vt_text_input_change_t  change;
  bool                         surrounding_changed;
};

static void _text_destroy(struct wl_client *client, struct wl_resource *res);

static void _text_reset(struct vt_text_input_t *text);

static void _text_unbind(struct wl_resource *res);

static void _text_enable(struct wl_client *client, struct wl_resource *res);

static void _text_disable(struct wl_client *client, struct wl_resource *res);

static bool _text_valid_index(const char *text, size_t length, int32_t at);

static void _text_surrounding(struct wl_client *client, struct wl_resource *res,
                              const char *content, int32_t cursor,
                              int32_t anchor);

static void _text_change_cause(struct wl_client   *client,
                               struct wl_resource *res, uint32_t cause);

static void _text_content_type(struct wl_client   *client,
                               struct wl_resource *res, uint32_t hint,
                               uint32_t purpose);

static void _text_cursor_rect(struct wl_client *client, struct wl_resource *res,
                              int32_t x, int32_t y, int32_t width,
                              int32_t height);

#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
static void _text_actions(struct wl_client *client, struct wl_resource *res,
                          struct wl_array *actions);

static void _text_panel(struct wl_client *client, struct wl_resource *res);
#endif

static void _text_commit(struct wl_client *client, struct wl_resource *res);

static void _text_get(struct wl_client *client, struct wl_resource *res,
                      uint32_t id, struct wl_resource *seat_resource);

static void _text_bind(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id);

static void _text_prepare_compose(struct vt_seat_t *seat);

static const struct zwp_text_input_manager_v3_interface manager_impl = {
    .destroy = _text_destroy,
    .get_text_input = _text_get,
};

static const struct zwp_text_input_v3_interface text_impl = {
    .destroy = _text_destroy,
    .enable = _text_enable,
    .disable = _text_disable,
    .set_surrounding_text = _text_surrounding,
    .set_text_change_cause = _text_change_cause,
    .set_content_type = _text_content_type,
    .set_cursor_rectangle = _text_cursor_rect,
    .commit = _text_commit,
#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
    .set_available_actions = _text_actions,
    .show_input_panel = _text_panel,
    .hide_input_panel = _text_panel,
#endif
};

static void _text_destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _text_reset(struct vt_text_input_t *text) {
  free(text->state.surrounding);
  free(text->pending.surrounding);
  text->state = (struct vt_text_input_state_t){0};
  text->pending = (struct vt_text_input_state_t){0};
  text->committed_rect = (struct vt_box_t){0};
  text->change = VT_TEXT_INPUT_UNCHANGED;
  text->surrounding_changed = false;

  if (text->seat->text_input.active == text) {
    text->seat->text_input.active = NULL;

    if (text->seat->text_input.compose)
      xkb_compose_state_reset(text->seat->text_input.compose);
  }
}

static void _text_unbind(struct wl_resource *res) {
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (!text)
    return;

  _text_reset(text);
  wl_list_remove(&text->link);
  free(text);
}

static void _text_enable(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (!text || !text->focus)
    return;

  free(text->pending.surrounding);
  text->pending = (struct vt_text_input_state_t){0};
  text->change = VT_TEXT_INPUT_ENABLE;
  text->surrounding_changed = true;
}

static void _text_disable(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (text && text->focus)
    text->change = VT_TEXT_INPUT_DISABLE;
}

static bool _text_valid_index(const char *text, size_t length, int32_t at) {
  return at >= 0 && (size_t)at <= length &&
         ((size_t)at == length || ((unsigned char)text[at] & 0xc0) != 0x80);
}

static void _text_surrounding(struct wl_client *client, struct wl_resource *res,
                              const char *content, int32_t cursor,
                              int32_t anchor) {
  (void)client;
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (!text || !text->focus)
    return;

  size_t length = strlen(content);

  if (length > 4000 || !_text_valid_index(content, length, cursor) ||
      !_text_valid_index(content, length, anchor))
    return;

  char *copy = strdup(content);

  if (!copy) {
    wl_resource_post_no_memory(res);
    return;
  }

  free(text->pending.surrounding);
  text->pending.surrounding = copy;
  text->surrounding_changed = true;
  text->pending.cursor = cursor;
  text->pending.anchor = anchor;
}

static void _text_change_cause(struct wl_client   *client,
                               struct wl_resource *res, uint32_t cause) {
  (void)client;
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (text && text->focus && cause <= ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER)
    text->pending.cause = cause;
}

static void _text_content_type(struct wl_client   *client,
                               struct wl_resource *res, uint32_t hint,
                               uint32_t purpose) {
  (void)client;
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (!text || !text->focus)
    return;

  text->pending.hint = hint;
  text->pending.purpose = purpose;
}

static void _text_cursor_rect(struct wl_client *client, struct wl_resource *res,
                              int32_t x, int32_t y, int32_t width,
                              int32_t height) {
  (void)client;
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (!text || !text->focus || width < 0 || height < 0)
    return;

  text->pending.rect = (struct vt_box_t){x, y, width, height};
}

#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
static void _text_actions(struct wl_client *client, struct wl_resource *res,
                          struct wl_array *actions) {
  (void)client;
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (!text || !text->focus)
    return;

  if (actions->size % sizeof(uint32_t)) {
    wl_resource_post_error(res, ZWP_TEXT_INPUT_V3_ERROR_INVALID_ACTION,
                           "malformed text input actions");
    return;
  }

  uint32_t *action, available = 0;

  wl_array_for_each(action, actions) {
    if (*action != ZWP_TEXT_INPUT_V3_ACTION_SUBMIT ||
        (available & (1u << *action))) {
      wl_resource_post_error(res, ZWP_TEXT_INPUT_V3_ERROR_INVALID_ACTION,
                             "invalid or repeated text input action %u",
                             *action);
      return;
    }

    available |= 1u << *action;
  }

  text->pending.actions = available;
}

static void _text_panel(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  (void)res;
}
#endif

static void _text_commit(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_text_input_t *text = wl_resource_get_user_data(res);

  if (!text)
    return;

  text->serial++;

  if (!text->focus)
    return;

  struct vt_seat_t *seat = text->seat;

  if (text->change == VT_TEXT_INPUT_DISABLE) {
    _text_reset(text);
    return;
  }

  if (seat->text_input.active && seat->text_input.active != text) {
    _text_reset(text);
    return;
  }

  if (text->change == VT_TEXT_INPUT_ENABLE) {
    text->committed_rect = (struct vt_box_t){0};
    text->state.rect = (struct vt_box_t){0};
    seat->text_input.active = text;

    if (seat->text_input.compose)
      xkb_compose_state_reset(seat->text_input.compose);
  }

  if (seat->text_input.active != text)
    return;

  text->change = VT_TEXT_INPUT_UNCHANGED;
  char *surrounding = text->state.surrounding;

  if (text->surrounding_changed) {
    free(surrounding);
    surrounding = text->pending.surrounding;
    text->pending.surrounding = NULL;
    text->surrounding_changed = false;
  }
  struct vt_box_t previous = text->state.rect;
  text->state = text->pending;
  text->state.surrounding = surrounding;

#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
  if (wl_resource_get_version(res) >= 2) {
    text->committed_rect = text->pending.rect;
    text->state.rect = previous;
  }
#else
  (void)previous;
#endif
  text->pending.cause = ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD;
}

static void _text_get(struct wl_client *client, struct wl_resource *res,
                      uint32_t id, struct wl_resource *seat_resource) {
  struct wl_resource *text_res = wl_resource_create(
      client, &zwp_text_input_v3_interface, wl_resource_get_version(res), id);

  if (!text_res) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct vt_seat_t *seat = wl_resource_get_user_data(seat_resource);

  if (!seat) {
    wl_resource_set_implementation(text_res, &text_impl, NULL, NULL);
    return;
  }

  struct vt_text_input_t *text = calloc(1, sizeof(*text));

  if (!text) {
    wl_resource_post_no_memory(res);
    return;
  }

  text->res = text_res;
  text->seat = seat;
  wl_list_insert(&seat->text_input.objects, &text->link);
  wl_resource_set_implementation(text_res, &text_impl, text, _text_unbind);

  if (seat->kb_focus.client == client && seat->kb_focus.surf &&
      seat->kb_focus.surf->res) {
    text->focus = seat->kb_focus.surf;
    zwp_text_input_v3_send_enter(text_res, text->focus->res);
  }
}

static void _text_bind(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zwp_text_input_manager_v3_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

static void _text_prepare_compose(struct vt_seat_t *seat) {
  if (seat->text_input.compose_attempted)
    return;

  seat->text_input.compose_attempted = true;
  const char *locale = getenv("LC_ALL");

  if (!locale || !*locale)
    locale = getenv("LC_CTYPE");

  if (!locale || !*locale)
    locale = getenv("LANG");

  if (!locale || !*locale)
    locale = "C.UTF-8";

  struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

  if (!context)
    return;

  struct xkb_compose_table *table = xkb_compose_table_new_from_locale(
      context, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);

  if (table) {
    seat->text_input.compose =
        xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
    xkb_compose_table_unref(table);
  }

  xkb_context_unref(context);
}

bool vt_proto_text_input_init(struct vt_compositor_t *comp) {
#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
  const int version = 2;
#else
  const int version = 1;
#endif
  return wl_global_create(comp->wl.dsp, &zwp_text_input_manager_v3_interface,
                          version, NULL, _text_bind) != NULL;
}

void vt_proto_text_input_focus(struct vt_seat_t    *seat,
                               struct vt_surface_t *surf) {
  struct wl_client *client =
      surf && surf->res ? wl_resource_get_client(surf->res) : NULL;
  struct vt_text_input_t *text;

  wl_list_for_each(text, &seat->text_input.objects, link) {
    struct vt_surface_t *next =
        client == wl_resource_get_client(text->res) ? surf : NULL;

    if (text->focus == next)
      continue;

    if (text->focus && text->focus->res)
      zwp_text_input_v3_send_leave(text->res, text->focus->res);

    _text_reset(text);
    text->focus = next;

    if (next)
      zwp_text_input_v3_send_enter(text->res, next->res);
  }
}

void vt_proto_text_input_surface_commit(struct vt_surface_t *surf) {
#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
  struct vt_seat_t       *seat = surf->comp->seat;
  struct vt_text_input_t *text = seat ? seat->text_input.active : NULL;

  if (text && text->focus == surf && wl_resource_get_version(text->res) >= 2)
    text->state.rect = text->committed_rect;
#else
  (void)surf;
#endif
}

void vt_proto_text_input_finish(struct vt_seat_t *seat) {
  if (seat->text_input.compose) {
    xkb_compose_state_unref(seat->text_input.compose);
    seat->text_input.compose = NULL;
  }
}

bool vt_proto_text_input_key(struct vt_seat_t *seat, uint32_t keycode,
                             uint32_t state) {
  if (keycode < 8 || keycode - 8 >= KEY_CNT)
    return false;

  uint32_t  key = keycode - 8;
  uint32_t *pressed = &seat->text_input.consumed[key / 32];
  uint32_t  mask = UINT32_C(1) << (key % 32);

  if (*pressed & mask) {
    if (state != VT_KEY_STATE_PRESSED)
      *pressed &= ~mask;

    return true;
  }

  struct vt_text_input_t *text = seat->text_input.active;

  if (!text || state != VT_KEY_STATE_PRESSED)
    return false;

  _text_prepare_compose(seat);
  struct xkb_compose_state *compose = seat->text_input.compose;

  if (!compose)
    return false;

  xkb_keysym_t sym =
      xkb_state_key_get_one_sym(seat->comp->input_backend->kb_state, keycode);

  if (xkb_compose_state_feed(compose, sym) != XKB_COMPOSE_FEED_ACCEPTED)
    return false;

  switch (xkb_compose_state_get_status(compose)) {
  case XKB_COMPOSE_COMPOSING:
    *pressed |= mask;
    return true;
  case XKB_COMPOSE_COMPOSED: {
    char result[4001];
    int  length = xkb_compose_state_get_utf8(compose, result, sizeof(result));
    xkb_compose_state_reset(compose);

    if (length <= 0 || (size_t)length >= sizeof(result))
      return false;

    zwp_text_input_v3_send_commit_string(text->res, result);
    zwp_text_input_v3_send_done(text->res, text->serial);
    *pressed |= mask;
    return true;
  }
  case XKB_COMPOSE_CANCELLED:
    xkb_compose_state_reset(compose);
    return false;
  default:
    return false;
  }
}
