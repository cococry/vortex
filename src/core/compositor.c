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
#define _POSIX_C_SOURCE 200809L

#include "protocols/vt_background.h"
#include "protocols/vt_keybinds.h"
#include "protocols/vt_shell.h"
#include "protocols/vt_surface.h"
#include "protocols/vt_window_list.h"
#include "src/core/profiling.h"
#include "vt-background-v2-server-protocol.h"

#include "src/input/input.h"
#include "src/input/wl_seat.h"
#include "src/protocols/alpha_modifier.h"
#include "src/protocols/commit_timing.h"
#include "src/protocols/content_type.h"
#include "src/protocols/cursor_shape.h"
#include "src/protocols/data_control.h"
#include "src/protocols/fifo.h"
#include "src/protocols/foreign_toplevel_list.h"
#include "src/protocols/fractional_scale.h"
#include "src/protocols/idle_inhibit.h"
#include "src/protocols/idle_notify.h"
#include "src/protocols/keyboard_shortcuts_inhibit.h"
#include "src/protocols/pointer_constraints.h"
#include "src/protocols/pointer_gestures.h"
#include "src/protocols/pointer_warp.h"
#include "src/protocols/presentation.h"
#include "src/protocols/primary_selection.h"
#include "src/protocols/relative_pointer.h"
#include "src/protocols/security_context.h"
#include "src/protocols/session_lock.h"
#include "src/protocols/single_pixel_buffer.h"
#include "src/protocols/surface_outputs.h"
#include "src/protocols/tearing_control.h"
#include "src/protocols/text_input.h"
#include "src/protocols/viewporter.h"
#include "src/protocols/wl_data_device.h"
#include "src/protocols/wl_fixes.h"
#include "src/protocols/wl_output.h"
#include "src/protocols/wl_subcompositor.h"
#include "src/protocols/wl_surface.h"
#include "src/protocols/xdg_activation.h"
#include "src/protocols/xdg_decoration.h"
#include "src/protocols/xdg_dialog.h"
#include "src/protocols/xdg_foreign.h"
#include "src/protocols/xdg_output.h"
#include "src/protocols/xdg_shell.h"
#include "src/protocols/xdg_toplevel_drag.h"
#include "src/render/renderer.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/vt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <unistd.h>

#include <wayland-server.h>

#include "config.h"
#if VT_REALTIME
#include <linux/capability.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#endif
#include "core_types.h"
#include "scene.h"
#include "surface.h"

#include "compositor.h"

#define _SUBSYS_NAME "COMPOSITOR"

static void _vt_comp_commit_handler(void *data);

static bool _vt_comp_render_output(struct vt_compositor_t *c,
                                   struct vt_output_t     *output);

static void _vt_comp_log_help(void);

static bool _vt_comp_build_backend(char *path, size_t size, const char *name);

static bool _vt_comp_notify_ready(struct vt_compositor_t *c, int fd);

static bool _vt_comp_wl_init(struct vt_compositor_t *c);

static void _vt_comp_wl_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id);

#ifdef WL_COMPOSITOR_RELEASE_SINCE_VERSION
static void _vt_comp_wl_release(struct wl_client   *client,
                                struct wl_resource *res);
#endif

static void _vt_comp_wl_surface_create(struct wl_client   *client,
                                       struct wl_resource *resource,
                                       uint32_t            id);

static void
     _vt_comp_wl_region_handle_resource_destroy(struct wl_resource *resource);
void _vt_comp_wl_surface_create_region(struct wl_client   *client,
                                       struct wl_resource *resource,
                                       uint32_t            id);

static void _vt_comp_wl_region_destroy(struct wl_client   *client,
                                       struct wl_resource *resource);

static void _vt_comp_wl_region_add(struct wl_client   *client,
                                   struct wl_resource *resource, int32_t x,
                                   int32_t y, int32_t width, int32_t height);

static void _vt_comp_wl_region_subtract(struct wl_client   *client,
                                        struct wl_resource *resource, int32_t x,
                                        int32_t y, int32_t width,
                                        int32_t height);
static void _vt_comp_schedule_output_commit(struct vt_compositor_t *comp,
                                            struct vt_output_t     *output);

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = _vt_comp_wl_surface_create,
    .create_region = _vt_comp_wl_surface_create_region,
#ifdef WL_COMPOSITOR_RELEASE_SINCE_VERSION
    .release = _vt_comp_wl_release,
#endif
};

static const struct wl_region_interface region_impl = {
    .add = _vt_comp_wl_region_add,
    .destroy = _vt_comp_wl_region_destroy,
    .subtract = _vt_comp_wl_region_subtract,
};

struct vt_cli_flag_vals_t {
  const char                 *backend_str;
  enum vt_rendering_backend_t selected_renderer;
  int                         ready_fd;
};

static void *_vt_comp_dl_handle = NULL;

#ifdef WL_COMPOSITOR_RELEASE_SINCE_VERSION
static void _vt_comp_wl_release(struct wl_client   *client,
                                struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}
#endif

void _vt_comp_commit_handler(void *data) {
  VT_PROFILE_SCOPE();

  struct vt_output_t *output = data;
  assert(output && output->backend);
  output->commit_source = NULL;

  struct vt_compositor_t *c = output->backend->comp;
  assert(c && c->backend);

  if (output->backend->comp->suspended) {
    return;
  }

  if (output->needs_repaint) {
    if (c->backend->impl.prepare_output_frame &&
        !c->backend->impl.prepare_output_frame(c->backend, output)) {
      return;
    }

    if (!_vt_comp_render_output(c, output)) {
      if (output->impl && output->impl->repaint_failed)
        output->impl->repaint_failed(output);

      return;
    }

    VT_TRACE(c->log, "Pending repaint on output %p got satisfied.",
             (void *)output);
  }

  if (output->cursor_dirty) {
    /* Backends that schedule a cursor commit must have a way to commit only the
     * cursor */
    struct vt_backend_t *backend = output->backend;

    assert(backend->impl.commit_cursor_only);

    backend->impl.commit_cursor_only(backend, output);
  }
}

/* Heed my words struggeler... */
void vt_comp_frame_done(struct vt_compositor_t *c, struct vt_output_t *output,
                        uint32_t t) {
  VT_PROFILE_SCOPE();

  if (!c || !output)
    return;

  vt_proto_vt_shell_frame(output, t);
  vt_proto_vt_surface_frame(output, t);
  struct vt_presented_surface_t *entry, *tmp;

  wl_list_for_each_safe(entry, tmp, &output->presented_surfaces, link) {
    if (entry->surf && (!c->session_lock.active ||
                        vt_proto_session_lock_surface_allowed(entry->surf)))
      vt_surface_frame_done(entry->surf, t);

    wl_list_remove(&entry->link);
    free(entry);
  }

  VT_TRACE(c->log, "Sent frame callbacks for output %p.", (void *)output);
}

