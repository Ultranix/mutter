#version 450
layout(set=0, binding=0, std430) readonly buffer TileList { uvec4 tiles[]; };
layout(push_constant) uniform Target { vec2 size; } target;
layout(location=0) flat out uvec2 list;
void main()
{
  uvec4 tile = tiles[gl_InstanceIndex];
  vec2 origin = vec2(tile.x & 65535u, tile.x >> 16u) * 32.0;
  vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
  vec2 pixel = min(origin + corner * 32.0, target.size);
  gl_Position = vec4(2.0 * pixel / target.size - 1.0, 0.0, 1.0);
  list = tile.yz;
}
