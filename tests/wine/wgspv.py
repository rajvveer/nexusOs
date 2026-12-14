"""The two SPIR-V modules of tests/wine/wgvk.c, assembled by hand (no shader compiler is part of the toolchain).

    python -I tests/wine/wgspv.py          # prints the C arrays pasted into wgvk.c (wg_vertex_spv, wg_fragment_spv)

GLSL equivalents:
  vertex    layout(location=0) in vec3 a_pos; layout(location=1) in vec4 a_color; layout(location=2) in vec3 a_uvk;
            layout(location=0) out vec4 v_color; layout(location=1) out vec3 v_uvk;
            void main() { gl_Position = vec4(a_pos.x * 2 - 1, a_pos.y * 2 - 1, a_pos.z, 1); v_color = a_color; v_uvk = a_uvk; }
  fragment  layout(location=0) in vec4 v_color; layout(location=1) in vec3 v_uvk;
            layout(set=0, binding=0) uniform sampler2D u_tex; layout(location=0) out vec4 o_color;
            void main() { o_color = mix(v_color, texture(u_tex, v_uvk.xy), vec4(v_uvk.z)); }
"""
import struct

OP = {'Capability': 17, 'ExtInstImport': 11, 'ExtInst': 12, 'MemoryModel': 14, 'EntryPoint': 15, 'ExecutionMode': 16, 'TypeVoid': 19, 'TypeInt': 21,
      'TypeFloat': 22, 'TypeVector': 23, 'TypeImage': 25, 'TypeSampledImage': 27, 'TypeStruct': 30, 'TypePointer': 32, 'TypeFunction': 33, 'Constant': 43,
      'Function': 54, 'FunctionEnd': 56, 'Variable': 59, 'Load': 61, 'Store': 62, 'AccessChain': 65, 'Decorate': 71, 'MemberDecorate': 72,
      'VectorShuffle': 79, 'CompositeConstruct': 80, 'CompositeExtract': 81, 'ImageSampleImplicitLod': 87, 'FSub': 131, 'FMul': 133, 'Label': 248, 'Return': 253}
INPUT, OUTPUT, UNIFORM_CONSTANT = 1, 3, 0
BLOCK, BUILTIN, LOCATION, BINDING, DESCRIPTOR_SET = 2, 11, 30, 33, 34