void vt_comp_frame_done_all(struct vt_compositor_t *c, uint32_t t) {
  VT_PROFILE_SCOPE();

  if (!c)
    return;

  struct vt_output_t *output;

  wl_list_for_each(output, &c->outputs, link_global) {
    vt_proto_vt_shell_frame(output, t);
  }

  struct vt_surface_t *surf;

  wl_list_for_each(surf, &c->surfaces, link) {
    if (!c->session_lock.active || vt_proto_session_lock_surface_allowed(surf))
      vt_surface_frame_done(surf, t);
  }

  VT_TRACE(c->log, "Sent wl_callback.done() for all pending frame callbacks of "
                   "all surfaces.");
}

bool _vt_comp_render_output(struct vt_compositor_t *c,
                            struct vt_output_t     *output) {
  VT_PROFILE_SCOPE();

  if (!c || !c->backend || !c->backend->impl.handle_frame || !output)
    return false;

  return vt_comp_repaint_scene(c, output) &&
         c->backend->impl.handle_frame(c->backend, output);
}

static bool _flag_cmp(const char *flag, const char *lng, const char *shrt) {
  return strcmp(flag, lng) == 0 || strcmp(flag, shrt) == 0;
}

static enum vt_rendering_backend_t
_get_render_backend_from_str(const char *str) {
  if (!str)
    return VT_RENDERING_BACKEND_INVALID;
#if VT_HAS_OPENGL
  if (strcmp(str, "opengl") == 0)
    return VT_RENDERING_BACKEND_EGL_OPENGL;
#endif
#if VT_HAS_VULKAN
  if (strcmp(str, "vulkan") == 0)
    return VT_RENDERING_BACKEND_VULKAN;
#endif
  return VT_RENDERING_BACKEND_INVALID;
}

static char **_get_valid_renderers(size_t *count_out) {
  if (!count_out)
    return NULL;
  *count_out = 0;

  char **renderers = malloc(sizeof(char *) * 2);

  if (!renderers)
    return NULL;

  size_t n = 0;
#if VT_HAS_VULKAN
  renderers[n++] = strdup("vulkan");
#endif
#if VT_HAS_OPENGL
  renderers[n++] = strdup("opengl");
#endif
  *count_out = n;
  return renderers;
}

static bool _vt_comp_build_backend(char *path, size_t size, const char *name) {
  char    executable[PATH_MAX];
  ssize_t len = readlink("/proc/self/exe", executable, sizeof(executable) - 1);

  if (len <= 0 || (size_t)len == sizeof(executable) - 1)
    return false;

  executable[len] = '\0';
  *strrchr(executable, '/') = '\0';
  const char *dir = strcmp(name, "wl") == 0 ? "wayland" : name;
  int         n = snprintf(path, size, "%s/src/backends/%s/lib%s-backend.so",
                           executable, dir, name);
  return n > 0 && (size_t)n < size && access(path, R_OK) == 0;
}

static char **_scan_valid_backends(size_t *count_out) {
  if (count_out)
    *count_out = 0;

  /* the build tree has a separate directory for each backend */
  char        path[PATH_MAX];
  const char *names[] = {"drm", "wl", "x11"};
  char      **built = calloc(3, sizeof(*built));

  if (!built)
    return NULL;

  size_t count = 0;

  for (size_t i = 0; i < 3; i++) {
    if (_vt_comp_build_backend(path, sizeof(path), names[i])) {
      built[count] = strdup(names[i]);

      if (built[count])
        count++;
    }
  }

  if (count) {
    if (count_out)
      *count_out = count;

    return built;
  }

  free(built);
  int path_len =
      snprintf(path, sizeof(path), "%s/%s", VORTEX_PREFIX, VORTEX_BACKEND_DIR);

  if (path_len < 0 || (size_t)path_len >= sizeof(path))
    return NULL;

  DIR *dir = opendir(path);

  if (!dir) {
    perror("opendir");
    return NULL;
  }

  struct dirent *entry;
  char         **list = NULL;

  while ((entry = readdir(dir)) != NULL) {
    const char *name = entry->d_name;
    const char *prefix = "lib";
    const char *suffix = "-backend.so";

    size_t len = strlen(name);
    size_t prefix_len = strlen(prefix);
    size_t suffix_len = strlen(suffix);

    if (len > prefix_len + suffix_len &&
        strncmp(name, prefix, prefix_len) == 0 &&
        strcmp(name + len - suffix_len, suffix) == 0) {

      // Extract <name> part between prefix and suffix
      size_t core_len = len - prefix_len - suffix_len;
      char  *backend = malloc(core_len + 1);

      if (!backend)
        continue;
      memcpy(backend, name + prefix_len, core_len);
      backend[core_len] = '\0';

      char **new_list = realloc(list, (count + 2) * sizeof(char *));

      if (!new_list) {
        free(backend);

        for (size_t i = 0; i < count; i++)
          free(list[i]);
        free(list);
        closedir(dir);
        return NULL;
      }
      list = new_list;
      list[count++] = backend;
      list[count] = NULL;
    }
  }

  closedir(dir);

  if (count_out)
    *count_out = count;
  return list;
}

