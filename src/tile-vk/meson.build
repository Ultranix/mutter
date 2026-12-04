tile_core = static_library('tile-vk',
  ['tile_vk_context.c', 'tile_binner.c', 'tile_executor.c'],
  dependencies: [vulkan_dep, m_dep], gnu_symbol_visibility: 'hidden')
tile_libraries += tile_core
