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

#define _GNU_SOURCE
#include "security_context.h"
#include "ext-data-control-v1-server-protocol.h"
#include "ext-foreign-toplevel-list-v1-server-protocol.h"
#include "ext-session-lock-v1-server-protocol.h"
#include "security-context-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "vt-background-v2-server-protocol.h"
#include "vt-keybinds-v2-server-protocol.h"
#include "vt-shell-v2-server-protocol.h"
#include "vt-window-list-v2-server-protocol.h"

#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server.h>

struct vt_security_context_t {
  struct vt_compositor_t *comp;
  struct wl_event_source *listen_source, *close_source;
  struct wl_listener      display_destroy;
  int                     listen_fd, close_fd;
  unsigned                refs;
  bool                    committed;
  char                   *engine, *app_id, *instance_id;
};

struct vt_security_client_t {
  struct vt_security_context_t *context;
  struct wl_listener            destroy;
};

static void _security_context_unref(struct vt_security_context_t *ctx);

static void _security_context_stop(struct vt_security_context_t *ctx);

static void _security_context_display_destroy(struct wl_listener *listener,
                                              void               *data);

static void _security_context_client_destroy(struct wl_listener *listener,
                                             void               *data);

static bool _security_context_global_filter(const struct wl_client *client,
                                            const struct wl_global *global,
                                            void                   *data);

static int _security_context_close(int fd, uint32_t mask, void *data);

static int _security_context_accept(int fd, uint32_t mask, void *data);

static void _security_context_destroy(struct wl_client   *client,
                                      struct wl_resource *res);

static void _security_context_unbind(struct wl_resource *res);

static void _security_context_set(struct wl_resource *res, char **field,
                                  const char *value);

static void _security_context_set_engine(struct wl_client   *client,
                                         struct wl_resource *res,
                                         const char         *value);

static void _security_context_set_app(struct wl_client   *client,
                                      struct wl_resource *res,
                                      const char         *value);

static void _security_context_set_instance(struct wl_client   *client,
                                           struct wl_resource *res,
                                           const char         *value);

static void _security_context_commit(struct wl_client   *client,
                                     struct wl_resource *res);

static bool _security_context_is_listener(int fd);

static void _security_context_create(struct wl_client   *client,
                                     struct wl_resource *res, uint32_t id,
                                     int listen_fd, int close_fd);

static void _security_context_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id);

static const struct wp_security_context_manager_v1_interface manager_impl = {
    .destroy = _security_context_destroy,
    .create_listener = _security_context_create,
};

static const struct wp_security_context_v1_interface context_impl = {
    .destroy = _security_context_destroy,
    .set_sandbox_engine = _security_context_set_engine,
    .set_app_id = _security_context_set_app,
    .set_instance_id = _security_context_set_instance,
    .commit = _security_context_commit,
};

static void _security_context_unref(struct vt_security_context_t *ctx) {
  if (--ctx->refs)
    return;

  if (ctx->listen_fd >= 0)
    close(ctx->listen_fd);

  if (ctx->close_fd >= 0)
    close(ctx->close_fd);

  free(ctx->engine);
  free(ctx->app_id);
  free(ctx->instance_id);
  free(ctx);
}

static void _security_context_stop(struct vt_security_context_t *ctx) {
  wl_event_source_remove(ctx->listen_source);
  wl_event_source_remove(ctx->close_source);
  wl_list_remove(&ctx->display_destroy.link);
  close(ctx->listen_fd);
  close(ctx->close_fd);
  ctx->listen_source = ctx->close_source = NULL;
  ctx->listen_fd = ctx->close_fd = -1;
  _security_context_unref(ctx);
}

static void _security_context_display_destroy(struct wl_listener *listener,
                                              void               *data) {
  (void)data;
  struct vt_security_context_t *ctx =
      wl_container_of(listener, ctx, display_destroy);
  _security_context_stop(ctx);
}

static void _security_context_client_destroy(struct wl_listener *listener,
                                             void               *data) {
  (void)data;
  struct vt_security_client_t *client =
      wl_container_of(listener, client, destroy);
  wl_list_remove(&listener->link);
  _security_context_unref(client->context);
  free(client);
}

static bool _security_context_global_filter(const struct wl_client *client,
                                            const struct wl_global *global,
                                            void                   *data) {
  (void)data;
  const struct wl_interface *iface = wl_global_get_interface(global);

  if (iface == &wp_security_context_manager_v1_interface ||
      iface == &ext_foreign_toplevel_list_v1_interface ||
      iface == &ext_data_control_manager_v1_interface ||
      iface == &ext_session_lock_manager_v1_interface ||
      iface == &vt_keybinds_v2_interface || iface == &vt_shell_v2_interface ||
      iface == &vt_window_list_v2_interface ||
      iface == &vt_background_shell_v2_interface)
    return vt_proto_security_context_client_trusted(client);

  return true;
}

static int _security_context_close(int fd, uint32_t mask, void *data) {
  (void)fd;

  if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
    _security_context_stop(data);

  return 0;
}

static int _security_context_accept(int fd, uint32_t mask, void *data) {
  struct vt_security_context_t *ctx = data;
  struct pollfd                 close_poll = {.fd = ctx->close_fd};

  if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR) ||
      (poll(&close_poll, 1, 0) > 0 &&
       (close_poll.revents & (POLLHUP | POLLERR)))) {
    _security_context_stop(ctx);
    return 0;
  }

  /* leave room for other clients when a broker queues lots of connections */
  for (int i = 0; i < 16; i++) {
    int socket = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

    if (socket < 0)
      break;

    struct vt_security_client_t *client = malloc(sizeof(*client));

    if (!client) {
      close(socket);
      break;
    }

    struct wl_client *wl_client = wl_client_create(ctx->comp->wl.dsp, socket);

    if (!wl_client) {
      free(client);
      close(socket);
      break;
    }

    ctx->refs++;
    client->context = ctx;
    client->destroy.notify = _security_context_client_destroy;
    wl_client_add_destroy_listener(wl_client, &client->destroy);
  }

  return 0;
}

