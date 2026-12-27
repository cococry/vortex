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

#include "buffer_orchestrator.h"
#include "src/core/profiling.h"
#include "src/protocols/linux_dmabuf.h"
#include "src/protocols/single_pixel_buffer.h"
#include "src/protocols/wl_shm.h"

#define _SUBSYS_NAME "BUFFER_ORCHESTRATOR"

struct vt_buffer_t *
vt_buffer_get_or_create_from_wayland_resource(struct wl_resource *res) {
  VT_PROFILE_SCOPE();

  if (!res)
    return NULL;

  struct vt_buffer_t *dmabuf_buf = vt_proto_linux_dmabuf_v1_get_buffer(res);

  if (dmabuf_buf)
    return dmabuf_buf;

  struct vt_buffer_t *shm_buf = vt_proto_wl_shm_get_buffer(res);

  if (shm_buf)
    return shm_buf;

  struct vt_buffer_t *pixel_buf = vt_proto_single_pixel_buffer_get(res);

  if (pixel_buf)
    return pixel_buf;

  VT_ERROR_HEADLESS("Encountered unhandled buffer type");

  return NULL;
}
