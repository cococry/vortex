# Copyright (c) 2026 Luca Machiedo
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

project(
  'vortex',
  'c',
  version: '0.1.0',
  meson_version: '>=1.1',
  default_options: [
    'c_std=c11',
    'warning_level=3',
    'default_library=static',
    'werror=false',
  ],
)

# ============================================================
# Build options
# ============================================================

sink_backends = get_option('backends')
renderers = get_option('renderers')
shell = get_option('shell')
realtime = host_machine.system() == 'linux' and get_option('realtime')

build_drm = sink_backends in ['drm', 'all']
build_wayland = sink_backends in ['wayland', 'all']
build_x11 = sink_backends in ['x11', 'all']

build_opengl = renderers in ['opengl', 'all']
build_vulkan = renderers in ['vulkan', 'all']

# ============================================================
# Runara
# ============================================================

# Profiling must be configured before Runara so its optional hook can use
# the same client and compile definitions as Vortex.
profiling_deps = []
dep_profiling_headers = declare_dependency()
if get_option('profiling')
  # We build tracy only if profiling is specifically enabled
  tracy_options = ['tracy_enable=true', 'cpp_std=c++17', 'default_library=static']
  tracy_sp = subproject('tracy', default_options: tracy_options)
  tracy_dep = tracy_sp.get_variable('tracy_dep')
  profiling_deps += tracy_dep
  # Backend modules use the client exported by Vortex, rather than embedding
  # separate Tracy clients in each module.
  dep_profiling_headers = tracy_dep.partial_dependency(
    compile_args: true,
    includes: true,
  )
endif

if get_option('profiling')
  runara_profiler = declare_dependency(
    dependencies: dep_profiling_headers,
    compile_args: [
      '-D_POSIX_C_SOURCE=200809L',
      '-include', meson.current_source_dir() / 'src/core/profiling.h',
      '-DRN_PROFILE_SCOPE=VT_PROFILE_SCOPE',
      '-DRN_PROFILE_SCOPE_NAMED=VT_PROFILE_SCOPE_NAMED',
    ],
  )
else
  runara_profiler = declare_dependency()
endif
meson.override_dependency('runara-profiling', runara_profiler)

runara_backends = renderers

runara_sp = subproject(
  'runara',
  version: '>=6.0.0',
  default_options: [
    'backends=' + runara_backends,
    'examples=false',
    'default_library=static',
  ],
)

if (build_vulkan and not runara_sp.get_variable('build_vulkan')) or (build_opengl and not runara_sp.get_variable('build_opengl'))
  error('Runara is missing a requested renderer. Reconfigure with -Drunara:backends=' + renderers)
endif

runara_dep = runara_sp.get_variable('runara_dep')

# ============================================================
# Vortex client
# ============================================================

vortex_client_sp = subproject(
  'vortex-client',
  version: '>=1.2.0',
  default_options: ['default_library=shared', 'modules=render'],
)
vortex_client_dep = vortex_client_sp.get_variable('vortex_client_dep')
vortex_client_lib = vortex_client_sp.get_variable('vortex_client_lib')

if shell == 'composited' and vortex_client_sp.get_variable('client_modules').length() == 0
  error('The composited shell requires the render module. Reconfigure with -Dvortex-client:modules=render')
endif

if host_machine.system() == 'linux' and not meson.is_cross_build() and vortex_client_lib.full_path().endswith('.so')
  meson.add_install_script(
    'sh',
    files('scripts/update-ldcache.sh'),
    install_tag: 'runtime',
    skip_if_destdir: true,
  )
endif

# ============================================================
# Core dependencies
# ============================================================

dep_wayland_server = dependency(
  'wayland-server',
  required: true,
)

dep_wayland_protos = dependency(
  'wayland-protocols',
  required: true,
)

dep_pixman = dependency(
  'pixman-1',
  required: true,
)

dep_xcursor = dependency(
  'xcursor',
  required: true,
)

dep_xkbcommon = dependency(
  'xkbcommon',
  required: false,
)

# Needed by the shared DRM format code
dep_libdrm = dependency(
  'libdrm',
  required: true,
)

deps = [
  dep_wayland_server,
  dep_pixman,
  dep_xcursor,
  dep_libdrm,
  runara_dep,
]
deps += profiling_deps


if dep_xkbcommon.found()
  deps += dep_xkbcommon
endif

# ============================================================
# Renderer dependencies
# ============================================================

