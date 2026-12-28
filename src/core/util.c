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

#include "src/core/profiling.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../core/core_types.h"
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define _SUBSYS_NAME "UTIL"

// ===================================================
// =================== PUBLIC API ====================
// ===================================================
uint64_t vt_util_get_time_msec(void) {
  VT_PROFILE_SCOPE();
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

bool vt_util_random_token(char name[VT_RANDOM_TOKEN_SIZE]) {
  uint8_t bytes[(VT_RANDOM_TOKEN_SIZE / 2)];
  ssize_t n;

  do {
    n = getrandom(bytes, sizeof(bytes), 0);
  } while (n < 0 && errno == EINTR);

  if (n != (ssize_t)sizeof(bytes))
    return false;

  const char alphabet[] = "0123456789abcdef";

  for (size_t i = 0; i < sizeof(bytes); i++) {
    name[2 * i] = alphabet[bytes[i] >> 4];
    name[2 * i + 1] = alphabet[bytes[i] & 15];
  }

  name[sizeof(bytes) * 2] = '\0';
  return true;
}

void vt_util_arena_init(struct vt_arena_t *a, size_t capacity) {
  a->base = (uint8_t *)malloc(capacity);
  a->offset = 0;
  a->capacity = capacity;
}

void *vt_util_alloc(struct vt_arena_t *a, size_t size) {
  VT_PROFILE_SCOPE();
  size = (size + 7u) & ~7u;

  if (a->offset + size > a->capacity) {
    fprintf(stderr, "[vortex]: warning: arena violated.\n");
    a->capacity += size;
    a->base = realloc(a->base, a->capacity);
  }
  void *ptr = a->base + a->offset;
  a->offset += size;
  memset(ptr, 0, size);
  return ptr;
}

void vt_util_arena_reset(struct vt_arena_t *a) {
  VT_PROFILE_SCOPE();
  a->offset = 0;
}

void vt_util_arena_destroy(struct vt_arena_t *a) {
  free(a->base);
  a->base = NULL;
  a->capacity = a->offset = 0;
}

char *vt_util_log_get_filepath() {
  static char path[PATH_MAX];
  char       *state_home = getenv("XDG_STATE_HOME");
  const char *home = getenv("HOME");
  time_t      now = time(NULL);
  struct tm   t;
  pid_t       pid = getpid();

  // Use XDG_STATE_HOME if set, otherwise fallback to ~/.local/state
  if (!state_home && home) {
    snprintf(path, sizeof(path), "%s/.local/state", home);
    state_home = path;
  }

  if (!state_home)
    return NULL;

  // a truncated path would create and log into the wrong directory
  char log_dir[PATH_MAX];
  int  n =
      snprintf(log_dir, sizeof(log_dir), "%s/%s/logs", state_home, _BRAND_NAME);

  if (n < 0 || (size_t)n >= sizeof(log_dir))
    return NULL;

  // create directories if they don't exist
  mkdir(state_home, 0755);
  // shorter than log_dir, so it cannot truncate
  char app_dir[PATH_MAX];

  if (snprintf(app_dir, sizeof(app_dir), "%s/%s", state_home, _BRAND_NAME) < 0)
    return NULL;
  mkdir(app_dir, 0755);
  mkdir(log_dir, 0755);

  localtime_r(&now, &t);
  char timestamp[32];
  strftime(timestamp, sizeof(timestamp), "%Y-%m-%d-%H%M", &t);

  // scheme: <log_dir>/<appname>-<timestamp>-<pid>.log
  static char logfile[PATH_MAX];
  n = snprintf(logfile, sizeof(logfile), "%s/%s-%s-%d.log", log_dir,
               _BRAND_NAME, timestamp, pid);

  if (n < 0 || (size_t)n >= sizeof(logfile))
    return NULL;

  return logfile;
}

void vt_util_logv(FILE *stream, log_level_t level, const char *subsystem,
                  const char *func, const char *file, int line, const char *fmt,
                  va_list args) {
  static const char *const names[] = {"TRACE", "INFO", "WARNING", "ERROR",
                                      "FATAL"};
  static const char *const colors[] = {"\033[1;32m", "\033[1;36m", "\033[1;33m",
                                       "\033[1;31m", "\033[38;5;88m"};
  static _Thread_local time_t second;
  static _Thread_local char   stamp[9];
  char                        local[1024], *body = local;
  va_list                     copy;
  va_copy(copy, args);
  int length = vsnprintf(local, sizeof(local), fmt, copy);
  va_end(copy);

  if (length < 0)
    return;

  if ((size_t)length >= sizeof(local)) {
    length = vasprintf(&body, fmt, args);
    if (length < 0)
      return;
  }

  time_t now = time(NULL);
  if (now != second || !stamp[0]) {
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof(stamp), "%H:%M:%S", &tm);
    second = now;
  }

  FILE *console = level >= VT_LL_ERR ? stderr : stdout;
  FILE *mirror = stream != stdout && stream != stderr && level != VT_LL_INFO
                     ? console
                     : NULL;

  if (level >= VT_LL_ERR)
    fflush(stdout);

  if (stream == stdout)
    stream = console;

  for (FILE *out = stream; out; out = mirror, mirror = NULL) {
    flockfile(out);

    if (out == stdout || out == stderr)
      fprintf(out,
              "[" _BRAND_NAME
              "]: %s\033[1m%s\033[0m: \033[1m\033[1;34m%s\033[0m: ",
              colors[level], names[level], stamp);
    else
      fprintf(out, "[" _BRAND_NAME "]: %s: %s: ", names[level], stamp);

    fprintf(out, "%s: ", subsystem);

    if (func && level != VT_LL_INFO) {
      if (level == VT_LL_TRACE)
        fprintf(out, "%s: ", func);
      else
        fprintf(out, "%s (%s:%d): ", func, file, line);
    }

    fwrite_unlocked(body, 1, length, out);
    putc_unlocked('\n', out);

    if (level >= VT_LL_WARN)
      fflush(out);

    funlockfile(out);
  }

  if (body != local)
    free(body);
}

