<p align="center">
  <a href="https://vortexcomp.org">
    <img src="./assets/logo-banner.png" alt="vortex" width="455">
  </a>
</p>

[vortex](https://vortexcomp.org) is an independent wayland compositor written in C.

**TL;DR:** vortex is a completely standalone implementation of a Wayland-based desktop system. It not only implements hardware control, composition and presentation from scratch but also introduces a novel approach to writing Wayland window managers and compositor shells.

## Architecture

In the vortex architecture, `vortex-server` acts as the compositing server, implementing the upstream Wayland protocols required by regular Wayland clients. Being a compositing server, however, it also handles native presentation and composition by default. Anything outside of this scope is not part of the server in the vortex architecture.

Thus, window management and related aspects are delegated to clients of the [vortex protocols](https://github.com/cococry/vortex-protocols), with the compositor shell itself simply being another client of these protocols.

This architecture makes use of the existing IPC mechanisms of the Wayland protocol while allowing window managers and compositing shells for vortex to be written in **any programming language** with bindings to libwayland-client.

While no client other than the shell can control window management or composition, the vortex protocols are designed with shell periphery in mind. Shell periphery, or shell-adjacent clients, are standalone processes that are deeply integrated into the desktop shell but require separation from it. Examples include a window switcher GUI, a desktop bar or a GUI displaying the window geometry of a workspace.

With the vortex protocols being subscription-based, they can be integrated into existing application event loops with ease. This enables the development of shell-adjacent applications that use the vortex protocols to obtain information such as window lists, window properties, read-only buffers and more.

Furthermore, the vortex shell protocol lets shells disable built-in composition and take full control of rendering. It allows them to describe an off-screen buffer to the server by means of a handle, which the server will then present. A reasonable shell would render its scene into a DMA-BUF-backed buffer that can be directly scanned out by `vortex-server`. 

This, paired with built-in bidirectional damage region communication between the shell and the server, allows custom compositing shells to leverage partial rendering, skipped presentations and direct scanout. Combined, this enables them to retain the performance benefits of native composition.

If no compositing shell overrides the built-in composition, vortex uses [runara](https://github.com/cococry/runara), a high-performance 2D rendering engine, to render through OpenGL or Vulkan, depending on availability. If the scene configuration allows for it, vortex will directly scan out **individual surfaces** through its [hybrid direct scanout system](https://vortexcomp.org/#features).

## Build & Run

Make sure you have the required dependencies installed (debian packages shown):

```bash
sudo apt install meson ninja-build libwayland-dev wayland-protocols libdrm-dev libgbm-dev libinput-dev libudev-dev libxcursor-dev xcursor-themes libxkbcommon-dev libpixman-1-dev libseat-dev libliftoff-dev libx11-dev libx11-xcb-dev libxkbcommon-x11-dev libxcb-present-dev libvulkan-dev libegl-dev libgl-dev libwayland-egl-backend-dev 
```

Note that the list above includes all dependencies of every optional subsystem of vortex. Hard dependencies are: 
```bash
sudo apt install meson ninja-build libwayland-dev wayland-protocols libxcursor-dev xcursor-themes libxkbcommon-dev libpixman-1-dev 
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

On Linux, vortex requests the minimum `SCHED_RR` priority for the server’s main thread after initializing the backend and renderer. If the request fails, the server logs a warning and continues with its existing scheduler.

For a system install, use a system prefix and install `setcap` (`libcap2-bin` on Debian). The privileged install grants `cap_sys_nice=ep` to `vortex-server` only. Run vortex as your regular user.

```bash
meson setup build-system --prefix=/usr/local --buildtype=release
meson compile -C build-system
sudo ninja -C build-system install
getcap /usr/local/bin/vortex-server
```

User installs and `DESTDIR` staging skip the capability grant. Packages can apply it when installing the server. With `--backend-path`, the server drops file capabilities before loading the custom module.

### Build Options

vortex supports configuring which sink backends and rendering backends are built through Meson options.

| Option | Values | Default | Description |
|--------|--------|---------|-------------|
| `backends` | `drm`, `wayland`, `x11`, `all` | `all` | Specify which sink backends to build |
| `renderers` | `opengl`, `vulkan`, `all` | `all` | Specify which rendering backends to build |
| `profiling` | `true`, `false` | `false` | Build and link the Tracy client for CPU profiling |
| `profiling_comparison` | `true`, `false` | `false` | Build the comparison runner for an uninstrumented release |
| `realtime` | `true`, `false` | `true` | Request real-time scheduling and enable the Linux install hook |

For a comparison, configure a release build with `-Dprofiling_comparison=true`, compile it and run `./build/profile-compare.sh --help`. The runner uses that build and takes external binaries and arguments from the command line.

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
> When no renderer is specified, vortex first tries Vulkan (1.0) and then falls back to OpenGL (3.3). 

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
vortex handles the following environment variables:

| Env | Description |
|--------|--------------|
| `VT_DRM_NO_ATOMIC` | Force legacy DRM/KMS implementation |
| `VT_DRM_NO_HARDWARE_CURSOR` | Force cursor compositing |
| `VT_DRM_NO_DIRECT_SCANOUT` | Composite every surface, never try to put client buffers on hardware planes. |
| `VT_DRM_NO_LAYER_PLAN_CACHE` | Disable layer-plan caching, reevaluating Liftoff each frame (Worse performance, but more realiable). |

---

## Profiling

vortex has both tracy function profiling and a [performance comparison suite](https://github.com/cococry/vortex-profiling) that is used to compare performance against different compositors by binary. 

### Profiling individual functions with Tracy

From the repository root, build vortex with Tracy enabled and start the built-in shell nested inside your current Wayland session.

```sh
meson setup build-tracy --buildtype=release -Dprofiling=true
meson compile -C build-tracy
./build-tracy/vortex -b wl
```

In a second terminal, download the prebuilt Tracy UI and launch it.

```sh
meson subprojects download vortex-profiling
./subprojects/vortex-profiling/prebuilt/tracy-ui
```

In Tracy, connect to `127.0.0.1:8086` and perform the action you want to measure in vortex.

- Open **Statistics** to see which instrumented functions account for the most total time.
- Open **Find zone** and search for a function by name to inspect its call durations.
- Enable **Self time** to exclude time spent in nested Tracy zones.


### Comparing against other compositors 

From the repository root, build a release with the comparison runner enabled.

```sh
meson setup build-compare --buildtype=release \
  -Drealtime=true -Dprofiling=false -Dprofiling_comparison=true
meson compile -C build-compare
```

The runner checks that Vortex uses the scheduler selected at build time. With `-Drealtime=true`, it verifies `SCHED_RR` and may prompt for `sudo` to grant `CAP_SYS_NICE` to a temporary copy of `vortex-server`. Set `-Drealtime=false` to run with `SCHED_OTHER` and skip the capability grant.

For a DRM comparison, run the following as your regular user from an active TTY.

> [!NOTE]
> This comparison command needs globally installed binaries of `Hyprland`, `sway`, `river`, `alacritty`, `weston-simple-dmabuf`, and `weston-simple-egl`. If you do not want to install any one of the binaries, adjust the comparison command and workload script. 

```bash
unset DISPLAY WAYLAND_DISPLAY WAYLAND_SOCKET
configs="$PWD/subprojects/vortex-profiling/configs"

./build-compare/profile-compare.sh \
  --repeats 4 --warmup 2 --seconds 10 \
  --compositor Hyprland \
    --compositor-arg=--config --compositor-arg="$configs/hyprland.lua" \
  --compositor sway \
    --compositor-arg=-c --compositor-arg="$configs/sway.conf" \
  --compositor river \
    --compositor-arg=-no-xwayland \
    --compositor-arg=-c --compositor-arg="exec sh '$configs/river.sh'" \
  -- bash -c '
    alacritty --class org.vortexcomp.profile -e python3 -u -c "
import time
while True:
    print(time.time_ns(), end=chr(13))
    time.sleep(0.016)
" &
    for i in 1 2; do
      sleep 0.15
      weston-simple-dmabuf-egl --explicit-sync=0 &
    done
    for i in 1 2 3; do
      sleep 0.15
      weston-simple-shm &
    done
    wait -n
    exit 1
  '
```

Each pass runs the same six clients on every compositor. To compare other binaries, repeat `--compositor` and pass each argument separately with `--compositor-arg=VALUE`. Replace everything after `--` to use your own workload.

Results go under `build-compare/results/compare-*`. Check `flagged-*.txt` for passes affected by background activity or other measurement issues.
