shell_sources = files(shell + '.c')
shell_deps = [vortex_client_dep]
if shell == 'composited'
  shell_deps += [
    runara_dep,
    meson.get_compiler('c').find_library('m'),
  ]
endif