if build_opengl
  deps += [
    dependency('gl'),
    dependency('egl'),
    dependency('wayland-egl'),
  ]
endif

if build_vulkan
  deps += dependency('vulkan')
endif

# ============================================================
# Wayland protocol generation
# ============================================================

vortex_protocols = subproject('vortex-protocols', version: '>=1.1.0').get_variable('vortex_protocols')

wayland_scanner = find_program(
  'wayland-scanner',
  required: true,
)

protocols_dir = dep_wayland_protos.get_variable(
  pkgconfig: 'pkgdatadir',
)

xdg_shell_xml = join_paths(
  protocols_dir,
  'stable',
  'xdg-shell',
  'xdg-shell.xml',
)

dmabuf_xml = join_paths(
  protocols_dir,
  'stable',
  'linux-dmabuf',
  'linux-dmabuf-v1.xml',
)

explicit_sync_xml = join_paths(
  protocols_dir,
  'unstable',
  'linux-explicit-synchronization',
  'linux-explicit-synchronization-unstable-v1.xml',
)

drm_syncobj_xml = join_paths(
  protocols_dir,
  'staging',
  'linux-drm-syncobj',
  'linux-drm-syncobj-v1.xml',
)

fs = import('fs')
tablet_xml = protocols_dir / 'stable/tablet/tablet-v2.xml'
if not fs.exists(tablet_xml)
  tablet_xml = protocols_dir / 'unstable/tablet/tablet-unstable-v2.xml'
endif

protocol_sources = []