static void _security_context_destroy(struct wl_client   *client,
                                      struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _security_context_unbind(struct wl_resource *res) {
  _security_context_unref(wl_resource_get_user_data(res));
}

static void _security_context_set(struct wl_resource *res, char **field,
                                  const char *value) {
  struct vt_security_context_t *ctx = wl_resource_get_user_data(res);

  if (ctx->committed) {
    wl_resource_post_error(res, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED,
                           "security context has already been committed");
    return;
  }

  if (*field) {
    wl_resource_post_error(res, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_SET,
                           "security context metadata has already been set");
    return;
  }

  *field = strdup(value);

  if (!*field)
    wl_resource_post_no_memory(res);
}

static void _security_context_set_engine(struct wl_client   *client,
                                         struct wl_resource *res,
                                         const char         *value) {
  (void)client;
  struct vt_security_context_t *ctx = wl_resource_get_user_data(res);
  _security_context_set(res, &ctx->engine, value);
}

static void _security_context_set_app(struct wl_client   *client,
                                      struct wl_resource *res,
                                      const char         *value) {
  (void)client;
  struct vt_security_context_t *ctx = wl_resource_get_user_data(res);
  _security_context_set(res, &ctx->app_id, value);
}

static void _security_context_set_instance(struct wl_client   *client,
                                           struct wl_resource *res,
                                           const char         *value) {
  (void)client;
  struct vt_security_context_t *ctx = wl_resource_get_user_data(res);
  _security_context_set(res, &ctx->instance_id, value);
}

static void _security_context_commit(struct wl_client   *client,
                                     struct wl_resource *res) {
  struct vt_security_context_t *ctx = wl_resource_get_user_data(res);

  if (ctx->committed) {
    wl_resource_post_error(res, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED,
                           "security context has already been committed");
    return;
  }

  struct wl_event_loop *loop = ctx->comp->wl.evloop;
  ctx->close_source = wl_event_loop_add_fd(loop, ctx->close_fd, 0,
                                           _security_context_close, ctx);

  if (!ctx->close_source) {
    wl_client_post_implementation_error(
        client, "cannot watch security context close fd");
    return;
  }

  ctx->listen_source = wl_event_loop_add_fd(
      loop, ctx->listen_fd, WL_EVENT_READABLE, _security_context_accept, ctx);

  if (!ctx->listen_source) {
    wl_event_source_remove(ctx->close_source);
    ctx->close_source = NULL;
    wl_client_post_implementation_error(
        client, "cannot watch security context listen fd");
    return;
  }

  ctx->committed = true;
  ctx->refs++;
  ctx->display_destroy.notify = _security_context_display_destroy;
  wl_display_add_destroy_listener(ctx->comp->wl.dsp, &ctx->display_destroy);
}

static bool _security_context_is_listener(int fd) {
  struct sockaddr_storage address;
  socklen_t               address_size = sizeof(address);
  int                     accepting, type;
  socklen_t               opt_size = sizeof(accepting);

  if (getsockname(fd, (struct sockaddr *)&address, &address_size) < 0 ||
      address.ss_family != AF_UNIX ||
      getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &opt_size) < 0 ||
      !accepting || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &opt_size) < 0 ||
      type != SOCK_STREAM)
    return false;

  int flags = fcntl(fd, F_GETFL);
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static void _security_context_create(struct wl_client   *client,
                                     struct wl_resource *res, uint32_t id,
                                     int listen_fd, int close_fd) {
  if (!vt_proto_security_context_client_trusted(client)) {
    wl_resource_post_error(res, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_NESTED,
                           "security contexts cannot be nested");
    goto fail;
  }

  if (!_security_context_is_listener(listen_fd)) {
    wl_resource_post_error(
        res, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_INVALID_LISTEN_FD,
        "security context requires a listening Unix socket");
    goto fail;
  }

  struct vt_security_context_t *ctx = calloc(1, sizeof(*ctx));

  if (!ctx) {
    wl_resource_post_no_memory(res);
    goto fail;
  }

  struct wl_resource *context =
      wl_resource_create(client, &wp_security_context_v1_interface,
                         wl_resource_get_version(res), id);

  if (!context) {
    free(ctx);
    wl_resource_post_no_memory(res);
    goto fail;
  }

  ctx->comp = wl_resource_get_user_data(res);
  ctx->listen_fd = listen_fd;
  ctx->close_fd = close_fd;
  ctx->refs = 1;
  wl_resource_set_implementation(context, &context_impl, ctx,
                                 _security_context_unbind);
  return;

fail:
  close(listen_fd);
  close(close_fd);
}

static void _security_context_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id) {
  struct wl_resource *res = wl_resource_create(
      client, &wp_security_context_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, data, NULL);
}

bool vt_proto_security_context_init(struct vt_compositor_t *comp) {
  if (!wl_global_create(comp->wl.dsp, &wp_security_context_manager_v1_interface,
                        1, comp, _security_context_bind))
    return false;

  wl_display_set_global_filter(comp->wl.dsp, _security_context_global_filter,
                               NULL);
  return true;
}

bool vt_proto_security_context_client_trusted(const struct wl_client *client) {
  uid_t uid;
  wl_client_get_credentials(client, NULL, &uid, NULL);
  return uid == geteuid() &&
         !wl_client_get_destroy_listener((struct wl_client *)client,
                                         _security_context_client_destroy);
}
