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

#include "src/core/compositor.h"

#if VT_REALTIME
#include <errno.h>
#include <sched.h>
#include <string.h>

#define _SUBSYS_NAME "SCHEDULER"

/* Initialize the backend and renderer first so their workers keep their
 * normal scheduling policy. Do not pass real-time priority to children. */
static void start_realtime(struct vt_compositor_t *c) {
  struct sched_param param = {.sched_priority =
                                  sched_get_priority_min(SCHED_RR)};

  if (param.sched_priority < 0 ||
      sched_setscheduler(0, SCHED_RR | SCHED_RESET_ON_FORK, &param) < 0) {
    VT_WARN(c->log, "Could not enable SCHED_RR: %s", strerror(errno));
    return;
  }
  VT_INFO(c->log, "Main loop using SCHED_RR priority %d.",
          param.sched_priority);
}
#endif

int main(int argc, char **argv) {
  static char stdout_buffer[64 * 1024];
  setvbuf(stdout, stdout_buffer, _IOFBF, sizeof(stdout_buffer));

  struct vt_compositor_t *c = calloc(1, sizeof(*c));

  if (!vt_comp_init(c, argc, argv))
    return 1;

#if VT_REALTIME
  start_realtime(c);
#endif
  vt_comp_run(c);

  bool success = vt_comp_terminate(c);
  free(c);
  return success ? 0 : 1;
}