bool _vt_comp_handle_cmd_flags(struct vt_compositor_t *c, int argc, char **argv,
                               struct vt_cli_flag_vals_t *o_vals) {
  if (!c || argc < 0 || (argc > 0 && !argv) || !o_vals)
    return false;

  *o_vals = (struct vt_cli_flag_vals_t){.ready_fd = -1};

  const char *selected_backend = NULL;

  enum vt_rendering_backend_t selected_renderer = VT_RENDERING_BACKEND_INVALID;

  if (argc > 1) {
    for (int i = 1; i < argc; i++) {
      char *flag = argv[i];

      if (!flag)
        continue;

      if (_flag_cmp(flag, "--logfile", "-lf")) {
        if (c->log.stream != stdout && c->log.stream != stderr)
          continue;

        // keep the current stream on failure, log macros never check NULL
        const char *logpath = vt_util_log_get_filepath();
        FILE       *stream = logpath ? fopen(logpath, "a") : NULL;

        if (stream) {
          static char log_buffer[64 * 1024];
          setvbuf(stream, log_buffer, _IOFBF, sizeof(log_buffer));
          c->log.stream = stream;
        } else {
          perror("log fopen");
        }
      } else if (_flag_cmp(flag, "--verbose", "-vb")) {
        c->log.verbose = true;
      } else if (_flag_cmp(flag, "--quiet", "-q")) {
        c->log.quiet = true;
      } else if (_flag_cmp(flag, "-h", "--help")) {
        _vt_comp_log_help();
      } else if (_flag_cmp(flag, "-v", "--version")) {
        printf("%s\n", _VERSION);
        exit(0);
      } else if (!strcmp(flag, "--ready-fd")) {
        if (i + 1 >= argc || o_vals->ready_fd >= 0) {
          VT_ERROR(c->log, "Expected a single file descriptor for --ready-fd.");
          return false;
        }

        char *end = NULL;
        errno = 0;
        long fd = strtol(argv[++i], &end, 10);

        if (errno || end == argv[i] || *end || fd < 3 || fd > INT_MAX) {
          VT_ERROR(c->log, "Invalid --ready-fd '%s'. Use a descriptor >= 3.",
                   argv[i]);
          return false;
        }

        int flags = fcntl((int)fd, F_GETFL);

        if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY ||
            fcntl((int)fd, F_SETFD, FD_CLOEXEC) < 0) {
          VT_ERROR(c->log, "--ready-fd %ld must be open for writing.", fd);
          return false;
        }

        o_vals->ready_fd = (int)fd;
      } else if (_flag_cmp(flag, "-b", "--backend")) {
        if (i + 1 >= argc) {
          VT_ERROR(c->log, "Missing value for %s", flag);
          exit(1);
        }
        char *backend_str = argv[++i];

        if (strlen(backend_str) > 31)
          exit(1);
        size_t n;
        char **valid_backends = _scan_valid_backends(&n);
        bool   valid = false;

        for (size_t j = 0; j < n; j++)
          if (strcmp(backend_str, valid_backends[j]) == 0) {
            valid = true;
            break;
          }

        if (!valid) {
          VT_ERROR(c->log, "Invalid compositor backend: '%s'", backend_str);
          fprintf(stderr, " Valid options for backends are: [ ");

          for (size_t j = 0; j < n; j++)
            fprintf(stderr, "%s%s ", valid_backends[j], j != n - 1 ? "," : "");
          fprintf(stderr, "]\n");

          for (size_t j = 0; j < n; j++) {
            free(valid_backends[j]);
          }
          free(valid_backends);
          exit(1);
        }

        for (size_t j = 0; j < n; j++)
          free(valid_backends[j]);
        free(valid_backends);
        selected_backend = backend_str;
      } else if (_flag_cmp(flag, "-r", "--renderer")) {
        if (i + 1 >= argc) {
          VT_ERROR(c->log, "Missing value for %s", flag);
          exit(1);
        }
        char *render_str = argv[++i];

        if (strlen(render_str) > 31)
          exit(1);

        size_t n_valid_renderers = 0;
        char **valid_renderers = _get_valid_renderers(&n_valid_renderers);

        if (!valid_renderers) {
          VT_ERROR(c->log, "Internal error");
          exit(1);
        }

        for (size_t i = 0; i < n_valid_renderers; i++) {
          if (strcmp(render_str, valid_renderers[i]) == 0) {
            selected_renderer = _get_render_backend_from_str(render_str);
            assert(selected_renderer != VT_RENDERING_BACKEND_INVALID);
            break;
          }
        }

        if (selected_renderer == VT_RENDERING_BACKEND_INVALID) {
          VT_ERROR(c->log, "Invalid compositor renderer: '%s'", render_str);
          fprintf(stderr, " Valid options for backends are: [ ");

          for (size_t j = 0; j < n_valid_renderers; j++)
            fprintf(stderr, "%s%s ", valid_renderers[j],
                    j != n_valid_renderers - 1 ? "," : "");
          fprintf(stderr, "]\n");

          for (size_t j = 0; j < n_valid_renderers; j++) {
            free(valid_renderers[j]);
          }
          free(valid_renderers);
          exit(1);
        }

        for (size_t j = 0; j < n_valid_renderers; j++) {
          free(valid_renderers[j]);
        }
        free(valid_renderers);
      } else if (_flag_cmp(flag, "-bp", "--backend-path")) {
        if (i + 1 >= argc) {
          VT_ERROR(c->log, "Missing value for %s", flag);
          exit(1);
        }
        char *backend_path = argv[++i];
        c->_cmd_line_backend_path = backend_path;
      } else if (_flag_cmp(flag, "-vo", "--virtual-outputs")) {
        if (i + 1 >= argc) {
          VT_ERROR(c->log, "Missing value for %s", flag);
          exit(1);
        }
        char *end = NULL;
        errno = 0;
        long n_virtual_outputs = strtol(argv[++i], &end, 10);

        if (errno || end == argv[i] || *end != '\0' || n_virtual_outputs <= 0 ||
            n_virtual_outputs > INT_MAX) {
          VT_ERROR(c->log, "Invalid number of virtual outputs: '%s'", argv[i]);
          exit(1);
        }
        c->n_virtual_outputs = (int)n_virtual_outputs;
        VT_TRACE(c->log, "Virtual outputs set to %d", c->n_virtual_outputs);
      } else if (!strcmp(flag, "--output-scale")) {
        if (i + 1 >= argc || !vt_output_configure_scale(c, argv[++i])) {
          VT_ERROR(c->log, "Invalid output scale. Use --output-scale 1.25 or "
                           "--output-scale NAME=1.25.");
          exit(1);
        }
      } else if (_flag_cmp(flag, "-expt", "--exclude-protocol")) {
        if (i + 1 >= argc) {
          VT_ERROR(c->log, "Missing value for %s", flag);
          exit(1);
        }
        int first = ++i;

        for (; i < argc; i++) {
          if (!argv[i] || argv[i][0] == '-')
            break;

          if (strcmp(argv[i], "linux-dmabuf") == 0) {
            c->have_proto_dmabuf = false;
          } else if (strcmp(argv[i], "linux-dmabuf-explicit-sync") == 0) {
            c->have_proto_dmabuf_explicit_sync = false;
          } else {
            VT_ERROR(c->log,
                     "Protocol %s is not valid, valid protocols are: "
                     "[ 'linux-dmabuf', 'linux-dmabuf-explicit-sync' ] ",
                     argv[i]);
            exit(1);
          }
        }

        if (i == first) {
          VT_ERROR(c->log, "Missing value for %s", flag);
          exit(1);
        }
        i--;
      } else {
        VT_ERROR(c->log,
                 "invalid option -- '%s'. Use --help to see valid options",
                 flag);
        exit(1);
      }
    }
  }

  if (selected_renderer == VT_RENDERING_BACKEND_INVALID) {
#if VT_HAS_VULKAN
    selected_renderer = VT_RENDERING_BACKEND_VULKAN;
#elif VT_HAS_OPENGL
    selected_renderer = VT_RENDERING_BACKEND_EGL_OPENGL;
#else
    VT_ERROR(c->log, "Vortex has not built any GPU renderers. Exiting.");
    exit(1);
#endif
  }

  o_vals->backend_str = selected_backend;
  o_vals->selected_renderer = selected_renderer;
  return true;
}