protocols = {
  'xdg-shell': [
    xdg_shell_xml,
    'xdg-shell-protocol.h',
    'xdg-shell-protocol.c',
  ],
  'linux-dmabuf': [
    dmabuf_xml,
    'linux-dmabuf-v1-server-protocol.h',
    'linux-dmabuf-v1-protocol.c',
  ],
  'linux-explicit-sync': [
    explicit_sync_xml,
    'linux-explicit-synchronization-v1-server-protocol.h',
    'linux-explicit-synchronization-v1-protocol.c',
  ],
  'linux-drm-syncobj': [
    drm_syncobj_xml,
    'linux-drm-syncobj-v1-server-protocol.h',
    'linux-drm-syncobj-v1-protocol.c',
  ],
  'ext-data-control': [
    protocols_dir / 'staging/ext-data-control/ext-data-control-v1.xml',
    'ext-data-control-v1-server-protocol.h',
    'ext-data-control-v1-protocol.c',
  ],
  'primary-selection': [
    protocols_dir / 'unstable/primary-selection/primary-selection-unstable-v1.xml',
    'primary-selection-unstable-v1-server-protocol.h',
    'primary-selection-unstable-v1-protocol.c',
  ],
  'text-input-v3': [
    protocols_dir / 'unstable/text-input/text-input-unstable-v3.xml',
    'text-input-unstable-v3-server-protocol.h',
    'text-input-unstable-v3-protocol.c',
  ],
  'fractional-scale': [
    protocols_dir / 'staging/fractional-scale/fractional-scale-v1.xml',
    'fractional-scale-v1-server-protocol.h',
    'fractional-scale-v1-protocol.c',
  ],
  'tearing-control': [
    protocols_dir / 'staging/tearing-control/tearing-control-v1.xml',
    'tearing-control-v1-server-protocol.h',
    'tearing-control-v1-protocol.c',
  ],
  'fifo': [
    protocols_dir / 'staging/fifo/fifo-v1.xml',
    'fifo-v1-server-protocol.h',
    'fifo-v1-protocol.c',
  ],
  'commit-timing': [
    protocols_dir / 'staging/commit-timing/commit-timing-v1.xml',
    'commit-timing-v1-server-protocol.h',
    'commit-timing-v1-protocol.c',
  ],
  'presentation-time': [
    protocols_dir / 'stable/presentation-time/presentation-time.xml',
    'presentation-time-server-protocol.h',
    'presentation-time-protocol.c',
  ],
  'content-type': [
    protocols_dir / 'staging/content-type/content-type-v1.xml',
    'content-type-v1-server-protocol.h',
    'content-type-v1-protocol.c',
  ],
  'alpha-modifier': [
    protocols_dir / 'staging/alpha-modifier/alpha-modifier-v1.xml',
    'alpha-modifier-v1-server-protocol.h',
    'alpha-modifier-v1-protocol.c',
  ],
  'single-pixel-buffer': [
    protocols_dir / 'staging/single-pixel-buffer/single-pixel-buffer-v1.xml',
    'single-pixel-buffer-v1-server-protocol.h',
    'single-pixel-buffer-v1-protocol.c',
  ],
  'viewporter': [
    protocols_dir / 'stable/viewporter/viewporter.xml',
    'viewporter-server-protocol.h',
    'viewporter-protocol.c',
  ],
  'pointer-warp': [
    protocols_dir / 'staging/pointer-warp/pointer-warp-v1.xml',
    'pointer-warp-v1-server-protocol.h',
    'pointer-warp-v1-protocol.c',
  ],
  'pointer-gestures': [
    protocols_dir / 'unstable/pointer-gestures/pointer-gestures-unstable-v1.xml',
    'pointer-gestures-unstable-v1-server-protocol.h',
    'pointer-gestures-unstable-v1-protocol.c',
  ],
  'pointer-constraints': [
    protocols_dir / 'unstable/pointer-constraints/pointer-constraints-unstable-v1.xml',
    'pointer-constraints-unstable-v1-server-protocol.h',
    'pointer-constraints-unstable-v1-protocol.c',
  ],
  'relative-pointer': [
    protocols_dir / 'unstable/relative-pointer/relative-pointer-unstable-v1.xml',
    'relative-pointer-unstable-v1-server-protocol.h',
    'relative-pointer-unstable-v1-protocol.c',
  ],
  'keyboard-shortcuts-inhibit': [
    protocols_dir / 'unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml',
    'keyboard-shortcuts-inhibit-unstable-v1-server-protocol.h',
    'keyboard-shortcuts-inhibit-unstable-v1-protocol.c',
  ],
  'idle-inhibit': [
    protocols_dir / 'unstable/idle-inhibit/idle-inhibit-unstable-v1.xml',
    'idle-inhibit-unstable-v1-server-protocol.h',
    'idle-inhibit-unstable-v1-protocol.c',
  ],
  'ext-session-lock': [
    protocols_dir / 'staging/ext-session-lock/ext-session-lock-v1.xml',
    'ext-session-lock-v1-server-protocol.h',
    'ext-session-lock-v1-protocol.c',
  ],
  'ext-idle-notify': [
    protocols_dir / 'staging/ext-idle-notify/ext-idle-notify-v1.xml',
    'ext-idle-notify-v1-server-protocol.h',
    'ext-idle-notify-v1-protocol.c',
  ],
  'cursor-shape': [
    protocols_dir / 'staging/cursor-shape/cursor-shape-v1.xml',
    'cursor-shape-v1-server-protocol.h',
    'cursor-shape-v1-protocol.c',
  ],
  'tablet-v2': [
    tablet_xml,
    'tablet-v2-server-protocol.h',
    'tablet-v2-protocol.c',
  ],
  'security-context': [
    protocols_dir / 'staging/security-context/security-context-v1.xml',
    'security-context-v1-server-protocol.h',
    'security-context-v1-protocol.c',
  ],
  'ext-foreign-toplevel-list': [
    protocols_dir / 'staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml',
    'ext-foreign-toplevel-list-v1-server-protocol.h',
    'ext-foreign-toplevel-list-v1-protocol.c',
  ],
  'xdg-toplevel-drag': [
    protocols_dir / 'staging/xdg-toplevel-drag/xdg-toplevel-drag-v1.xml',
    'xdg-toplevel-drag-v1-server-protocol.h',
    'xdg-toplevel-drag-v1-protocol.c',
  ],
  'xdg-activation': [
    protocols_dir / 'staging/xdg-activation/xdg-activation-v1.xml',
    'xdg-activation-v1-server-protocol.h',
    'xdg-activation-v1-protocol.c',
  ],
  'xdg-dialog': [
    protocols_dir / 'staging/xdg-dialog/xdg-dialog-v1.xml',
    'xdg-dialog-v1-server-protocol.h',
    'xdg-dialog-v1-protocol.c',
  ],
  'xdg-decoration': [
    protocols_dir / 'unstable/xdg-decoration/xdg-decoration-unstable-v1.xml',
    'xdg-decoration-unstable-v1-server-protocol.h',
    'xdg-decoration-unstable-v1-protocol.c',
  ],
  'xdg-foreign-v2': [
    protocols_dir / 'unstable/xdg-foreign/xdg-foreign-unstable-v2.xml',
    'xdg-foreign-unstable-v2-server-protocol.h',
    'xdg-foreign-unstable-v2-protocol.c',
  ],
  'xdg-output': [
    protocols_dir / 'unstable/xdg-output/xdg-output-unstable-v1.xml',
    'xdg-output-unstable-v1-server-protocol.h',
    'xdg-output-unstable-v1-protocol.c',
  ],
  'vt-keybinds': [
    vortex_protocols['vt-keybinds-v2'],
    'vt-keybinds-v2-server-protocol.h',
    'vt-keybinds-v2-protocol.c',
  ],
  'vt-window-list': [
    vortex_protocols['vt-window-list-v2'],
    'vt-window-list-v2-server-protocol.h',
    'vt-window-list-v2-protocol.c',
  ],
  'vt-surface': [
    vortex_protocols['vt-surface-v2'],
    'vt-surface-v2-server-protocol.h',
    'vt-surface-v2-protocol.c',
  ],
  'vt-shell': [
    vortex_protocols['vt-shell-v2'],
    'vt-shell-v2-server-protocol.h',
    'vt-shell-v2-protocol.c',
  ],
  'vt-background': [
    vortex_protocols['vt-background-v2'],
    'vt-background-v2-server-protocol.h',
    'vt-background-v2-protocol.c',
  ]
}