void vt_util_log(FILE *stream, log_level_t level, const char *subsystem,
                 const char *func, const char *file, int line, const char *fmt,
                 ...) {
  va_list args;
  va_start(args, fmt);
  vt_util_logv(stream, level, subsystem, func, file, line, fmt, args);
  va_end(args);
}

// handle_noop + vt_util_emit_signal =>
// https://github.com/swaywm/wlroots/blob/master/util/signal.c#L7
static void handle_noop(struct wl_listener *listener, void *data) {
  (void)listener;
  (void)data;
}
void vt_util_emit_signal(struct wl_signal *signal, void *data) {
  VT_PROFILE_SCOPE();

  struct wl_listener cursor;
  struct wl_listener end;

  /* Add two special markers: one cursor and one end marker. This way, we know
   * that we've already called listeners on the left of the cursor and that we
   * don't want to call listeners on the right of the end marker. The 'it'
   * function can remove any element it wants from the list without troubles.
   * wl_list_for_each_safe tries to be safe but it fails: it works fine
   * if the current item is removed, but not if the next one is. */
  wl_list_insert(&signal->listener_list, &cursor.link);
  cursor.notify = handle_noop;
  wl_list_insert(signal->listener_list.prev, &end.link);
  end.notify = handle_noop;

  while (cursor.link.next != &end.link) {
    struct wl_list     *pos = cursor.link.next;
    struct wl_listener *l = wl_container_of(pos, l, link);

    wl_list_remove(&cursor.link);
    wl_list_insert(pos, &cursor.link);

    l->notify(l, data);
  }

  wl_list_remove(&cursor.link);
  wl_list_remove(&end.link);
}

