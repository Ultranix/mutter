#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct Layer {
  vec4 rect;
  vec4 uv;
  uint color;
  uint sampler_index;
  uint replace_dst;
  uint pad1;
};
layout(set=0, binding=1, std430) readonly buffer LayerList { Layer layers[]; };
layout(set=0, binding=2, std430) readonly buffer Indices { uint indices[]; };
layout(set=0, binding=3) uniform sampler2D sources[];
layout(location=0) flat in uvec2 list;
#if defined(DUAL_SOURCE) && !defined(OPAQUE_TILE)
layout(location=0, index=0) out vec4 color;
layout(location=0, index=1) out vec4 destination_weight;
#else
layout(location=0) out vec4 color;
#endif
void main()
{
  vec4 accum = vec4(0);
  float remaining = 1.0;
  /* `list` is flat per 32x32 tile instance, so `i` and `layer.sampler_index`
   * are dynamically uniform across every active invocation in the tile.
   * Using textureLod(0.0) avoids expensive sample_d gradient payloads on Intel Xe. */
  for (uint i = 0u; i < list.y; i++) {
    Layer layer = layers[indices[list.x + i]];
    vec2 f = (gl_FragCoord.xy - layer.rect.xy) / layer.rect.zw;
    if (any(lessThan(f, vec2(0))) || any(greaterThanEqual(f, vec2(1))))
      continue;
    vec4 src = unpackUnorm4x8(layer.color);
    if (layer.sampler_index != 0xffffffffu) {
      vec2 span = layer.uv.zw - layer.uv.xy;
      src *= textureLod(sources[layer.sampler_index],
                        layer.uv.xy + f * span, 0.0);
    }
    accum += remaining * src;
    remaining *= layer.replace_dst != 0u ? 0.0 : 1.0 - src.a;
    if (remaining == 0.0) break;
  }
#ifdef OPAQUE_TILE
  /* Fully covered opaque tile: no discard, no destination read, full-rate write-only ROP. */
  color = accum;
#else
  if (remaining == 1.0 && all(equal(accum, vec4(0)))) discard;
#ifdef DUAL_SOURCE
  destination_weight = vec4(remaining);
#endif
  color = accum;
#endif
}
