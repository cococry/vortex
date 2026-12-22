# vortex

<code>vortex</code> is an independent wayland compositor written in C.

---

## Overview

Currently under active development as a high-performance, independent Wayland compositor
focused on creating a notoriously fast and visually appealing Wayland desktop experience.

The project's goal is to create a self-contained platform dedicated entirely to desktop compositing.
In other words, the compositor is responsible only for compositing and its related aspects (such as window animations and IPC),
while components like the desktop shell are intentionally abstracted away from it.

## Build & Run

Make sure you have the required dependencies installed (debian packages shown):

```bash
sudo apt install meson ninja-build libwayland-dev wayland-protocols libdrm-dev libgbm-dev libegl-dev libgl-dev libwayland-egl-backend-dev libinput-dev libudev-dev libxcursor-dev xcursor-themes libxkbcommon-dev libpixman-1-dev libseat-dev libliftoff-dev libx11-dev libx11-xcb-dev libxkbcommon-x11-dev libxcb-present-dev
```

For Vulkan rendering support, additionally install:

```bash
sudo apt install libvulkan-dev
```

Clone & build:
```bash
git clone https://github.com/cococry/vortex.git
cd vortex

# needs to be in $PATH
meson setup build --prefix="$HOME/.local"
meson compile -C build
meson install -C build
```

### Build Options

Vortex supports configuring which sink backends and rendering backends are built through Meson options.

| Option | Values | Default | Description |
|--------|--------|---------|-------------|
| `backends` | `drm`, `wayland`, `x11`, `all` | `all` | Specify which sink backends to build |
| `renderers` | `opengl`, `vulkan`, `all` | `opengl` | Specify which rendering backends to build |
| `profiling` | `true`, `false` | `false` | Build and link the Tracy client for CPU profiling |

Simple test of vortex:
```bash
XCURSOR_THEME=Adwaita ./build/vortex &
sleep 1
WAYLAND_DISPLAY=wayland-1 weston-simple-shm
```

### Running 
> [!NOTE]
> Use the wayland display that is logged by the output of **./vortex --verbose** as the WAYLAND_DISPLAY variable
> when starting clients.

Supported sink backends are:
- *DRM/KMS* (hardware scanout)
- *Wayland* (nested session)
- *X11* (nested session)

---

## CLI options

### Usage
```bash
vortex [option:s] (value:s)
```


### Options

| Option | Description |
|--------|--------------|
| `-h, --help` | Show this help message and exit |
| `-v, --version` | Show version information |
| `-vb, --verbose` | Log verbose (trace) output for debugging |
| `-lf, --logfile` | Write logs to a logfile located in:<br>`~/.local/state/vortex/logs/` or `$XDG_STATE_HOME/vortex/logs` |
| `-q, --quiet` | Run in quiet mode (no logging) |
| `-vo, --virtual-outputs [val]` | Specify the number of virtual outputs (windows) in nested mode |
| `-b, --backend [val]` | Specify the compositor’s sink backend.<br>Valid options: `drm`, `wl`, `x11`. Example:<br>`vortex -b drm` |
| `-r, --renderer [val]` | Specify the compositor’s renderer.<br>Valid options: `opengl`, `vulkan`. Example:<br>`vortex -r vulkan` |
| `-bp, --backend-path [val]` | Specify the **path to a `.so` file** to load as a custom sink backend |
| `-expt,  --exclude-protocol [val(s)]` | Specify the optional protocols (space seperated) you wish to not support during runtime |

> [!NOTE]
> When no renderer is specified, OpenGL (3.3) is used by default.  

## Sink Backend Configuration

The compositor supports **pluggable sink backends** that can be discovered at runtime.

### Valid Backends

Valid options for backends are:
  - drm
  - wl
  - x11

You can specify one directly:

```bash
vortex -b drm
```

Or load a custom shared object backend manually:

```bash
vortex -bp /usr/lib/vortex/backends/libcustom.so
```

### Environment Variables
Vortex handles the following environment variables:

| Env | Description |
|--------|--------------|
| `VT_DRM_NO_ATOMIC` | Force legacy DRM/KMS implementation |
| `VT_DRM_NO_HARDWARE_CURSOR` | Force cursor compositing |
| `VT_DRM_NO_DIRECT_SCANOUT` | Composite every surface, never try to put client buffers on hardware planes. |
| `VT_DRM_NO_LAYER_PLAN_CACHE` | Disable layer-plan caching, reevaluating Liftoff each frame (Worse performance, but more realiable). |

---

### Profiling

vortex has a complete profiling suite that allows you to profile vortex as well as compare its performance with [dwl](https://codeberg.org/dwl/dwl). 

For profiling and comparing the performance of a custom workload:
```console
./scripts/profile-compare.sh --seconds 10 --repeats 1 -- ./workload.sh
```

Use the same workload with `--renderer opengl` (default) and `--renderer vulkan` to compare renderers.
Each run samples [Linux DRM engine counters](https://docs.kernel.org/gpu/drm-usage-stats.html)
from the compositor's `/proc/PID/fdinfo` before and after the workload. This needs no
renderer hooks or compositor changes. Separate workload processes are excluded.

- **GPU (ms/s)** sums engine time per second of workload in profiled and release builds.
  Engines can run concurrently, so this can exceed 1000 ms/s.
- **GPU/stage (us)** divides total profiled GPU time by the number of coarse frame stages.
  This estimate includes uploads and other GPU work during the window. It cannot
  measure individual frame latency or distinguish work still in flight at the boundaries.

See `run.json` for per-device engine deltas in nanoseconds. Missing time counters,
changed DRM clients or counter regressions produce `n/a` and a `gpu_error` reason.
The summary pools repeats by duration or frame count and leaves a metric unavailable
if any contributing run lacks GPU data.

Example workload.sh: 
```bash
exec weston-simple-dmabuf-egl
sleep 1
exec weston-simple-damage
sleep 3
exec weston-simple-egl
```

`--repeat` specifies how many repeated runs of the workload should be executed, while `--seconds` specifies the number of seconds that each run lasts.  
You can also omit the workload and it will by default use a workload that runs `weston-simple-dmabuf-egl` on both compositors. 

If you want to profile individual functions of vortex, use the prebuilt tracy UI with a profiled build of vortex.

Build vortex with profiling enabled:
```console
meson setup build -Dbackends=all -Drenderers=all -Dbuildtype=release -Dprofiling=true
```

Run the precompiled Tracy binary:
```console
./prebuilt/tracy-profiler
```

Then run vortex (order matters):
```console
XCURSOR_THEME=Adwaita ./build/vortex
```

Then, in tracy, select vortex for monitoring. 