void _vt_comp_log_help(void) {
  printf("Usage: vortex-server [option:s] (value:s)\n");
  printf("Options: \n");
  printf("%-35s %s\n", "-h, --help", "Show this help message and exit");
  printf("%-35s %s\n", "-v, --version", "Show version information");
  printf("%-35s %s\n", "-vb, --verbose", "Log verbose (trace) output");
  printf("%-35s %s\n", "-lf, --logfile",
         "Write logs to a logfile (~/.local/state/vortex/logs/ or if available "
         "$XDG_STATE_HOME/vortex/logs)");
  printf("%-35s %s\n", "-q, --quiet", "Run in quiet mode (no logging)");
  printf("%-35s %s\n", "--ready-fd FD",
         "Write the Wayland socket name and a newline to FD (>= 3) when ready, "
         "then close it");
  printf("%-35s %s\n", "-vo, --virtual-outputs [val]",
         "Specify the number of virtual outputs (windows) in nested mode");
  printf("%-35s %s\n", "--output-scale [NAME=]SCALE",
         "Set output scale globally or for a named output (0.5 to 8)");
  printf("%-35s %s\n", "-expt, --exclude-protocol [val]",
         "Specifies optional protocols to exlcude. Valid options are: "
         "'linux-dmabuf', 'linux-dmabuf-explicit-sync");
  printf("%-35s %s", "-b, --backend [val]",
         "Specifies the sink backend of the compositor.");
  {
    printf(" Valid options for backends are: [ ");
    size_t n = 0;
    char **valid_backends = _scan_valid_backends(&n);

    for (size_t i = 0; i < n; i++)
      printf("'%s'%s ", valid_backends[i], i != n - 1 ? "," : "");
    printf("]\n");

    for (size_t i = 0; i < n; i++)
      free(valid_backends[i]);
    free(valid_backends);
  }

  printf("%-35s %s", "-r, --renderer[val]",
         "Specifies the rendering backend of the compositor.");
  printf(" Valid options for renderers are: [ ");
  {
    size_t n = 0;
    char **valid_renderers = _get_valid_renderers(&n);

    for (size_t i = 0; i < n; i++)
      printf("'%s'%s ", valid_renderers[i], i != n - 1 ? "," : "");
    printf("]\n");

    for (size_t i = 0; i < n; i++)
      free(valid_renderers[i]);
    free(valid_renderers);
  }

  printf("%-35s %s\n", "-bp, --backend-path [val]",
         "Specifies the path of the .so file to load as the compositor's sink "
         "backend");

  printf("\nEnvironment Variables (set to any value if you want to enable one "
         "of them): \n\n");
  printf("%-35s %s\n", "VT_DRM_NO_ATOMIC",
         "Force legacy DRM/KMS implementation (ignored when not running DRM "
         "backend)");
  printf("%-35s %s\n", "VT_DRM_NO_HARDWARE_CURSOR",
         "Force cursor compositing (ignored when not running DRM "
         "backend)");
  printf("%-35s %s\n", "VT_DRM_NO_DIRECT_SCANOUT",
         "Disable layer-plan caching, re-evaluating Liftoff each frame (worse "
         "performance, more realiable) (ignored when not running DRM backend)");
  exit(0);
}

static bool _vt_comp_notify_ready(struct vt_compositor_t *c, int fd) {
  const char  *name = c->wl.socket_name;
  size_t       len = strlen(name);
  struct iovec message[] = {
      {.iov_base = (void *)name, .iov_len = len},
      {.iov_base = "\n", .iov_len = 1},
  };

  /* the launcher might have exited while we were setting up the backend */
  struct sigaction ignore = {.sa_handler = SIG_IGN}, previous;

  if (sigaction(SIGPIPE, &ignore, &previous) < 0) {
    close(fd);
    return false;
  }

  ssize_t written;

  do {
    written = writev(fd, message, 2);
  } while (written < 0 && errno == EINTR);

  int error = errno;
  sigaction(SIGPIPE, &previous, NULL);
  close(fd);

  if (written != (ssize_t)(len + 1)) {
    VT_ERROR(c->log, "Failed to notify launcher on fd %d: %s", fd,
             written < 0 ? strerror(error) : "short write");
    return false;
  }

  return true;
}

void _vt_comp_wl_bind(struct wl_client *client, void *data, uint32_t version,
                      uint32_t id) {
  if (!client || !data)
    return;

  struct wl_resource *res =
      wl_resource_create(client, &wl_compositor_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &compositor_impl, data, NULL);
}

