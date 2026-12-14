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

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#define _BRAND_NAME "vortex"
#define _VERSION    "alpha 0.1"

#define VT_TRACE(logstate, ...)                                                \
  if (!(logstate).quiet) {                                                     \
    if ((logstate).verbose) {                                                  \
      do {                                                                     \
        vt_util_log_header((logstate).stream, VT_LL_TRACE);                    \
        fprintf((logstate).stream, "%s: %s: ", _SUBSYS_NAME, __func__);        \
        fprintf((logstate).stream, __VA_ARGS__);                               \
        fprintf((logstate).stream, "\n");                                      \
        if ((logstate).stream != stdout && (logstate).stream != stderr &&      \
            !(logstate).quiet) {                                               \
          vt_util_log_header(stdout, VT_LL_TRACE);                             \
          fprintf(stdout, "%s: %s: ", _SUBSYS_NAME, __func__);                 \
          fprintf(stdout, __VA_ARGS__);                                        \
          fprintf(stdout, "\n");                                               \
        }                                                                      \
      } while (0);                                                             \
    }                                                                          \
  }

// shown without --verbose, for summaries rather than problems
#define VT_INFO(logstate, ...)                                                 \
  if (!(logstate).quiet) {                                                     \
    do {                                                                       \
      vt_util_log_header((logstate).stream, VT_LL_INFO);                       \
      fprintf((logstate).stream, "%s: ", _SUBSYS_NAME);                        \
      fprintf((logstate).stream, __VA_ARGS__);                                 \
      fprintf((logstate).stream, "\n");                                        \
    } while (0);                                                               \
  }

#define VT_WARN(logstate, ...)                                                 \
  if (!(logstate).quiet) {                                                     \
    do {                                                                       \
      vt_util_log_header((logstate).stream, VT_LL_WARN);                       \
      fprintf((logstate).stream, "%s: %s (%s:%d): ", _SUBSYS_NAME, __func__,   \
              __FILE__, __LINE__);                                             \
      fprintf((logstate).stream, __VA_ARGS__);                                 \
      fprintf((logstate).stream, "\n");                                        \
      if ((logstate).stream != stdout && (logstate).stream != stderr &&        \
          !(logstate).quiet) {                                                 \
        vt_util_log_header(stdout, VT_LL_WARN);                                \
        fprintf(stdout, "%s: %s (%s:%d): ", _SUBSYS_NAME, __func__, __FILE__,  \
                __LINE__);                                                     \
        fprintf(stdout, __VA_ARGS__);                                          \
        fprintf(stdout, "\n");                                                 \
      }                                                                        \
    } while (0);                                                               \
  }

#define VT_ERROR(logstate, ...)                                                \
  if (!(logstate).quiet) {                                                     \
    do {                                                                       \
      FILE *_stream =                                                          \
          ((logstate).stream == stdout) ? stderr : (logstate).stream;          \
      vt_util_log_header(_stream, VT_LL_ERR);                                  \
      fprintf(_stream, "%s: %s (%s:%d): ", _SUBSYS_NAME, __func__, __FILE__,   \
              __LINE__);                                                       \
      fprintf(_stream, __VA_ARGS__);                                           \
      fprintf(_stream, "\n");                                                  \
      if ((logstate).stream != stdout && (logstate).stream != stderr &&        \
          !(logstate).quiet) {                                                 \
        vt_util_log_header(stderr, VT_LL_ERR);                                 \
        fprintf(stderr, "%s: %s (%s:%d): ", _SUBSYS_NAME, __func__, __FILE__,  \
                __LINE__);                                                     \
        fprintf(stderr, __VA_ARGS__);                                          \
        fprintf(stderr, "\n");                                                 \
      }                                                                        \
    } while (0);                                                               \
  }

#define VT_ERROR_HEADLESS(...)                                                 \
  do {                                                                         \
    FILE *_stream = stderr;                                                    \
    vt_util_log_header(_stream, VT_LL_ERR);                                    \
    fprintf(_stream, "%s: %s (%s:%d): ", _SUBSYS_NAME, __func__, __FILE__,     \
            __LINE__);                                                         \
    fprintf(_stream, __VA_ARGS__);                                             \
    fprintf(_stream, "\n");                                                    \
  } while (0);

