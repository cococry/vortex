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

#include "liftoff_log.h"
#include "core/core_types.h"

static struct log_state_t *_liftoff_log_state = NULL;

void drm_liftoff_log_init(struct vt_backend_t *backend) {
  _liftoff_log_state = &backend->comp->log;

  liftoff_log_set_handler(drm_liftoff_log_handler);

  if (backend->comp->log.quiet)
    liftoff_log_set_priority(LIFTOFF_SILENT);
  else if (backend->comp->log.verbose)
    liftoff_log_set_priority(LIFTOFF_DEBUG);
  else
    liftoff_log_set_priority(LIFTOFF_ERROR);
}

void drm_liftoff_log_handler(enum liftoff_log_priority priority,
                             const char *fmt, va_list args) {
  struct log_state_t *log = _liftoff_log_state;

  if (!log || log->quiet)
    return;

  log_level_t level;

  switch (priority) {
  case LIFTOFF_DEBUG:
    if (!log->verbose)
      return;

    level = VT_LL_TRACE;
    break;

  case LIFTOFF_ERROR:
    level = VT_LL_ERR;
    break;

  case LIFTOFF_SILENT:
  default:
    return;
  }

  vt_util_logv(log->stream, level, "LIFTOFF", NULL, NULL, 0, fmt, args);
}
