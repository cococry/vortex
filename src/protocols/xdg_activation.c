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

#include "xdg_activation.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"
#include "vt_shell.h"
#include "xdg-activation-v1-server-protocol.h"
#include "xdg_shell.h"

#include <stdlib.h>
#include <string.h>
#include <wayland-server.h>

#define ACTIVATION_INPUT_MAX_AGE_MS 5000
#define ACTIVATION_TOKEN_MAX_AGE_MS 10000
#define ACTIVATION_MAX_TOKENS       64

struct vt_xdg_activation_t {
  struct wl_list     tokens;
  struct wl_listener display_destroy;
  unsigned           n_tokens;
};

struct vt_xdg_activation_token_t {
  struct wl_list link;
  char           name[VT_RANDOM_TOKEN_SIZE];
  uint32_t       time;
};

struct vt_xdg_activation_request_t {
  struct vt_xdg_activation_t *activation;
  struct vt_seat_t           *seat;
  struct wl_listener          surface_destroy;
  uint32_t                    serial;
  bool                        committed;
  bool                        surface_gone;
};

static void _activation_destroy_resource(struct wl_client   *client,
                                         struct wl_resource *res);

static void _activation_remove_token(struct vt_xdg_activation_t *activation,
                                     struct vt_xdg_activation_token_t *token);

static void _activation_prune(struct vt_xdg_activation_t *activation,
                              uint32_t                    now);

static void _activation_display_destroy(struct wl_listener *listener,
                                        void               *data);

static void _activation_request_destroy(struct wl_resource *res);

static void _activation_origin_destroy(struct wl_listener *listener,
                                       void               *data);

static bool _activation_request_open(struct wl_resource *res);

static void _activation_set_serial(struct wl_client   *client,
                                   struct wl_resource *res, uint32_t serial,
                                   struct wl_resource *seat);

static void _activation_set_app_id(struct wl_client   *client,
                                   struct wl_resource *res, const char *app_id);

static void _activation_set_surface(struct wl_client   *client,
                                    struct wl_resource *res,
                                    struct wl_resource *surface);

static void _activation_commit(struct wl_client   *client,
                               struct wl_resource *res);

static void _activation_get_token(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t id);

static void _activation_activate(struct wl_client   *client,
                                 struct wl_resource *res, const char *name,
                                 struct wl_resource *surface);

static void _activation_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id);

static const struct xdg_activation_v1_interface activation_impl = {
    .destroy = _activation_destroy_resource,
    .get_activation_token = _activation_get_token,
    .activate = _activation_activate,
};

static const struct xdg_activation_token_v1_interface activation_token_impl = {
    .set_serial = _activation_set_serial,
    .set_app_id = _activation_set_app_id,
    .set_surface = _activation_set_surface,
    .commit = _activation_commit,
    .destroy = _activation_destroy_resource,
};