def text(s):
    data = s.encode() + b'\0'; data += b'\0' * (-len(data) % 4)
    return list(struct.unpack('<%dI' % (len(data) // 4), data))


def op(name, *operands):
    words = []
    for o in operands: words += o if isinstance(o, list) else [o]
    return [((len(words) + 1) << 16) | OP[name]] + words


def module(bound, instructions):
    words = [0x07230203, 0x00010000, 0, bound, 0]
    for i in instructions: words += i
    return words


def f32(value): return struct.unpack('<I', struct.pack('<f', value))[0]


def vertex():
    void, fn, flt, vec3, vec4, p_in3, p_in4, p_out4, p_out3, block, p_block, per_vertex, integer, zero = range(1, 15)
    a_pos, a_color, a_uvk, v_color, v_uvk, two, one, main, label = range(15, 24)
    pos, x, y, z, x2, cx, y2, cy, position, p_position, color, uvk = range(24, 36)
    return module(36, [
        op('Capability', 1), op('MemoryModel', 0, 1),
        op('EntryPoint', 0, main, text('main'), per_vertex, a_pos, a_color, a_uvk, v_color, v_uvk),
        op('MemberDecorate', block, 0, BUILTIN, 0), op('Decorate', block, BLOCK),
        op('Decorate', a_pos, LOCATION, 0), op('Decorate', a_color, LOCATION, 1), op('Decorate', a_uvk, LOCATION, 2),
        op('Decorate', v_color, LOCATION, 0), op('Decorate', v_uvk, LOCATION, 1),
        op('TypeVoid', void), op('TypeFunction', fn, void), op('TypeFloat', flt, 32), op('TypeVector', vec3, flt, 3), op('TypeVector', vec4, flt, 4),
        op('TypePointer', p_in3, INPUT, vec3), op('TypePointer', p_in4, INPUT, vec4), op('TypePointer', p_out4, OUTPUT, vec4), op('TypePointer', p_out3, OUTPUT, vec3),
        op('TypeStruct', block, vec4), op('TypePointer', p_block, OUTPUT, block), op('Variable', p_block, per_vertex, OUTPUT),
        op('TypeInt', integer, 32, 1), op('Constant', integer, zero, 0),
        op('Variable', p_in3, a_pos, INPUT), op('Variable', p_in4, a_color, INPUT), op('Variable', p_in3, a_uvk, INPUT),
        op('Variable', p_out4, v_color, OUTPUT), op('Variable', p_out3, v_uvk, OUTPUT),
        op('Constant', flt, two, f32(2.0)), op('Constant', flt, one, f32(1.0)),
        op('Function', void, main, 0, fn), op('Label', label),
        op('Load', vec3, pos, a_pos), op('CompositeExtract', flt, x, pos, 0), op('CompositeExtract', flt, y, pos, 1), op('CompositeExtract', flt, z, pos, 2),
        op('FMul', flt, x2, x, two), op('FSub', flt, cx, x2, one), op('FMul', flt, y2, y, two), op('FSub', flt, cy, y2, one),
        op('CompositeConstruct', vec4, position, cx, cy, z, one), op('AccessChain', p_out4, p_position, per_vertex, zero), op('Store', p_position, position),
        op('Load', vec4, color, a_color), op('Store', v_color, color), op('Load', vec3, uvk, a_uvk), op('Store', v_uvk, uvk),
        op('Return'), op('FunctionEnd')])


def fragment():
    glsl, void, fn, flt, vec4, vec3, vec2, p_in4, p_in3, p_out4, image, sampled, p_sampled, u_tex, v_color, v_uvk, o_color, main, label = range(1, 20)
    uvk, uv, tex, texel, k, kkkk, color, mixed = range(20, 28)
    return module(28, [
        op('Capability', 1), op('ExtInstImport', glsl, text('GLSL.std.450')), op('MemoryModel', 0, 1),
        op('EntryPoint', 4, main, text('main'), v_color, v_uvk, o_color), op('ExecutionMode', main, 7),
        op('Decorate', u_tex, DESCRIPTOR_SET, 0), op('Decorate', u_tex, BINDING, 0),
        op('Decorate', v_color, LOCATION, 0), op('Decorate', v_uvk, LOCATION, 1), op('Decorate', o_color, LOCATION, 0),
        op('TypeVoid', void), op('TypeFunction', fn, void), op('TypeFloat', flt, 32), op('TypeVector', vec4, flt, 4), op('TypeVector', vec3, flt, 3), op('TypeVector', vec2, flt, 2),
        op('TypePointer', p_in4, INPUT, vec4), op('TypePointer', p_in3, INPUT, vec3), op('TypePointer', p_out4, OUTPUT, vec4),
        op('TypeImage', image, flt, 1, 0, 0, 0, 1, 0), op('TypeSampledImage', sampled, image), op('TypePointer', p_sampled, UNIFORM_CONSTANT, sampled),
        op('Variable', p_sampled, u_tex, UNIFORM_CONSTANT), op('Variable', p_in4, v_color, INPUT), op('Variable', p_in3, v_uvk, INPUT), op('Variable', p_out4, o_color, OUTPUT),
        op('Function', void, main, 0, fn), op('Label', label),
        op('Load', vec3, uvk, v_uvk), op('VectorShuffle', vec2, uv, uvk, uvk, 0, 1), op('Load', sampled, tex, u_tex), op('ImageSampleImplicitLod', vec4, texel, tex, uv),
        op('CompositeExtract', flt, k, uvk, 2), op('CompositeConstruct', vec4, kkkk, k, k, k, k), op('Load', vec4, color, v_color),
        op('ExtInst', vec4, mixed, glsl, 46, color, texel, kkkk), op('Store', o_color, mixed),
        op('Return'), op('FunctionEnd')])


def c_array(name, words):
    lines = ['static const uint32_t %s[%d] = {' % (name, len(words))]
    for i in range(0, len(words), 8): lines.append('    ' + ' '.join('0x%08x,' % w for w in words[i:i + 8]))
    lines.append('};')
    return '\n'.join(lines)


if __name__ == '__main__':
    print('/* generated by tests/wine/wgspv.py (hand-assembled SPIR-V 1.0) */')
    print(c_array('wg_vertex_spv', vertex())); print(c_array('wg_fragment_spv', fragment()))