foreach name, protocol : protocols
  protocol_sources += custom_target(
    name + '-server-header',
    input: protocol[0],
    output: protocol[1],
    command: [
      wayland_scanner,
      'server-header',
      '@INPUT@',
      '@OUTPUT@',
    ],
  )

  protocol_sources += custom_target(
    name + '-server-code',
    input: protocol[0],
    output: protocol[2],
    command: [
      wayland_scanner,
      'private-code',
      '@INPUT@',
      '@OUTPUT@',
    ],
  )
endforeach

# ============================================================
# Client header for forwarding motion from a nested Wayland host
if build_wayland
  protocol_sources += custom_target(
    'relative-pointer-client-header',
    input: protocols['relative-pointer'][0],
    output: 'relative-pointer-unstable-v1-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
  )
endif

# ============================================================
# Configuration
# ============================================================

conf_data = configuration_data()
conf_data.set_quoted('VT_RUNARA_VERSION', runara_dep.version())

conf_data.set(
  'prefix',
  get_option('prefix'),
)

conf_data.set(
  'libdir',
  get_option('libdir'),
)

conf_data.set_quoted(
  'VORTEX_PREFIX',
  get_option('prefix'),
)

conf_data.set_quoted(
  'VORTEX_BACKEND_DIR',
  join_paths(
    get_option('libdir'),
    'vortex',
    'backends',
  ),
)

conf_data.set10('VT_HAS_OPENGL', build_opengl)
conf_data.set10('VT_HAS_VULKAN', build_vulkan)
conf_data.set10('VT_HAS_LIBINPUT', build_drm)
conf_data.set10('VT_HAS_WAYLAND_INPUT', build_wayland)
conf_data.set10('VT_HAS_X11_INPUT', build_x11)
conf_data.set10('VT_REALTIME', realtime)

configure_file(
  input: 'gen/config.h.in',
  output: 'config.h',
  configuration: conf_data,
)

# ============================================================
# Include directories
# ============================================================

vortex_inc = include_directories(
  '.',
  'src',
)

# ============================================================
# Compositor sources
# ============================================================