void _vt_comp_load_backend(struct vt_compositor_t *c, const char *backend_name,
                           const char *backend_path) {
  if (!c || !c->backend || !backend_name || !backend_name[0])
    return;

  if (_vt_comp_dl_handle) {
    VT_WARN(c->log,
            "Trying to reload backend during runtime, this is not supported.");
    return;
  }

  char path[PATH_MAX];
  int  path_len;

  if (backend_path) {
    path_len = snprintf(path, sizeof(path), "%s", backend_path);
  } else if (_vt_comp_build_backend(path, sizeof(path), backend_name)) {
    path_len = strlen(path);
  } else {
    path_len = snprintf(
        path, sizeof(path),
        VORTEX_PREFIX "/" VORTEX_BACKEND_DIR "/lib%s-backend.so", backend_name);
  }

  if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
    VT_ERROR(c->log, "Backend path is too long.");
    return;
  }

  _vt_comp_dl_handle = dlopen(path, RTLD_NOW);

  if (!_vt_comp_dl_handle) {
    const char *err = dlerror();
    log_fatal(c->log, "%s (%s)", path, err ? err : "unknown error");
    return;
  }

  char sym[64];
  int  sym_len =
      snprintf(sym, sizeof(sym), "backend_implement_%s", backend_name);

  if (sym_len < 0 || (size_t)sym_len >= sizeof(sym)) {
    dlclose(_vt_comp_dl_handle);
    _vt_comp_dl_handle = NULL;
    VT_ERROR(c->log, "Backend name is too long.");
    return;
  }
  // POSIX-sanctioned way to turn dlsym's void * into a function pointer
  backend_implement_func_t sym_ptr;
  *(void **)&sym_ptr = dlsym(_vt_comp_dl_handle, sym);

  if (!sym_ptr) {
    dlclose(_vt_comp_dl_handle);
    _vt_comp_dl_handle = NULL;
    log_fatal(c->log, "Backend %s does not export backend_implement_%s.", path,
              backend_name);
    return;
  }

  if (!sym_ptr(c)) {
    dlclose(_vt_comp_dl_handle);
    _vt_comp_dl_handle = NULL;
    memset(&c->backend->impl, 0, sizeof(c->backend->impl));
    log_fatal(c->log, "backend %s failed to initialize.", path);
    return;
  }
  VT_TRACE(c->log, "called implement function '%s' for backend '%s'", sym,
           backend_name);
}

void _vt_comp_wl_surface_create(struct wl_client   *client,
                                struct wl_resource *resource, uint32_t id) {
  struct vt_compositor_t *c =
      resource ? wl_resource_get_user_data(resource) : NULL;
  assert(c && c->scene);

  VT_TRACE(c->log,
           "Got wl_compositor.surface_create: Started managing surface.");

  struct vt_surface_t *surf = calloc(1, sizeof(*surf));

  if (!surf) {
    VT_WL_OUT_OF_MEMORY(c, client);
    return;
  }

  surf->comp = c;

  if (!vt_surface_init(surf)) {
    VT_ERROR(c->log,
             "wl_compositor.surface_create: Failed to initialize surface.");
    free(surf);
    return;
  }

  if (!vt_proto_wl_surface_init(surf, client, id,
                                wl_resource_get_version(resource))) {
    VT_ERROR(c->log, "wl_compositor.surface_create: Failed to create surface.");
    vt_surface_pending_state_fini(&surf->pending);
    vt_surface_applied_state_fini(&surf->applied);
    free(surf);
    return;
  }

  struct vt_scene_node_t *node = vt_scene_node_create(c, surf);

  if (!node) {
    VT_WL_OUT_OF_MEMORY(c, client);
    return;
  }

  vt_scene_node_add_child(c, c->scene->root, node);
}

void _vt_comp_wl_region_handle_resource_destroy(struct wl_resource *resource) {
  struct vt_region_t *r = resource ? wl_resource_get_user_data(resource) : NULL;

  if (!r)
    return;

  VT_TRACE(r->comp->log, "region.destroy_resoure: destroying region %p",
           (void *)r);
  pixman_region32_fini(&r->region);
  free(r);
}

void _vt_comp_wl_surface_create_region(struct wl_client   *client,
                                       struct wl_resource *resource,
                                       uint32_t            id) {
  struct vt_compositor_t *comp =
      resource ? wl_resource_get_user_data(resource) : NULL;

  if (!comp) {
    if (resource)
      wl_resource_post_error(
          resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
          "compositor resource missing compositor user data");
    return;
  }

  VT_TRACE(comp->log, "compositor.create_region: creating region...");

  struct vt_region_t *region = calloc(1, sizeof(*region));

  if (!region) {
    VT_WL_OUT_OF_MEMORY(comp, client);
    return;
  }

  pixman_region32_init(&region->region);
  region->comp = comp;

  struct wl_resource *res =
      wl_resource_create(client, &wl_region_interface, 1, id);

  if (!res) {
    pixman_region32_fini(&region->region);
    free(region);
    VT_WL_OUT_OF_MEMORY(comp, client);
    return;
  }

  wl_resource_set_implementation(res, &region_impl, region,
                                 _vt_comp_wl_region_handle_resource_destroy);

  VT_TRACE(comp->log, "compositor.create_region: created region %p",
           (void *)region);
}

