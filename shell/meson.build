shell_sources = files(shell + '.c')
shell_deps = [vortex_client_dep]
if shell == 'composited'
  shell_deps += [
    runara_dep,
    dependency('wayland-client'),
    meson.get_compiler('c').find_library('m'),
  ]
  if build_vulkan
    shell_deps += dependency('vulkan')
  endif
  if build_opengl
    shell_deps += [dependency('egl'), dependency('wayland-egl')]
  endif
endif