int vt_util_allocate_shm_file(struct vt_compositor_t *comp, size_t size) {
  VT_PROFILE_SCOPE();
  int fd;

  if ((fd = memfd_create("vortex-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING)) < 0) {
    VT_ERROR(comp->log, "memfd_create() failed: %s", strerror(errno));
    return -1;
  }

  if (ftruncate(fd, size) < 0) {
    VT_ERROR(comp->log, "ftruncate() failed: %s", strerror(errno));
    close(fd);
    return -1;
  }
  return fd;
}

bool vt_util_allocate_shm_rwro_pair(struct vt_compositor_t *comp, size_t size,
                                    int *rw_fd, int *ro_fd) {
  VT_PROFILE_SCOPE();
  *rw_fd = -1;
  *ro_fd = -1;

  *rw_fd = vt_util_allocate_shm_file(comp, size);

  if (*rw_fd < 0) {
    VT_ERROR(comp->log, "failed to allocate read-write shm file.");
    return false;
  }

  *ro_fd = dup(*rw_fd);

  if (*ro_fd < 0) {
    perror("dup failed");
    close(*rw_fd);
    return false;
  }

  return true;
}

#define fourcc_code(a, b, c, d)                                                \
  ((__u32)(a) | ((__u32)(b) << 8) | ((__u32)(c) << 16) | ((__u32)(d) << 24))

#define DRM_FORMAT_XRGB8888                                                    \
  fourcc_code('X', 'R', '2', '4') /* [31:0] x:R:G:B 8:8:8:8 little endian */
#define DRM_FORMAT_ARGB8888                                                    \
  fourcc_code('A', 'R', '2', '4') /* [31:0] A:R:G:B 8:8:8:8 little endian */

uint32_t vt_util_convert_wl_shm_format_to_drm(enum wl_shm_format fmt) {
  VT_PROFILE_SCOPE();

  switch (fmt) {
  case WL_SHM_FORMAT_XRGB8888:
    return DRM_FORMAT_XRGB8888;
  case WL_SHM_FORMAT_ARGB8888:
    return DRM_FORMAT_ARGB8888;
  default:
    return (uint32_t)fmt;
  }
}

enum wl_shm_format vt_util_convert_drm_format_to_wl_shm(uint32_t fmt) {
  VT_PROFILE_SCOPE();

  switch (fmt) {
  case DRM_FORMAT_XRGB8888:
    return WL_SHM_FORMAT_XRGB8888;
  case DRM_FORMAT_ARGB8888:
    return WL_SHM_FORMAT_ARGB8888;
  default:
    return (enum wl_shm_format)fmt;
  }
}
bool vt_util_box_intersects_output(const struct vt_box_t    *box,
                                   const struct vt_output_t *output) {
  VT_PROFILE_SCOPE();
  return box->x + (int32_t)box->width > output->x &&
         box->x < output->x + (int32_t)output->logical_width &&
         box->y + (int32_t)box->height > output->y &&
         box->y < output->y + (int32_t)output->logical_height;
}
struct vt_box_t vt_util_transform_box(struct vt_box_t box, uint32_t transform,
                                      int32_t width, int32_t height) {
  VT_PROFILE_SCOPE();
  struct vt_box_t out = box;

  switch (transform & 3) {
  case WL_OUTPUT_TRANSFORM_NORMAL:
    out = box;
    break;
  case WL_OUTPUT_TRANSFORM_90:
    out = (struct vt_box_t){height - box.y - box.height, box.x, box.height,
                            box.width};
    break;
  case WL_OUTPUT_TRANSFORM_180:
    out.x = width - box.x - box.width;
    out.y = height - box.y - box.height;
    break;
  case WL_OUTPUT_TRANSFORM_270:
    out = (struct vt_box_t){box.y, width - box.x - box.width, box.height,
                            box.width};
    break;
  }

  if (transform & WL_OUTPUT_TRANSFORM_FLIPPED)
    out.x = ((transform & 1) ? height : width) - out.x - out.width;
  return out;
}
