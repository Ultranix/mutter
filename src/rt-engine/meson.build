tile_rt = static_library('tile-rt',
  ['rt_compositor.c', 'commit_bypass.c', 'rt_present.c', 'rt_anim.c'],
  include_directories: include_directories('..', '../..'),
  dependencies: [vulkan_dep, tile_threads, libdrm_dep], link_with: tile_core,
  gnu_symbol_visibility: 'hidden')
tile_libraries += tile_rt