static void _activation_destroy_resource(struct wl_client   *client,
                                         struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _activation_remove_token(struct vt_xdg_activation_t *activation,
                                     struct vt_xdg_activation_token_t *token) {
  wl_list_remove(&token->link);
  activation->n_tokens--;
  free(token);
}

static void _activation_prune(struct vt_xdg_activation_t *activation,
                              uint32_t                    now) {
  struct vt_xdg_activation_token_t *token, *tmp;

  wl_list_for_each_safe(token, tmp, &activation->tokens, link) {
    if (now - token->time < ACTIVATION_TOKEN_MAX_AGE_MS)
      break;

    _activation_remove_token(activation, token);
  }
}

static void _activation_display_destroy(struct wl_listener *listener,
                                        void               *data) {
  (void)data;
  struct vt_xdg_activation_t *activation =
      wl_container_of(listener, activation, display_destroy);
  struct vt_xdg_activation_token_t *token, *tmp;

  wl_list_for_each_safe(token, tmp, &activation->tokens, link) {
    _activation_remove_token(activation, token);
  }

  wl_list_remove(&listener->link);
  free(activation);
}

static void _activation_request_destroy(struct wl_resource *res) {
  struct vt_xdg_activation_request_t *request = wl_resource_get_user_data(res);
  wl_list_remove(&request->surface_destroy.link);

  free(request);
}

static void _activation_origin_destroy(struct wl_listener *listener,
                                       void               *data) {
  (void)data;
  struct vt_xdg_activation_request_t *request =
      wl_container_of(listener, request, surface_destroy);
  request->surface_gone = true;
  wl_list_remove(&listener->link);
  wl_list_init(&listener->link);
}

static bool _activation_request_open(struct wl_resource *res) {
  struct vt_xdg_activation_request_t *request = wl_resource_get_user_data(res);

  if (!request->committed)
    return true;

  wl_resource_post_error(res, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
                         "activation token request was already committed");
  return false;
}

static void _activation_set_serial(struct wl_client   *client,
                                   struct wl_resource *res, uint32_t serial,
                                   struct wl_resource *seat) {
  (void)client;

  if (!_activation_request_open(res))
    return;

  struct vt_xdg_activation_request_t *request = wl_resource_get_user_data(res);
  request->seat = wl_resource_get_user_data(seat);
  request->serial = serial;
}

static void _activation_set_app_id(struct wl_client   *client,
                                   struct wl_resource *res,
                                   const char         *app_id) {
  (void)client;
  (void)app_id;
  /* app ids are hints, so focus permission comes from the input serial */
  _activation_request_open(res);
}

static void _activation_set_surface(struct wl_client   *client,
                                    struct wl_resource *res,
                                    struct wl_resource *surface) {
  (void)client;

  if (!_activation_request_open(res))
    return;

  struct vt_xdg_activation_request_t *request = wl_resource_get_user_data(res);
  wl_list_remove(&request->surface_destroy.link);
  wl_resource_add_destroy_listener(surface, &request->surface_destroy);
  request->surface_gone = false;
}

static void _activation_commit(struct wl_client   *client,
                               struct wl_resource *res) {
  if (!_activation_request_open(res))
    return;

  struct vt_xdg_activation_request_t *request = wl_resource_get_user_data(res);
  request->committed = true;
  wl_list_remove(&request->surface_destroy.link);
  wl_list_init(&request->surface_destroy.link);

  char name[VT_RANDOM_TOKEN_SIZE];

  if (!vt_util_random_token(name)) {
    xdg_activation_token_v1_send_done(res, "");
    return;
  }

  uint32_t                    now = vt_util_get_time_msec();
  struct vt_xdg_activation_t *activation = request->activation;
  _activation_prune(activation, now);

  if (!request->surface_gone && request->seat &&
      vt_seat_validate_input_serial_age(request->seat, client, request->serial,
                                        now, ACTIVATION_INPUT_MAX_AGE_MS)) {
    struct vt_xdg_activation_token_t *token = malloc(sizeof(*token));

    if (!token) {
      wl_resource_post_no_memory(res);
      return;
    }

    if (activation->n_tokens == ACTIVATION_MAX_TOKENS) {
      struct vt_xdg_activation_token_t *old =
          wl_container_of(activation->tokens.next, old, link);
      _activation_remove_token(activation, old);
    }

    memcpy(token->name, name, sizeof(name));
    token->time = now;
    wl_list_insert(activation->tokens.prev, &token->link);
    activation->n_tokens++;
  }

  xdg_activation_token_v1_send_done(res, name);
}

static void _activation_get_token(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t id) {
  struct vt_xdg_activation_request_t *request = calloc(1, sizeof(*request));

  if (!request) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct wl_resource *token =
      wl_resource_create(client, &xdg_activation_token_v1_interface,
                         wl_resource_get_version(res), id);

  if (!token) {
    free(request);
    wl_resource_post_no_memory(res);
    return;
  }

  request->activation = wl_resource_get_user_data(res);
  wl_list_init(&request->surface_destroy.link);
  request->surface_destroy.notify = _activation_origin_destroy;
  wl_resource_set_implementation(token, &activation_token_impl, request,
                                 _activation_request_destroy);
}

static void _activation_activate(struct wl_client   *client,
                                 struct wl_resource *res, const char *name,
                                 struct wl_resource *surface) {
  (void)client;
  struct vt_xdg_activation_t *activation = wl_resource_get_user_data(res);
  _activation_prune(activation, vt_util_get_time_msec());

  struct vt_xdg_activation_token_t *token;

  wl_list_for_each(token, &activation->tokens, link) {
    if (strcmp(token->name, name))
      continue;

    _activation_remove_token(activation, token);
    struct vt_surface_t *surf = wl_resource_get_user_data(surface);

    if (surf && vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL)) {
      struct vt_xdg_surface_t *xdg = surf->role.data;

      if (xdg)
        vt_proto_vt_shell_activate(xdg->toplevel);
    }

    return;
  }
}

static void _activation_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id) {
  struct wl_resource *res =
      wl_resource_create(client, &xdg_activation_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &activation_impl, data, NULL);
}

bool vt_proto_xdg_activation_init(struct vt_compositor_t *comp) {
  struct vt_xdg_activation_t *activation = calloc(1, sizeof(*activation));

  if (!activation)
    return false;

  if (!wl_global_create(comp->wl.dsp, &xdg_activation_v1_interface, 1,
                        activation, _activation_bind)) {
    free(activation);
    return false;
  }

  wl_list_init(&activation->tokens);
  activation->display_destroy.notify = _activation_display_destroy;
  wl_display_add_destroy_listener(comp->wl.dsp, &activation->display_destroy);

  return true;
}