void _vt_comp_wl_region_destroy(struct wl_client   *client,
                                struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

void _vt_comp_wl_region_add(struct wl_client   *client,
                            struct wl_resource *resource, int32_t x, int32_t y,
                            int32_t width, int32_t height) {
  (void)client;
  struct vt_region_t *r = resource ? wl_resource_get_user_data(resource) : NULL;

  if (!r)
    return;

  if (width <= 0 || height <= 0)
    return;
  pixman_region32_union_rect(&r->region, &r->region, x, y, width, height);
}

void _vt_comp_wl_region_subtract(struct wl_client   *client,
                                 struct wl_resource *resource, int32_t x,
                                 int32_t y, int32_t width, int32_t height) {
  (void)client;
  struct vt_region_t *r = resource ? wl_resource_get_user_data(resource) : NULL;

  if (!r)
    return;

  if (width <= 0 || height <= 0)
    return;
  pixman_region32_t rect;
  pixman_region32_init_rect(&rect, x, y, width, height);
  pixman_region32_subtract(&r->region, &r->region, &rect);
  pixman_region32_fini(&rect);
}

static void _vt_comp_schedule_output_commit(struct vt_compositor_t *comp,
                                            struct vt_output_t     *output) {
  VT_PROFILE_SCOPE();
  assert(output && comp);

  if (output->commit_source)
    return;

  output->commit_source =
      wl_event_loop_add_idle(comp->wl.evloop, _vt_comp_commit_handler, output);
}

bool _vt_comp_wl_init(struct vt_compositor_t *c) {
  if (!c)
    return false;

  if (!(c->wl.dsp = wl_display_create())) {
    VT_ERROR(c->log, "cannot create wayland display.");
    return false;
  }

  VT_TRACE(c->log, "Sucessfully created wayland display.");

  wl_list_init(&c->surfaces);
  wl_list_init(&c->surface_outputs_tracked);
  wl_list_init(&c->surface_outputs_dirty);

  if (!(c->wl.evloop = wl_display_get_event_loop(c->wl.dsp))) {
    VT_ERROR(c->log, "Cannot get wayland event loop.");
    goto error;
  }

#ifdef WL_COMPOSITOR_RELEASE_SINCE_VERSION
  const int compositor_version = 7;
#else
  const int compositor_version = 6;
#endif
  if (!wl_global_create(c->wl.dsp, &wl_compositor_interface, compositor_version,
                        c, _vt_comp_wl_bind)) {
    VT_ERROR(c->log, "Cannot create Wayland compositor global.");
    goto error;
  }

  if (!vt_proto_keyboard_shortcuts_inhibit_init(c)) {
    VT_ERROR(c->log,
             "Cannot initialize keyboard shortcuts inhibitor protocol.");
    goto error;
  }

  if (!vt_proto_idle_inhibit_init(c)) {
    VT_ERROR(c->log, "Cannot initialize idle inhibit protocol.");
    goto error;
  }

  if (!vt_proto_idle_notify_init(c)) {
    VT_ERROR(c->log, "Cannot initialize idle notification protocol.");
    goto error;
  }

  if (!vt_proto_cursor_shape_init(c)) {
    VT_ERROR(c->log, "Cannot initialize cursor shape protocol.");
    goto error;
  }

  if (!vt_proto_viewporter_init(c)) {
    VT_ERROR(c->log, "Cannot initialize viewporter protocol.");
    goto error;
  }

  if (!vt_proto_alpha_modifier_init(c)) {
    VT_ERROR(c->log, "Cannot initialize alpha modifier protocol.");
    goto error;
  }

  if (!vt_proto_single_pixel_buffer_init(c)) {
    VT_ERROR(c->log, "Cannot initialize single pixel buffer protocol.");
    goto error;
  }

  if (!vt_proto_fractional_scale_init(c)) {
    VT_ERROR(c->log, "Cannot initialize fractional scale protocol.");
    goto error;
  }

  if (!vt_proto_text_input_init(c)) {
    VT_ERROR(c->log, "Cannot initialize text input protocol.");
    goto error;
  }

  if (!vt_proto_wl_fixes_init(c)) {
    VT_ERROR(c->log, "Cannot initialize Wayland fixes protocol.");
    goto error;
  }

  if (!vt_proto_xdg_shell_init(c, 7)) {
    VT_ERROR(c->log, "Cannot initialize XDG shell protocol.");
    goto error;
  }

  if (!vt_proto_xdg_activation_init(c)) {
    VT_ERROR(c->log, "Cannot initialize XDG activation protocol.");
    goto error;
  }

  if (!vt_proto_xdg_toplevel_drag_init(c)) {
    VT_ERROR(c->log, "Cannot initialize XDG toplevel drag protocol.");
    goto error;
  }

  if (!vt_proto_xdg_dialog_init(c)) {
    VT_ERROR(c->log, "Cannot initialize XDG dialog protocol.");
    goto error;
  }

  if (!vt_proto_xdg_decoration_init(c)) {
    VT_ERROR(c->log, "Cannot initialize XDG decoration protocol.");
    goto error;
  }

  if (!vt_proto_xdg_foreign_init(c)) {
    VT_ERROR(c->log, "Cannot initialize XDG foreign protocol.");
    goto error;
  }

  if (!vt_proto_security_context_init(c)) {
    VT_ERROR(c->log, "Cannot initialize security context protocol.");
    goto error;
  }

  if (!vt_proto_foreign_toplevel_list_init(c)) {
    VT_ERROR(c->log, "Cannot initialize foreign toplevel list protocol.");
    goto error;
  }

  if (!vt_proto_xdg_output_init(c)) {
    VT_ERROR(c->log, "Cannot initialize XDG output protocol.");
    goto error;
  }

  if (!vt_proto_primary_selection_init(c)) {
    VT_ERROR(c->log, "Cannot initialize primary selection protocol.");
    goto error;
  }

  if (!vt_proto_data_control_init(c)) {
    VT_ERROR(c->log, "Cannot initialize data control protocol.");
    goto error;
  }

  if (!vt_proto_wl_data_device_init(c)) {
    VT_ERROR(c->log, "Cannot initialize Wayland data device protocol.");
    goto error;
  }

  if (!vt_proto_wl_subcompositor_init(c)) {
    VT_ERROR(c->log, "Cannot initialize Wayland subcompositor protocol.");
    goto error;
  }

  if (!vt_proto_vt_keybinds_init(c)) {
    VT_ERROR(c->log, "Cannot initialize Vortex keybindings protocol.");
    goto error;
  }

  if (!vt_proto_vt_window_list_init(c)) {
    VT_ERROR(c->log, "Cannot initialize Vortex window list protocol.");
    goto error;
  }

  if (!vt_proto_vt_shell_init(c)) {
    VT_ERROR(c->log, "Cannot initialize Vortex shell protocol.");
    goto error;
  }

  if (!vt_proto_vt_background_init(c)) {
    VT_ERROR(c->log, "Cannot initialize Vortex background prtocol.");
    goto error;
  }

  const char *socket_name = wl_display_add_socket_auto(c->wl.dsp);
  c->wl.socket_name = socket_name;

  if (!socket_name) {
    VT_ERROR(
        c->log,
        "Failed to create Wayland socket: no clients will be able to connect.");
    goto error;
  } else {
    VT_TRACE(c->log, "Wayland display ready on socket '%s'.", socket_name);
  }

  return true;

error:
  wl_display_destroy(c->wl.dsp);
  c->wl.dsp = NULL;
  c->wl.evloop = NULL;
  return false;
}

static struct vt_compositor_t *vt_global_compositor;

static void _sig_handler(int sig) {
  void  *trace[32];
  size_t n = backtrace(trace, 32);
  fprintf(stderr, "\n[vortex] Caught signal %d (%s)\n", sig, strsignal(sig));

  FILE *f = vt_global_compositor && vt_global_compositor->log.stream
                ? vt_global_compositor->log.stream
                : stderr;
  fprintf(f, "\n[vortex] ===== Fatal signal %d (%s) =====\n", sig,
          strsignal(sig));
  fflush(f);
  backtrace_symbols_fd(trace, n, fileno(f));

  signal(sig, SIG_DFL);
  raise(sig);
}

static void _handle_output_changed_backend(struct vt_backend_t *backend,
                                           struct vt_output_t  *output) {
  if (!backend || !backend->comp || !backend->comp->scene)
    return;

  output->scene_cache_valid = false;
  vt_proto_wl_output_update(output);
  vt_proto_vt_shell_output_changed(output, false);
  vt_proto_surface_outputs_layout_changed(backend->comp);
  vt_proto_xdg_shell_output_changed(backend->comp, output, false);
  vt_proto_session_lock_output_changed(output, false);

  if (!vt_output_resize_background(output))
    VT_ERROR(backend->comp->log, "Failed to resize output background buffer.");

  if (output->background.owner)
    vt_background_v2_send_configure(output->background.owner->resource,
                                    output->logical_width,
                                    output->logical_height);

  if (backend->comp->scene->root) {
    uint32_t            root_w = 0, root_h = 0;
    struct vt_output_t *output;

    wl_list_for_each(output, &backend->comp->outputs, link_global) {
      root_w += output->logical_width;
      root_h += output->logical_height;
    }

    backend->comp->scene->root->rect_w = root_w;
    backend->comp->scene->root->rect_h = root_h;
    vt_scene_node_update_global_bounds(backend->comp->scene->root);
  }

  /* An output can shrink beneath the pointer while the mouse is stationary. */
  if (backend->comp->seat)
    vt_seat_refresh_cursor_outputs(backend->comp->seat);
}

bool vt_comp_init(struct vt_compositor_t *c, int argc, char **argv) {
  if (!c)
    return false;

  vt_util_arena_init(&c->arena, 1024 * 1024 * 2);
  vt_util_arena_init(&c->frame_arena, 1024 * 1024 * 2);

  wl_list_init(&c->outputs);
  wl_list_init(&c->output_scale_configs);
  c->default_output_scale = 120;

  c->log.stream = stdout;
  c->log.verbose = false;
  c->log.quiet = false;

  c->backend = VT_ALLOC(c, sizeof(*c->backend));

  if (!c->backend)
    return false;
  memset(c->backend, 0, sizeof(*c->backend));
  c->backend->comp = c;

  c->session = VT_ALLOC(c, sizeof(*c->session));

  if (!c->session)
    return false;
  memset(c->session, 0, sizeof(*c->session));
  c->session->comp = c;

  c->renderer = VT_ALLOC(c, sizeof(*c->renderer));

  if (!c->renderer)
    return false;
  memset(c->renderer, 0, sizeof(*c->renderer));
  c->renderer->comp = c;

  wl_list_init(&c->renderer->buffer_attachments);

  c->input_backend = VT_ALLOC(c, sizeof(*c->input_backend));

  if (!c->input_backend)
    return false;
  memset(c->input_backend, 0, sizeof(*c->input_backend));
  c->input_backend->comp = c;

  c->seat = VT_ALLOC(c, sizeof(*c->seat));

  if (!c->seat)
    return false;
  memset(c->seat, 0, sizeof(*c->seat));
  c->seat->comp = c;

  c->have_proto_dmabuf = true;
  c->have_proto_dmabuf_explicit_sync = true;

  struct vt_cli_flag_vals_t flag_vals = {0};

  if (!_vt_comp_handle_cmd_flags(c, argc, argv, &flag_vals)) {
    exit(1);
  }

  vt_renderer_implement(c->renderer, flag_vals.selected_renderer);

  if (!flag_vals.backend_str) {
    if (getenv("WAYLAND_DISPLAY"))
      flag_vals.backend_str = "wl";
    else if (getenv("DISPLAY"))
      flag_vals.backend_str = "x11";
    else
      flag_vals.backend_str = "drm";
  }

  if ((strcmp(flag_vals.backend_str, "wl") == 0 ||
       strcmp(flag_vals.backend_str, "x11") == 0) &&
      !c->n_virtual_outputs)
    c->n_virtual_outputs = 1;

#if VT_REALTIME
  /* Never load a user-selected module with the installed server's privileges.
   */
  if (c->_cmd_line_backend_path && getauxval(AT_SECURE)) {
    struct __user_cap_header_struct header = {.version =
                                                  _LINUX_CAPABILITY_VERSION_3};
    struct __user_cap_data_struct   caps[_LINUX_CAPABILITY_U32S_3] = {0};

    if (syscall(SYS_capset, &header, caps) < 0) {
      VT_ERROR(c->log,
               "Could not drop capabilities before loading custom backend: %s",
               strerror(errno));
      return false;
    }
  }
#endif
  _vt_comp_load_backend(c, flag_vals.backend_str, c->_cmd_line_backend_path);

  if (!c->backend->impl.init) {
    VT_ERROR(c->log, "Compositor backend does not provide an init function.");
    return false;
  }

  c->backend->on_output_change = _handle_output_changed_backend;

  if (!_vt_comp_wl_init(c)) {
    VT_ERROR(c->log, "Failed to initialize wayland state.");
    return false;
  }

  // Initialize session
  if (c->backend->platform == VT_BACKEND_DRM_GBM) {
    if (c->session->impl.init && !c->session->impl.init(c->session)) {
      VT_ERROR(c->log, "Failed to initialize session.");
      return false;
    }
  }

  // Initialize backend
  if (!c->backend->impl.init(c->backend)) {
    VT_ERROR(c->log, "Failed to initialize compositor backend.");
    return false;
  }

  enum vt_input_backend_platform_t input_backend = VT_INPUT_UNKNOWN;

  switch (c->backend->platform) {
  case VT_BACKEND_DRM_GBM:
    input_backend = VT_INPUT_LIBINPUT;
    break;
  case VT_BACKEND_WAYLAND:
    input_backend = VT_INPUT_WAYLAND;
    break;
  case VT_BACKEND_X11:
    input_backend = VT_INPUT_X11;
    break;
  case VT_BACKEND_SURFACELESS:
    // headless: no input devices to drive
    break;
  }
  vt_input_implement(c->input_backend, input_backend);

  if (c->input_backend->impl.init) {
    if (!c->input_backend->impl.init(c->input_backend,
                                     c->session->native_handle)) {
      VT_ERROR(c->log, "Failed to initialize input backend.");
      return false;
    }
  }

  if (c->backend->platform == VT_BACKEND_DRM_GBM &&
      (!vt_proto_relative_pointer_init(c) ||
       !vt_proto_pointer_constraints_init(c) ||
       !vt_proto_pointer_warp_init(c) || !vt_proto_pointer_gestures_init(c))) {
    VT_ERROR(c->log, "Cannot initialize native pointer protocols.");
    return false;
  }

  if (c->backend->platform == VT_BACKEND_DRM_GBM &&
      (!vt_proto_presentation_init(c) || !vt_proto_commit_timing_init(c) ||
       !vt_proto_fifo_init(c) || !vt_proto_tearing_control_init(c) ||
       !vt_proto_session_lock_init(c) || !vt_proto_content_type_init(c))) {
    VT_ERROR(c->log, "Cannot initialize presentation timing protocol.");
    return false;
  }

  if (!vt_seat_init(c->seat)) {
    VT_ERROR(c->log, "Failed to initialize Wayland seat and default cursor.");
    return false;
  }

  VT_TRACE(c->log, "Initialized wayland seat.");

  uint32_t            root_w = 0, root_h = 0;
  struct vt_output_t *output;

  wl_list_for_each(output, &c->outputs, link_global) {
    vt_comp_schedule_repaint(c, output);
    root_w += output->logical_width;
    root_h += output->logical_height;
  }

  struct vt_scene_node_t *root_node =
      vt_scene_node_create_rect(c, 0, 0, root_w, root_h, 0x181818);

  if (!root_node) {
    VT_ERROR(c->log, "Failed to create root scene node.");
    return false;
  }

  root_node->type = VT_SCENE_NODE_ROOT;

  c->scene = vt_scene_create(c->renderer, root_node);

  if (!c->scene) {
    VT_ERROR(c->log, "Failed to create scene.");
    return false;
  }

  vt_window_manager_init(&c->wm, c);

  if (!c->have_proto_dmabuf) {
    VT_WARN(c->log, "Running vortex without support for linux-dmabuf protocol");
  }

  if (!c->have_proto_dmabuf_explicit_sync) {
    VT_WARN(c->log, "Running vortex without support for "
                    "linux-dmabuf-explicit-sync protocol");
  }

  vt_global_compositor = c;
  signal(SIGSEGV, _sig_handler);
  signal(SIGABRT, _sig_handler);
  signal(SIGFPE, _sig_handler);
  signal(SIGILL, _sig_handler);
  signal(SIGBUS, _sig_handler);

  if (flag_vals.ready_fd >= 0 &&
      !_vt_comp_notify_ready(c, flag_vals.ready_fd)) {
    vt_comp_terminate(c);
    return false;
  }

  return true;
}

static int _vt_comp_handle_quit_signal(int sig, void *data) {
  struct vt_compositor_t *c = data;
  VT_TRACE(c->log, "Caught signal %d (%s), shutting down.", sig,
           strsignal(sig));
  c->running = false;
  return 0;
}

void vt_comp_run(struct vt_compositor_t *c) {
  if (!c || !c->wl.evloop || !c->wl.dsp)
    return;

  // leave through vt_comp_terminate so the socket and lock get removed
  struct wl_event_source *sig_term = wl_event_loop_add_signal(
      c->wl.evloop, SIGTERM, _vt_comp_handle_quit_signal, c);
  struct wl_event_source *sig_int = wl_event_loop_add_signal(
      c->wl.evloop, SIGINT, _vt_comp_handle_quit_signal, c);

  c->running = true;
  VT_TRACE(c->log, "Entering main event loop...");

  while (c->running) {
    vt_util_arena_reset(&c->frame_arena);

    /* drain this dispatch's logs before we go to sleep */
    if (!c->log.quiet) {
      fflush(stdout);

      if (c->log.stream != stdout)
        fflush(c->log.stream);
    }

    if (wl_event_loop_dispatch(c->wl.evloop, -1) < 0) {
      c->running = false;
      break;
    }
    wl_display_flush_clients(c->wl.dsp);
  }

  if (sig_term)
    wl_event_source_remove(sig_term);

  if (sig_int)
    wl_event_source_remove(sig_int);
}

bool vt_comp_terminate(struct vt_compositor_t *c) {
  if (!c)
    return false;

  VT_TRACE(c->log, "Shutting down...");
  c->running = false;

  // Client and cursor buffers still need the renderer and backend devices.
  if (c->wl.dsp)
    wl_display_destroy_clients(c->wl.dsp);

  vt_window_manager_finish(&c->wm);

  if (c->seat)
    vt_seat_terminate(c->seat);

  if (c->input_backend && c->input_backend->impl.terminate)
    c->input_backend->impl.terminate(c->input_backend);

  bool success = true;

  if (c->backend && c->backend->impl.terminate &&
      !c->backend->impl.terminate(c->backend)) {
    VT_ERROR(c->log, "Failed to terminate backend");
    success = false;
  }

  if (c->session && c->session->impl.terminate) {
    c->session->impl.terminate(c->session);
  }

  // Shut down wayland
  if (c->wl.dsp) {
    wl_display_destroy(c->wl.dsp);
    c->wl.evloop = NULL;
    c->wl.dsp = NULL;
  }

  // Clean up log
  VT_TRACE(c->log, "Shutdown complete.");

  if (c->log.stream && c->log.stream != stdout && c->log.stream != stderr) {
    fclose(c->log.stream);
    c->log.stream = NULL;
  }

  vt_util_arena_destroy(&c->arena);
  vt_util_arena_destroy(&c->frame_arena);

  if (_vt_comp_dl_handle) {
    dlclose(_vt_comp_dl_handle);
    _vt_comp_dl_handle = NULL;
  }

  vt_global_compositor = NULL;
  return success;
}

void vt_comp_schedule_repaint(struct vt_compositor_t *c,
                              struct vt_output_t     *output) {
  VT_PROFILE_SCOPE();

  if (!c || !output || !c->backend || !c->wl.evloop)
    return;

  // clients keep committing while switched away, resume repaints everything
  if (c->suspended) {
    VT_TRACE(c->log, "Dropping repaint request while suspended.");
    return;
  }

  bool old = output->needs_repaint;

  output->needs_repaint = true;
  _vt_comp_schedule_output_commit(c, output);

  if (output->needs_repaint != old)
    VT_TRACE(c->log, "Scheduling repaint on output %p.", (void *)output);
}

void vt_comp_schedule_cursor_commit(struct vt_compositor_t *c,
                                    struct vt_output_t     *output) {
  VT_PROFILE_SCOPE();

  if (!c || !output || !c->backend || !c->wl.evloop)
    return;

  bool old = output->cursor_dirty;

  output->cursor_dirty = true;
  _vt_comp_schedule_output_commit(c, output);

  if (output->cursor_dirty != old)
    VT_TRACE(c->log, "Scheduling cursor commit on output %p.", (void *)output);
}

bool vt_comp_repaint_scene(struct vt_compositor_t *c,
                           struct vt_output_t     *output) {
  VT_PROFILE_SCOPE();

  if (!c || !output || !c->backend || !c->renderer || !c->scene)
    return false;

  return vt_scene_render(c->scene, output);
}
