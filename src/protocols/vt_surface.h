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

#include <pixman.h>
#include <stdbool.h>
#include <stdint.h>

struct vt_surface_t;
struct vt_output_t;
struct vt_window_t;
struct wl_resource;

void vt_proto_vt_surface_subscribe(struct wl_resource *owner, uint32_t id,
                                   int version, struct vt_window_t *window);
void vt_proto_vt_surface_close(struct vt_window_t *window,
                               struct wl_resource *owner);
void vt_proto_vt_surface_update(struct vt_surface_t *surface, bool pixels,
                                bool refresh, pixman_region32_t *damage);
/* A null region resumes unfiltered delivery when an output leaves tracking. */
bool vt_proto_vt_surface_flush(struct vt_output_t *output,
                               pixman_region32_t  *damage);
void vt_proto_vt_surface_frame(struct vt_output_t *output, uint32_t time);
