tile_rt = static_library('tile-rt', 'rt_compositor.c',
  include_directories: include_directories('..', '../..'),
  dependencies: [vulkan_dep, tile_threads], link_with: tile_core,
  gnu_symbol_visibility: 'hidden')
tile_libraries += tile_rt
