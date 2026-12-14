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

struct vt_compositor_t;
struct vt_surface_t;
struct vt_output_t;
struct wl_resource;

void vt_proto_surface_outputs_track(struct vt_surface_t *surf);

void vt_proto_surface_outputs_schedule(struct vt_surface_t *surf);

void vt_proto_surface_outputs_layout_changed(struct vt_compositor_t *comp);

void vt_proto_surface_outputs_new_resource(struct vt_output_t *output,
                                           struct wl_resource *res);

void vt_proto_surface_outputs_forget_output(struct vt_output_t *output);

void vt_proto_surface_outputs_forget_surface(struct vt_surface_t *surf);