vortex_src = files(
  'src/vortex.c',

  'src/render/renderer.c',
  'src/render/dmabuf.c',
  'src/render/drm_format.c',

  'src/protocols/xdg_shell.c',
  'src/protocols/xdg_output.c',
  'src/protocols/xdg_decoration.c',
  'src/protocols/xdg_dialog.c',
  'src/protocols/xdg_activation.c',
  'src/protocols/xdg_toplevel_drag.c',
  'src/protocols/foreign_toplevel_list.c',
  'src/protocols/security_context.c',
  'src/protocols/xdg_foreign.c',
  'src/protocols/linux_dmabuf.c',
  'src/protocols/linux_explicit_sync.c',
  'src/protocols/linux_drm_syncobj.c',
  'src/protocols/wl_surface.c',
  'src/protocols/viewporter.c',
  'src/protocols/single_pixel_buffer.c',
  'src/protocols/alpha_modifier.c',
  'src/protocols/content_type.c',
  'src/protocols/presentation.c',
  'src/protocols/commit_timing.c',
  'src/protocols/fifo.c',
  'src/protocols/tearing_control.c',
  'src/protocols/fractional_scale.c',
  'src/protocols/text_input.c',
  'src/protocols/surface_outputs.c',
  'src/protocols/surface_release.c',
  'src/protocols/vt_background.c',
  'src/protocols/vt_shell.c',
  'src/protocols/vt_surface.c',
  'src/protocols/vt_window_list.c',
  'src/protocols/vt_keybinds.c',
  'src/protocols/wl_output.c',
  'src/protocols/wl_fixes.c',
  'src/protocols/cursor_shape.c',
  'src/protocols/idle_notify.c',
  'src/protocols/session_lock.c',
  'src/protocols/idle_inhibit.c',
  'src/protocols/keyboard_shortcuts_inhibit.c',
  'src/protocols/relative_pointer.c',
  'src/protocols/pointer_constraints.c',
  'src/protocols/pointer_warp.c',
  'src/protocols/pointer_gestures.c',
  'src/protocols/primary_selection.c',
  'src/protocols/data_control.c',
  'src/protocols/wl_data_device.c',
  'src/protocols/wl_subcompositor.c',
  'src/protocols/wl_shm.c',

  'src/input/input.c',
  'src/input/wl_seat.c',
  'src/input/root_cursor.c',

  'src/wm/wm.c',

  'src/core/compositor.c',
  'src/core/content_update.c',
  'src/core/util.c',
  'src/core/surface.c',
  'src/core/surface_addon.c',
  'src/core/output.c',
  'src/core/buffer.c',
  'src/core/buffer_orchestrator.c',
  'src/core/scene.c',
)

# ============================================================
# Renderer-specific sources
# ============================================================

if build_opengl
  vortex_src += files(
    'src/render/gl/egl_gl.c',
  )
endif

if build_vulkan 
  vortex_src += files(
    'src/render/vk/vulkan.c',
  )
endif
#
# ============================================================
# Input backend implementations
# ============================================================

if build_drm
  vortex_src += files(
    'src/input/backends/libinput/libinput.c',
  )

  deps += [
    dependency('libinput'),
    dependency('libudev'),
  ]
endif

if build_wayland
  vortex_src += files(
    'src/input/backends/wayland/wayland_input.c',
  )

  deps += [
    dependency('wayland-client'),
  ]
endif

if build_x11
  vortex_src += files('src/input/backends/x11/x11_input.c')
  deps += [dependency('x11'), dependency('x11-xcb'), dependency('xkbcommon-x11')]
endif

# ============================================================
# Compositor executable
# ============================================================

vortex_exe = executable(
  'vortex-server',
  [
    vortex_src,
    protocol_sources,
  ],
  include_directories: vortex_inc,
  dependencies: deps + [vortex_client_sp.get_variable('shm_mapping_dep')],

  export_dynamic: true,

  install: true,
)

if realtime
  meson.add_install_script(
    find_program('sh'),
    files('scripts/install-realtime.sh'),
    join_paths(get_option('prefix'), get_option('bindir'), 'vortex-server'),
    install_tag: 'runtime',
  )
endif

# ============================================================
# Dynamic sink backends
# ============================================================

subdir('src/backends')

# Keep the launcher next to vortex-server in the build tree.
subdir('shell')
executable(
  'vortex',
  shell_sources,
  include_directories: vortex_inc,
  dependencies: shell_deps,
  install: true,
)

if get_option('profiling_comparison')
  if get_option('buildtype') != 'release' or get_option('profiling')
    error('Comparison requires --buildtype=release -Dprofiling=false')
  endif
  comparison = subproject('vortex-profiling', version: '>=1.0.4')
  runner_config = comparison.get_variable('runner_config')
  runner_config.set('VORTEX_SCHEDULER', realtime ? 'SCHED_RR' : 'SCHED_OTHER')
  configure_file(
    input: comparison.get_variable('entrypoint'),
    output: 'profile-compare.sh',
    configuration: runner_config,
  )
endif

# ============================================================
# Build summary
# ============================================================

summary(
  {
    'Sink backends': sink_backends,
    'GPU renderers': renderers,
    'Shell': shell,
    'OpenGL': build_opengl,
    'Vulkan': build_vulkan,
    'Real-time scheduling': realtime,
    'CPU profiling (Tracy)': get_option('profiling'),
    'Comparison runner': get_option('profiling_comparison'),
  },
  section: 'Vortex',
  bool_yn: true,
)