#define log_fatal(logstate, ...)                                               \
  if (!(logstate).quiet) {                                                     \
    do {                                                                       \
      FILE *_stream =                                                          \
          ((logstate).stream == stdout) ? stderr : (logstate).stream;          \
      vt_util_log_header(_stream, VT_LL_FATAL);                                \
      fprintf(_stream, "%s: %s (%s:%d): ", _SUBSYS_NAME, __func__, __FILE__,   \
              __LINE__);                                                       \
      fprintf(_stream, __VA_ARGS__);                                           \
      fprintf(_stream, "\n");                                                  \
      if ((logstate).stream != stdout && (logstate).stream != stderr &&        \
          !(logstate).quiet) {                                                 \
        vt_util_log_header(stderr, VT_LL_FATAL);                               \
        fprintf(stderr, "%s: %s (%s:%d): ", _SUBSYS_NAME, __func__, __FILE__,  \
                __LINE__);                                                     \
        fprintf(stderr, __VA_ARGS__);                                          \
        fprintf(stderr, "\n");                                                 \
      }                                                                        \
      exit(1);                                                                 \
    } while (0);                                                               \
  }

#define VT_PARAM_CHECK_FAIL(comp)                                              \
  do {                                                                         \
    VT_ERROR((comp)->log, "Did not pass parameter check.");                    \
    assert(false);                                                             \
  } while (0);

#define VT_PARAM_CHECK_FAIL_HEADLESS()                                         \
  do {                                                                         \
    VT_ERROR_HEADLESS("Did not pass parameter check.");                        \
    assert(false);                                                             \
  } while (0);

#define VT_WL_OUT_OF_MEMORY(comp, client)                                      \
  do {                                                                         \
    VT_ERROR((comp)->log, "Out of memory.");                                   \
    wl_client_post_no_memory((client));                                        \
  } while (0)

#define VT_MAX(a, b) ((a) > (b) ? (a) : (b))
#define VT_MIN(a, b) ((a) < (b) ? (a) : (b))

typedef enum {
  VT_LL_TRACE = 0,
  VT_LL_INFO,
  VT_LL_WARN,
  VT_LL_ERR,
  VT_LL_FATAL,
  VT_LL_COUNT
} log_level_t;

void vt_util_log_header(FILE *stream, log_level_t lvl);

char *vt_util_log_get_filepath();

struct vt_arena_t {
  uint8_t *base;
  size_t   offset;
  size_t   capacity;
};

struct vt_box_t {
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;
};

/* Transform a box within a width x height coordinate space. */
struct vt_box_t vt_util_transform_box(struct vt_box_t box, uint32_t transform,
                                      int32_t width, int32_t height);

uint64_t vt_util_get_time_msec(void);

#define VT_RANDOM_TOKEN_SIZE 33
bool vt_util_random_token(char name[VT_RANDOM_TOKEN_SIZE]);

void vt_util_arena_init(struct vt_arena_t *a, size_t capacity);

void *vt_util_alloc(struct vt_arena_t *a, size_t size);

void vt_util_arena_reset(struct vt_arena_t *a);

void vt_util_arena_destroy(struct vt_arena_t *a);

void vt_util_emit_signal(struct wl_signal *signal, void *data);

struct vt_compositor_t;
struct vt_output_t;

int vt_util_allocate_shm_file(struct vt_compositor_t *comp, size_t size);

bool vt_util_allocate_shm_rwro_pair(struct vt_compositor_t *comp, size_t size,
                                    int *rw_fd, int *ro_fd);

uint32_t vt_util_convert_wl_shm_format_to_drm(enum wl_shm_format fmt);

enum wl_shm_format vt_util_convert_drm_format_to_wl_shm(uint32_t fmt);

bool vt_util_box_intersects_output(const struct vt_box_t    *box,
                                   const struct vt_output_t *output);
