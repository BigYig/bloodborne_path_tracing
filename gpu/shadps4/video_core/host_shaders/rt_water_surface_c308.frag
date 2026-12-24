#version 450
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's water pixel shader PS c3080cd2 (the Research Hall's pools) with its colour
// output replaced, as rt_water_surface.frag is for PS e3021062. It is the same shader with one
// more normal map (fs_img4) blended into the ripple normal by a vertex weight. It must match the
// recompiler's interface for that shader: regenerate it from
// user/cache/CUSA03173/0x00000000c3080cd2_0.spv (spirv-cross -V, then the output lines below)
// when the recompiler's bindings change.
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : require
#extension GL_EXT_shader_8bit_storage : require
#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require
#extension GL_EXT_shader_16bit_storage : require
#if defined(GL_ARB_gpu_shader_int64)
#extension GL_ARB_gpu_shader_int64 : require
#else
#error No extension available for 64-bit integers.
#endif
#extension GL_EXT_fragment_shader_barycentric : require
#extension GL_KHR_shader_subgroup_quad : require

struct full_result_i32x2
{
    int _m0;
    int _m1;
};

struct full_result_u32x2
{
    uint _m0;
    uint _m1;
};

struct frexp_result_f32
{
    float _m0;
    int _m1;
};

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1
{
    uint data[];
} ssbo_1_1;

layout(set = 0, binding = 1, std430) readonly buffer ssbo_2
{
    uint data[];
} ssbo_2_1;

layout(set = 0, binding = 2, std430) readonly buffer ssbo_3
{
    uint data[];
} ssbo_3_1;

layout(set = 0, binding = 3, std430) readonly buffer ssbo_4
{
    uint data[];
} ssbo_4_1;

layout(set = 0, binding = 3, std430) readonly buffer ssbo_4_2
{
    float data[];
} ssbo_4_3;

layout(set = 0, binding = 3, std430) readonly buffer ssbo_4_4
{
    uint16_t data[];
} ssbo_4_5;

layout(set = 0, binding = 3, std430) readonly buffer ssbo_4_6
{
    uint8_t data[];
} ssbo_4_7;

layout(set = 0, binding = 4, std430) readonly buffer ssbo_5
{
    uint data[];
} ssbo_5_1;

layout(set = 0, binding = 4, std430) readonly buffer ssbo_5_2
{
    float data[];
} ssbo_5_3;

layout(set = 0, binding = 4, std430) readonly buffer ssbo_5_4
{
    uint16_t data[];
} ssbo_5_5;

layout(set = 0, binding = 4, std430) readonly buffer ssbo_5_6
{
    uint8_t data[];
} ssbo_5_7;

layout(set = 0, binding = 5, std430) readonly buffer ssbo_6
{
    uint data[];
} ssbo_6_1;

layout(set = 0, binding = 6, std430) readonly buffer ssbo_7
{
    uint data[];
} ssbo_7_1;

layout(set = 0, binding = 7, std430) readonly buffer ssbo_8
{
    uint data[];
} ssbo_8_1;

layout(set = 0, binding = 7, std430) readonly buffer ssbo_8_2
{
    float data[];
} ssbo_8_3;

layout(set = 0, binding = 7, std430) readonly buffer ssbo_8_4
{
    uint16_t data[];
} ssbo_8_5;

layout(set = 0, binding = 7, std430) readonly buffer ssbo_8_6
{
    uint8_t data[];
} ssbo_8_7;

layout(set = 0, binding = 8, std430) readonly buffer ssbo_9
{
    uint data[];
} ssbo_9_1;

layout(push_constant, std430) uniform AuxData
{
    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    uvec4 ud_regs0;
    uvec4 ud_regs1;
    uvec4 ud_regs2;
    uvec4 ud_regs3;
    uvec4 buf_offsets0;
    uvec4 buf_offsets1;
    uvec2 buf_offsets2;
    uint motion_param;
    uint scene_size;
} push_data;

layout(set = 0, binding = 9) uniform texture2D fs_img0;
layout(set = 0, binding = 10) uniform texture2D fs_img1;
layout(set = 0, binding = 11) uniform texture2D fs_img2;
layout(set = 0, binding = 12) uniform texture2D fs_img3;
layout(set = 0, binding = 13) uniform texture2D fs_img4;
layout(set = 0, binding = 14) uniform texture2D fs_img5;
layout(set = 0, binding = 15) uniform texture2D fs_img6;
layout(set = 0, binding = 16) uniform texture2D fs_img7;
layout(set = 0, binding = 17) uniform texture2D fs_img8;
layout(set = 0, binding = 18) uniform texture2D fs_img9;
layout(set = 0, binding = 19) uniform texture2D fs_img10;
layout(set = 0, binding = 20) uniform texture2D fs_img11;
layout(set = 0, binding = 21) uniform texture2D fs_img12;
layout(set = 0, binding = 22) uniform texture2D fs_img13;
layout(set = 0, binding = 23) uniform texture2D fs_img14;
layout(set = 0, binding = 24) uniform sampler fs_samp0;
layout(set = 0, binding = 25) uniform sampler fs_samp1;
layout(set = 0, binding = 26) uniform sampler fs_samp2;
layout(set = 0, binding = 27) uniform samplerShadow fs_samp3;
layout(set = 0, binding = 28) uniform sampler fs_samp4;
layout(set = 0, binding = 29) uniform sampler fs_samp5;

layout(location = 0) pervertexEXT in vec4 fs_in_attr0_p[3];
layout(location = 1) pervertexEXT in vec4 fs_in_attr1_p[3];
layout(location = 4) pervertexEXT in vec4 fs_in_attr2_p[3];
layout(location = 5) pervertexEXT in vec4 fs_in_attr3_p[3];
layout(location = 7) pervertexEXT in vec4 fs_in_attr4_p[3];
layout(location = 8) pervertexEXT in vec4 fs_in_attr5_p[3];
layout(location = 9) pervertexEXT in vec4 fs_in_attr6_p[3];
layout(location = 0) out vec4 frag_color0;

void main()
{
    uint buf0_dword_off = bitfieldExtract(push_data.buf_offsets0.x, int(0u), int(8u)) >> 2u;
    uint buf1_dword_off = bitfieldExtract(push_data.buf_offsets0.x, int(8u), int(8u)) >> 2u;
    uint buf2_dword_off = bitfieldExtract(push_data.buf_offsets0.x, int(16u), int(8u)) >> 2u;
    uint buf3_off = bitfieldExtract(push_data.buf_offsets0.x, int(24u), int(8u));
    uint buf3_dword_off = buf3_off >> 2u;
    uint buf4_off = bitfieldExtract(push_data.buf_offsets0.y, int(0u), int(8u));
    uint buf4_dword_off = buf4_off >> 2u;
    uint buf5_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(8u), int(8u)) >> 2u;
    uint buf6_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(16u), int(8u)) >> 2u;
    uint buf7_off = bitfieldExtract(push_data.buf_offsets0.y, int(24u), int(8u));
    uint buf7_dword_off = buf7_off >> 2u;
    uint buf8_dword_off = bitfieldExtract(push_data.buf_offsets0.z, int(0u), int(8u)) >> 2u;
    uint _187 = uint(gl_FrontFacing);
    uint _189 = 36u + buf0_dword_off;
    precise float _264 = fs_in_attr3_p[1u].z - fs_in_attr3_p[0u].z;
    precise float _271 = fs_in_attr3_p[1u].w - fs_in_attr3_p[0u].w;
    precise float _277 = fs_in_attr3_p[1u].x - fs_in_attr3_p[0u].x;
    precise float _283 = fs_in_attr3_p[2u].z - fs_in_attr3_p[0u].z;
    precise float _284 = fma(_283, gl_BaryCoordEXT.z, fma(_264, gl_BaryCoordEXT.y, fs_in_attr3_p[0u].z));
    precise float _289 = fs_in_attr3_p[2u].w - fs_in_attr3_p[0u].w;
    precise float _290 = fma(_289, gl_BaryCoordEXT.z, fma(_271, gl_BaryCoordEXT.y, fs_in_attr3_p[0u].w));
    precise float _295 = fs_in_attr3_p[1u].y - fs_in_attr3_p[0u].y;
    float _297 = uintBitsToFloat(ssbo_1_1.data[_189]);
    precise float _302 = fs_in_attr3_p[2u].x - fs_in_attr3_p[0u].x;
    precise float _303 = fma(_302, gl_BaryCoordEXT.z, fma(_277, gl_BaryCoordEXT.y, fs_in_attr3_p[0u].x));
    precise float _308 = fs_in_attr3_p[2u].y - fs_in_attr3_p[0u].y;
    precise float _309 = fma(_308, gl_BaryCoordEXT.z, fma(_295, gl_BaryCoordEXT.y, fs_in_attr3_p[0u].y));
    precise float _311 = uintBitsToFloat(ssbo_2_1.data[66u + buf1_dword_off]) * _297;
    precise float _312 = _311 + _284;
    precise float _314 = uintBitsToFloat(ssbo_2_1.data[67u + buf1_dword_off]) * _297;
    precise float _315 = _314 + _290;
    precise float _322 = fs_in_attr6_p[1u].x - fs_in_attr6_p[0u].x;
    precise float _328 = fs_in_attr6_p[1u].y - fs_in_attr6_p[0u].y;
    precise float _331 = uintBitsToFloat(ssbo_2_1.data[64u + buf1_dword_off]) * _297;
    precise float _332 = _331 + _303;
    precise float _334 = uintBitsToFloat(ssbo_2_1.data[65u + buf1_dword_off]) * _297;
    precise float _335 = _334 + _309;
    precise float _339 = uintBitsToFloat(ssbo_3_1.data[40u + buf2_dword_off]) * _312;
    precise float _340 = _339 + uintBitsToFloat(ssbo_3_1.data[42u + buf2_dword_off]);
    precise float _342 = uintBitsToFloat(ssbo_3_1.data[41u + buf2_dword_off]) * _315;
    precise float _343 = _342 + uintBitsToFloat(ssbo_3_1.data[43u + buf2_dword_off]);
    precise float _348 = fs_in_attr6_p[2u].x - fs_in_attr6_p[0u].x;
    precise float _354 = fs_in_attr6_p[2u].y - fs_in_attr6_p[0u].y;
    precise float _357 = uintBitsToFloat(ssbo_3_1.data[12u + buf2_dword_off]) * _332;
    precise float _358 = _357 + uintBitsToFloat(ssbo_3_1.data[14u + buf2_dword_off]);
    precise float _360 = uintBitsToFloat(ssbo_3_1.data[13u + buf2_dword_off]) * _335;
    precise float _361 = _360 + uintBitsToFloat(ssbo_3_1.data[15u + buf2_dword_off]);
    precise float _363 = uintBitsToFloat(ssbo_2_1.data[72u + buf1_dword_off]) * _297;
    precise float _364 = _363 + fma(_348, gl_BaryCoordEXT.z, fma(_322, gl_BaryCoordEXT.y, fs_in_attr6_p[0u].x));
    precise float _366 = uintBitsToFloat(ssbo_2_1.data[73u + buf1_dword_off]) * _297;
    precise float _367 = _366 + fma(_354, gl_BaryCoordEXT.z, fma(_328, gl_BaryCoordEXT.y, fs_in_attr6_p[0u].y));
    vec4 _374 = texture(sampler2D(fs_img0, fs_samp0), vec2(_340, _343));
    precise float _379 = uintBitsToFloat(ssbo_3_1.data[64u + buf2_dword_off]) * _364;
    precise float _380 = _379 + uintBitsToFloat(ssbo_3_1.data[66u + buf2_dword_off]);
    precise float _382 = uintBitsToFloat(ssbo_3_1.data[65u + buf2_dword_off]) * _367;
    precise float _383 = _382 + uintBitsToFloat(ssbo_3_1.data[67u + buf2_dword_off]);
    vec4 _388 = texture(sampler2D(fs_img1, fs_samp0), vec2(_358, _361));
    vec4 _396 = texture(sampler2D(fs_img2, fs_samp0), vec2(_380, _383));
    precise float _404 = fs_in_attr0_p[1u].z - fs_in_attr0_p[0u].z;
    precise float _410 = fs_in_attr1_p[1u].z - fs_in_attr1_p[0u].z;
    precise float _416 = fs_in_attr0_p[1u].y - fs_in_attr0_p[0u].y;
    precise float _422 = fs_in_attr0_p[2u].z - fs_in_attr0_p[0u].z;
    precise float _423 = fma(_422, gl_BaryCoordEXT.z, fma(_404, gl_BaryCoordEXT.y, fs_in_attr0_p[0u].z));
    precise float _428 = fs_in_attr1_p[1u].y - fs_in_attr1_p[0u].y;
    precise float _434 = fs_in_attr1_p[2u].z - fs_in_attr1_p[0u].z;
    precise float _435 = fma(_434, gl_BaryCoordEXT.z, fma(_410, gl_BaryCoordEXT.y, fs_in_attr1_p[0u].z));
    precise float _440 = fs_in_attr0_p[1u].x - fs_in_attr0_p[0u].x;
    precise float _446 = fs_in_attr0_p[2u].y - fs_in_attr0_p[0u].y;
    precise float _447 = fma(_446, gl_BaryCoordEXT.z, fma(_416, gl_BaryCoordEXT.y, fs_in_attr0_p[0u].y));
    precise float _451 = _423 * _423;
    precise float _457 = fs_in_attr1_p[1u].x - fs_in_attr1_p[0u].x;
    precise float _463 = fs_in_attr1_p[2u].y - fs_in_attr1_p[0u].y;
    precise float _464 = fma(_463, gl_BaryCoordEXT.z, fma(_428, gl_BaryCoordEXT.y, fs_in_attr1_p[0u].y));
    precise float _468 = _435 * _435;
    precise float _474 = fs_in_attr0_p[2u].x - fs_in_attr0_p[0u].x;
    precise float _475 = fma(_474, gl_BaryCoordEXT.z, fma(_440, gl_BaryCoordEXT.y, fs_in_attr0_p[0u].x));
    precise float _476 = _447 * _447;
    precise float _477 = _476 + (((_423 == 0.0) || (_423 == 0.0)) ? 0.0 : _451);
    precise float _482 = fs_in_attr1_p[2u].x - fs_in_attr1_p[0u].x;
    precise float _483 = fma(_482, gl_BaryCoordEXT.z, fma(_457, gl_BaryCoordEXT.y, fs_in_attr1_p[0u].x));
    precise float _484 = _464 * _464;
    precise float _485 = _484 + (((_435 == 0.0) || (_435 == 0.0)) ? 0.0 : _468);
    precise float _486 = _475 * _475;
    precise float _487 = _486 + _477;
    precise float _488 = _483 * _483;
    precise float _489 = _488 + _485;
    float _490 = inversesqrt(_487);
    float _491 = inversesqrt(_489);
    precise float _495 = _475 * _490;
    float _496 = ((_475 == 0.0) || (_490 == 0.0)) ? 0.0 : _495;
    precise float _500 = _447 * _490;
    float _501 = ((_447 == 0.0) || (_490 == 0.0)) ? 0.0 : _500;
    precise float _505 = _423 * _490;
    float _506 = ((_423 == 0.0) || (_490 == 0.0)) ? 0.0 : _505;
    precise float _510 = _483 * _491;
    float _511 = ((_483 == 0.0) || (_491 == 0.0)) ? 0.0 : _510;
    precise float _515 = _464 * _491;
    float _516 = ((_464 == 0.0) || (_491 == 0.0)) ? 0.0 : _515;
    precise float _520 = _435 * _491;
    float _521 = ((_435 == 0.0) || (_491 == 0.0)) ? 0.0 : _520;
    precise float _523 = 1.0 - _374.z;
    precise float _525 = (-_388.z) * _523;
    precise float _526 = _525 + _523;
    precise float _527 = 1.0 - _526;
    precise float _528 = 1.0 - _396.z;
    precise float _530 = (-_527) * _528;
    precise float _531 = _530 + _528;
    precise float _536 = fs_in_attr2_p[1u].z - fs_in_attr2_p[0u].z;
    precise float _542 = fs_in_attr4_p[1u].w - fs_in_attr4_p[0u].w;
    precise float _544 = 1.0 - _531;
    precise float _549 = fs_in_attr2_p[2u].z - fs_in_attr2_p[0u].z;
    precise float _555 = fs_in_attr4_p[1u].x - fs_in_attr4_p[0u].x;
    precise float _561 = fs_in_attr4_p[2u].w - fs_in_attr4_p[0u].w;
    precise float _562 = fma(_561, gl_BaryCoordEXT.z, fma(_542, gl_BaryCoordEXT.y, fs_in_attr4_p[0u].w));
    precise float _567 = fs_in_attr4_p[1u].y - fs_in_attr4_p[0u].y;
    precise float _573 = fs_in_attr1_p[1u].w - fs_in_attr1_p[0u].w;
    precise float _575 = _506 * _516;
    precise float _576 = _496 * _521;
    precise float _577 = _501 * _511;
    precise float _578 = _544 * _544;
    precise float _579 = 1.0 - fma(_549, gl_BaryCoordEXT.z, fma(_536, gl_BaryCoordEXT.y, fs_in_attr2_p[0u].z));
    precise float _584 = fs_in_attr4_p[2u].x - fs_in_attr4_p[0u].x;
    precise float _590 = fs_in_attr4_p[2u].y - fs_in_attr4_p[0u].y;
    float _592 = 1.0 / _562;
    precise float _597 = fs_in_attr1_p[2u].w - fs_in_attr1_p[0u].w;
    precise float _598 = fma(_597, gl_BaryCoordEXT.z, fma(_573, gl_BaryCoordEXT.y, fs_in_attr1_p[0u].w));
    precise float _600 = _501 * _521;
    precise float _601 = _600 + (-_575);
    precise float _603 = _506 * _511;
    precise float _604 = _603 + (-_576);
    precise float _606 = _496 * _516;
    precise float _607 = _606 + (-_577);
    precise float _609 = (-_578) * _579;
    precise float _610 = _609 + _579;
    precise float _611 = fma(_584, gl_BaryCoordEXT.z, fma(_555, gl_BaryCoordEXT.y, fs_in_attr4_p[0u].x)) * _592;
    precise float _612 = fma(_590, gl_BaryCoordEXT.z, fma(_567, gl_BaryCoordEXT.y, fs_in_attr4_p[0u].y)) * _592;
    precise float _613 = _598 * _601;
    precise float _614 = _598 * _604;
    precise float _615 = _598 * _607;
    precise float _616 = 1.0 - _610;
    precise float _618 = fma(0.5, _611, 0.5);
    precise float _620 = fma(-0.5, _612, 0.5);
    bool _621 = 0u == _187;
    uint _626;
    if (_621)
    {
        _626 = floatBitsToUint(max(-_496, -_496));
    }
    else
    {
        _626 = _187;
    }
    float _633;
    float _634;
    if (_621)
    {
        _633 = max(-_506, -_506);
        _634 = max(-_501, -_501);
    }
    else
    {
        _633 = _501;
        _634 = _506;
    }
    float _637;
    float _638;
    uint _639;
    if (!_621)
    {
        _637 = _634;
        _638 = _633;
        _639 = floatBitsToUint(_496);
    }
    else
    {
        _637 = _633;
        _638 = _634;
        _639 = _626;
    }
    precise float _703 = fs_in_attr4_p[1u].z - fs_in_attr4_p[0u].z;
    precise float _709 = fs_in_attr4_p[2u].z - fs_in_attr4_p[0u].z;
    precise float _711 = fma(_709, gl_BaryCoordEXT.z, fma(_703, gl_BaryCoordEXT.y, fs_in_attr4_p[0u].z)) * _592;
    precise float _727 = uintBitsToFloat(ssbo_4_1.data[50u + buf3_dword_off]) * _711;
    precise float _728 = _727 + uintBitsToFloat(ssbo_4_1.data[51u + buf3_dword_off]);
    precise float _730 = uintBitsToFloat(ssbo_4_1.data[46u + buf3_dword_off]) * _711;
    precise float _731 = _730 + uintBitsToFloat(ssbo_4_1.data[47u + buf3_dword_off]);
    precise float _733 = uintBitsToFloat(ssbo_4_1.data[49u + buf3_dword_off]) * _612;
    precise float _734 = _733 + _728;
    precise float _736 = uintBitsToFloat(ssbo_4_1.data[45u + buf3_dword_off]) * _612;
    precise float _737 = _736 + _731;
    precise float _739 = uintBitsToFloat(ssbo_4_1.data[48u + buf3_dword_off]) * _611;
    precise float _740 = _739 + _734;
    precise float _742 = uintBitsToFloat(ssbo_4_1.data[44u + buf3_dword_off]) * _611;
    precise float _743 = _742 + _737;
    float _744 = 1.0 / _740;
    precise float _753 = _743 * _744;
    float _767 = uintBitsToFloat(ssbo_4_1.data[6u + buf3_dword_off]);
    precise float _768 = _767 * 0.0;
    precise float _769 = _768 + _618;
    float _770 = uintBitsToFloat(ssbo_4_1.data[7u + buf3_dword_off]);
    precise float _772 = _770 * 2.0;
    precise float _773 = _772 + _620;
    uint _774 = ((floatBitsToUint((_753 > uintBitsToFloat(ssbo_4_1.data[176u + buf3_dword_off])) ? 1.4012984643248170709237295832899e-45 : 0.0) + uint(_753 > uintBitsToFloat(ssbo_4_1.data[177u + buf3_dword_off]))) + uint(_753 > uintBitsToFloat(ssbo_4_1.data[178u + buf3_dword_off]))) << 2u;
    precise float _775 = _767 * 2.0;
    precise float _776 = _775 + _618;
    precise float _777 = _770 * 0.0;
    precise float _778 = _777 + _620;
    vec4 _789 = texture(sampler2D(fs_img3, fs_samp1), vec2(_618, _620));
    float _790 = _789.x;
    vec4 _795 = texture(sampler2D(fs_img3, fs_samp1), vec2(_769, _773));
    float _796 = _795.x;
    vec4 _803 = texture(sampler2D(fs_img3, fs_samp1), vec2(_776, _778));
    float _804 = _803.x;
    uint _807 = ((_774 + 28u) * 4u) + buf3_dword_off;
    vec4 _824 = vec4(vec4(ssbo_4_3.data[_807], ssbo_4_3.data[_807 + 1u], ssbo_4_3.data[_807 + 2u], ssbo_4_3.data[_807 + 3u]));
    vec4 _826 = vec4(_824.x, _824.y, _824.z, _824.w);
    uint _832 = ((_774 + 29u) * 4u) + buf3_dword_off;
    vec4 _849 = vec4(vec4(ssbo_4_3.data[_832], ssbo_4_3.data[_832 + 1u], ssbo_4_3.data[_832 + 2u], ssbo_4_3.data[_832 + 3u]));
    vec4 _850 = vec4(_849.x, _849.y, _849.z, _849.w);
    uint _856 = ((_774 + 31u) * 4u) + buf3_dword_off;
    vec4 _873 = vec4(vec4(ssbo_4_3.data[_856], ssbo_4_3.data[_856 + 1u], ssbo_4_3.data[_856 + 2u], ssbo_4_3.data[_856 + 3u]));
    vec4 _874 = vec4(_873.x, _873.y, _873.z, _873.w);
    precise float _883 = fs_in_attr6_p[1u].z - fs_in_attr6_p[0u].z;
    precise float _889 = fs_in_attr6_p[1u].w - fs_in_attr6_p[0u].w;
    uint _892 = ((_774 + 30u) * 4u) + buf3_dword_off;
    vec4 _909 = vec4(vec4(ssbo_4_3.data[_892], ssbo_4_3.data[_892 + 1u], ssbo_4_3.data[_892 + 2u], ssbo_4_3.data[_892 + 3u]));
    vec4 _910 = vec4(_909.x, _909.y, _909.z, _909.w);
    precise float _919 = fs_in_attr6_p[2u].z - fs_in_attr6_p[0u].z;
    precise float _925 = fs_in_attr6_p[2u].w - fs_in_attr6_p[0u].w;
    vec4 _931 = texture(sampler2D(fs_img4, fs_samp1), vec2(fma(_919, gl_BaryCoordEXT.z, fma(_883, gl_BaryCoordEXT.y, fs_in_attr6_p[0u].z)), fma(_925, gl_BaryCoordEXT.z, fma(_889, gl_BaryCoordEXT.y, fs_in_attr6_p[0u].w))));
    precise float _939 = fs_in_attr5_p[1u].z - fs_in_attr5_p[0u].z;
    precise float _945 = fs_in_attr5_p[2u].z - fs_in_attr5_p[0u].z;
    precise float _946 = fma(_945, gl_BaryCoordEXT.z, fma(_939, gl_BaryCoordEXT.y, fs_in_attr5_p[0u].z));
    precise float _951 = fs_in_attr5_p[1u].y - fs_in_attr5_p[0u].y;
    precise float _957 = fs_in_attr5_p[1u].x - fs_in_attr5_p[0u].x;
    precise float _963 = fs_in_attr5_p[2u].y - fs_in_attr5_p[0u].y;
    precise float _964 = fma(_963, gl_BaryCoordEXT.z, fma(_951, gl_BaryCoordEXT.y, fs_in_attr5_p[0u].y));
    uint _968 = floatBitsToUint(max(-_946, -_946));
    precise float _973 = fs_in_attr5_p[2u].x - fs_in_attr5_p[0u].x;
    precise float _974 = fma(_973, gl_BaryCoordEXT.z, fma(_957, gl_BaryCoordEXT.y, fs_in_attr5_p[0u].x));
    precise float _975 = _388.x + _374.x;
    uint _979 = floatBitsToUint(max(-_964, -_964));
    precise float _1009 = _388.y + _374.y;
    precise float _1010 = _396.x + _975;
    uint _1014 = floatBitsToUint(max(-_974, -_974));
    float _1019 = uintBitsToFloat(subgroupQuadBroadcast(_968, 0u));
    precise float _1020 = uintBitsToFloat(subgroupQuadBroadcast(_968, 2u)) - _1019;
    precise float _1021 = _396.y + _1009;
    precise float _1023 = fma(2.0, _1010, -3.0);
    precise float _1027 = uintBitsToFloat(subgroupQuadBroadcast(_968, 1u)) - _1019;
    float _1030 = uintBitsToFloat(subgroupQuadBroadcast(_979, 0u));
    precise float _1031 = uintBitsToFloat(subgroupQuadBroadcast(_979, 2u)) - _1030;
    precise float _1035 = _1020 * _1020;
    precise float _1037 = fma(2.0, _1021, -3.0);
    precise float _1038 = _1023 * _1023;
    precise float _1041 = uintBitsToFloat(subgroupQuadBroadcast(_979, 1u)) - _1030;
    float _1043 = uintBitsToFloat(subgroupQuadBroadcast(_1014, 0u));
    precise float _1044 = uintBitsToFloat(subgroupQuadBroadcast(_1014, 2u)) - _1043;
    precise float _1048 = _1027 * _1027;
    precise float _1050 = _1020 * _1020;
    precise float _1051 = _1031 * _1031;
    precise float _1052 = _1051 + (((_1020 == 0.0) || (_1020 == 0.0)) ? 0.0 : _1035);
    precise float _1056 = _615 * _615;
    precise float _1058 = _1037 * _1037;
    precise float _1059 = _1058 + _1038;
    precise float _1062 = uintBitsToFloat(subgroupQuadBroadcast(_1014, 1u)) - _1043;
    precise float _1063 = _1027 * _1027;
    precise float _1064 = _1041 * _1041;
    precise float _1065 = _1064 + (((_1027 == 0.0) || (_1027 == 0.0)) ? 0.0 : _1048);
    precise float _1066 = _1031 * _1031;
    precise float _1067 = _1066 + _1050;
    precise float _1068 = _1044 * _1044;
    precise float _1069 = _1068 + _1052;
    precise float _1070 = _614 * _614;
    precise float _1071 = _1070 + (((_615 == 0.0) || (_615 == 0.0)) ? 0.0 : _1056);
    precise float _1072 = 1.0 - clamp(_1059, 0.0, 1.0);
    precise float _1073 = _1041 * _1041;
    precise float _1074 = _1073 + _1063;
    precise float _1075 = _1062 * _1062;
    precise float _1076 = _1075 + _1065;
    precise float _1077 = _1044 * _1044;
    precise float _1078 = _1077 + _1067;
    float _1079 = inversesqrt(_1069);
    precise float _1109 = _613 * _613;
    precise float _1110 = _1109 + _1071;
    float _1111 = sqrt(_1072);
    precise float _1112 = _1062 * _1062;
    precise float _1113 = _1112 + _1074;
    float _1114 = inversesqrt(_1076);
    bool _1115 = _1078 > 0.0;
    precise float _1119 = _1020 * _1079;
    float _1125 = inversesqrt(_1110);
    precise float _1126 = _637 * _1111;
    precise float _1127 = _790 - _796;
    bool _1128 = _1113 > 0.0;
    precise float _1132 = _1027 * _1114;
    precise float _1137 = _1031 * _1079;
    precise float _1141 = _303 * uintBitsToFloat(ssbo_3_1.data[8u + buf2_dword_off]);
    precise float _1142 = _1141 + uintBitsToFloat(ssbo_3_1.data[10u + buf2_dword_off]);
    precise float _1144 = _309 * uintBitsToFloat(ssbo_3_1.data[9u + buf2_dword_off]);
    precise float _1145 = _1144 + uintBitsToFloat(ssbo_3_1.data[11u + buf2_dword_off]);
    precise float _1147 = _284 * uintBitsToFloat(ssbo_3_1.data[36u + buf2_dword_off]);
    precise float _1148 = _1147 + uintBitsToFloat(ssbo_3_1.data[38u + buf2_dword_off]);
    precise float _1150 = _290 * uintBitsToFloat(ssbo_3_1.data[37u + buf2_dword_off]);
    precise float _1151 = _1150 + uintBitsToFloat(ssbo_3_1.data[39u + buf2_dword_off]);
    precise float _1155 = _615 * _1125;
    float _1156 = ((_615 == 0.0) || (_1125 == 0.0)) ? 0.0 : _1155;
    precise float _1157 = _638 * _1111;
    precise float _1158 = _521 * _1037;
    precise float _1159 = _1158 + _1126;
    precise float _1160 = _790 - _804;
    precise float _1161 = _790 + _804;
    precise float _1165 = _1041 * _1114;
    precise float _1171 = _1044 * _1079;
    precise float _1174 = (_1115 ? (((_1020 == 0.0) || (_1079 == 0.0)) ? 0.0 : _1119) : 0.0) * _1127;
    vec4 _1179 = texture(sampler2D(fs_img5, fs_samp2), vec2(_1142, _1145));
    float _1180 = _1179.x;
    precise float _1204 = _614 * _1125;
    float _1205 = ((_614 == 0.0) || (_1125 == 0.0)) ? 0.0 : _1204;
    precise float _1207 = uintBitsToFloat(_639) * _1111;
    precise float _1208 = _516 * _1037;
    precise float _1209 = _1208 + _1157;
    precise float _1210 = _1156 * _1023;
    precise float _1211 = _1210 + _1159;
    precise float _1212 = _796 + _1161;
    precise float _1216 = _1062 * _1114;
    precise float _1221 = (_1128 ? (((_1027 == 0.0) || (_1114 == 0.0)) ? 0.0 : _1132) : 0.0) * _1160;
    precise float _1222 = _1221 + _1174;
    precise float _1226 = _613 * _1125;
    float _1227 = ((_613 == 0.0) || (_1125 == 0.0)) ? 0.0 : _1226;
    precise float _1228 = _511 * _1037;
    precise float _1229 = _1228 + _1207;
    precise float _1230 = _1205 * _1023;
    precise float _1231 = _1230 + _1209;
    precise float _1235 = _1211 * _1211;
    precise float _1238 = _1212 * 0.6639003753662109375;
    precise float _1240 = _1238 + (-1.0);
    precise float _1242 = (_1115 ? (((_1044 == 0.0) || (_1079 == 0.0)) ? 0.0 : _1171) : 0.0) * _1127;
    precise float _1243 = (_1128 ? (((_1041 == 0.0) || (_1114 == 0.0)) ? 0.0 : _1165) : 0.0) * _1160;
    precise float _1244 = _1243 + fma(_1115 ? (((_1031 == 0.0) || (_1079 == 0.0)) ? 0.0 : _1137) : 0.0, _1127, 1.0);
    precise float _1248 = _1222 * _1222;
    precise float _1250 = _1227 * _1023;
    precise float _1251 = _1250 + _1229;
    precise float _1252 = _1231 * _1231;
    precise float _1253 = _1252 + (((_1211 == 0.0) || (_1211 == 0.0)) ? 0.0 : _1235);
    precise float _1256 = (-abs(_1240)) + 1.0;
    precise float _1257 = (_1128 ? (((_1062 == 0.0) || (_1114 == 0.0)) ? 0.0 : _1216) : 0.0) * _1160;
    precise float _1258 = _1257 + _1242;
    precise float _1259 = _1244 * _1244;
    precise float _1260 = _1259 + (((_1222 == 0.0) || (_1222 == 0.0)) ? 0.0 : _1248);
    precise float _1269 = fs_in_attr0_p[1u].w - fs_in_attr0_p[0u].w;
    precise float _1271 = _826.z * _711;
    precise float _1272 = _1271 + _826.w;
    precise float _1273 = _850.z * _711;
    precise float _1274 = _1273 + _850.w;
    precise float _1275 = _874.z * _711;
    precise float _1276 = _1275 + _874.w;
    precise float _1277 = _1251 * _1251;
    precise float _1278 = _1277 + _1253;
    precise float _1281 = (-abs(_1240)) * _1256;
    precise float _1282 = _1281 + _1256;
    precise float _1283 = _1258 * _1258;
    precise float _1284 = _1283 + _1260;
    precise float _1286 = _303 * uintBitsToFloat(ssbo_3_1.data[4u + buf2_dword_off]);
    precise float _1287 = _1286 + uintBitsToFloat(ssbo_3_1.data[6u + buf2_dword_off]);
    precise float _1289 = _309 * uintBitsToFloat(ssbo_3_1.data[5u + buf2_dword_off]);
    precise float _1290 = _1289 + uintBitsToFloat(ssbo_3_1.data[7u + buf2_dword_off]);
    precise float _1292 = _284 * uintBitsToFloat(ssbo_3_1.data[32u + buf2_dword_off]);
    precise float _1293 = _1292 + uintBitsToFloat(ssbo_3_1.data[34u + buf2_dword_off]);
    precise float _1295 = _290 * uintBitsToFloat(ssbo_3_1.data[33u + buf2_dword_off]);
    precise float _1296 = _1295 + uintBitsToFloat(ssbo_3_1.data[35u + buf2_dword_off]);
    precise float _1301 = fs_in_attr0_p[2u].w - fs_in_attr0_p[0u].w;
    precise float _1303 = _910.z * _711;
    precise float _1304 = _1303 + _910.w;
    precise float _1305 = _826.y * _612;
    precise float _1306 = _1305 + _1272;
    precise float _1307 = _850.y * _612;
    precise float _1308 = _1307 + _1274;
    precise float _1309 = _874.y * _612;
    precise float _1310 = _1309 + _1276;
    float _1311 = inversesqrt(_1278);
    precise float _1312 = 1.0 - _1282;
    float _1313 = inversesqrt(_1284);
    precise float _1315 = _910.y * _612;
    precise float _1316 = _1315 + _1304;
    precise float _1317 = _826.x * _611;
    precise float _1318 = _1317 + _1306;
    precise float _1319 = _850.x * _611;
    precise float _1320 = _1319 + _1308;
    precise float _1321 = _874.x * _611;
    precise float _1322 = _1321 + _1310;
    vec4 _1327 = texture(sampler2D(fs_img7, fs_samp2), vec2(_1287, _1290));
    float _1328 = _1327.x;
    float _1329 = _1327.y;
    float _1330 = _1327.z;
    vec4 _1335 = texture(sampler2D(fs_img8, fs_samp2), vec2(_1293, _1296));
    float _1336 = _1335.x;
    float _1337 = _1335.y;
    float _1338 = _1335.z;
    precise float _1342 = _1211 * _1311;
    precise float _1347 = _1222 * _1313;
    precise float _1350 = (((_1222 == 0.0) || (_1313 == 0.0)) ? 0.0 : _1347) * 4.0;
    precise float _1351 = 1.0 - _1312;
    precise float _1352 = fma(2.0, _931.z, -1.0);
    uint _1353 = uint(fma(_1301, gl_BaryCoordEXT.z, fma(_1269, gl_BaryCoordEXT.y, fs_in_attr0_p[0u].w))) * 13u;
    precise float _1354 = _910.x * _611;
    precise float _1355 = _1354 + _1316;
    float _1356 = 1.0 / _1322;
    float _1357 = uintBitsToFloat(ssbo_4_1.data[75u + buf3_dword_off]);
    precise float _1358 = _1322 * _1357;
    precise float _1359 = _1358 + _1318;
    float _1361 = uintBitsToFloat(ssbo_4_1.data[74u + buf3_dword_off]);
    precise float _1362 = (-_1322) * _1361;
    precise float _1363 = _1362 + _1320;
    precise float _1364 = (((_1211 == 0.0) || (_1311 == 0.0)) ? 0.0 : _1342) * _1351;
    precise float _1365 = _1364 + _1350;
    precise float _1366 = fma(2.0, _931.y, -1.0);
    precise float _1370 = _1352 * _1352;
    precise float _1373 = _1322 * _1361;
    precise float _1374 = _1373 + _1318;
    precise float _1375 = _1322 * _1357;
    precise float _1376 = _1375 + _1320;
    precise float _1377 = _1355 * _1356;
    precise float _1378 = _1359 * _1356;
    precise float _1379 = _1363 * _1356;
    precise float _1383 = _1251 * _1311;
    precise float _1388 = _1231 * _1311;
    float _1389 = ((_1231 == 0.0) || (_1311 == 0.0)) ? 0.0 : _1388;
    precise float _1393 = _1258 * _1313;
    precise float _1395 = (((_1258 == 0.0) || (_1313 == 0.0)) ? 0.0 : _1393) * 4.0;
    precise float _1399 = _1365 * _1365;
    precise float _1401 = fma(2.0, _931.x, -1.0);
    precise float _1402 = _1366 * _1366;
    precise float _1403 = _1402 + (((_1352 == 0.0) || (_1352 == 0.0)) ? 0.0 : _1370);
    precise float _1404 = _1374 * _1356;
    precise float _1405 = _1376 * _1356;
    precise float _1407 = (-_1322) * _1361;
    precise float _1408 = _1407 + _1318;
    precise float _1410 = (-_1322) * _1357;
    precise float _1411 = _1410 + _1320;
    precise float _1419 = (((_1251 == 0.0) || (_1311 == 0.0)) ? 0.0 : _1383) * _1351;
    precise float _1420 = _1419 + _1395;
    precise float _1421 = _1389 * _1389;
    precise float _1422 = _1421 + (((_1365 == 0.0) || (_1365 == 0.0)) ? 0.0 : _1399);
    precise float _1423 = _1401 * _1401;
    precise float _1424 = _1423 + _1403;
    precise float _1425 = _1408 * _1356;
    precise float _1426 = _1411 * _1356;
    precise float _1428 = (-_1322) * _1357;
    precise float _1429 = _1428 + _1318;
    precise float _1430 = _1361 * _1322;
    precise float _1431 = _1430 + _1320;
    precise float _1447 = _1420 * _1420;
    precise float _1448 = _1447 + _1422;
    float _1449 = inversesqrt(_1424);
    precise float _1454 = fs_in_attr5_p[1u].w - fs_in_attr5_p[0u].w;
    precise float _1456 = _1429 * _1356;
    precise float _1457 = _1431 * _1356;
    float _1465 = inversesqrt(_1448);
    precise float _1469 = _1401 * _1449;
    precise float _1475 = fs_in_attr5_p[2u].w - fs_in_attr5_p[0u].w;
    precise float _1476 = fma(_1475, gl_BaryCoordEXT.z, fma(_1454, gl_BaryCoordEXT.y, fs_in_attr5_p[0u].w));
    precise float _1478 = 10.0 + _562;
    vec4 _1484 = vec4(ssbo_5_3.data[((_1353 + 12u) * 4u) + buf4_dword_off], 0.0, 0.0, 0.0);
    vec4 _1485 = vec4(_1484.x, _1484.y, _1484.z, _1484.x);
    float _1486 = _1485.x;
    precise float _1497 = _1420 * _1465;
    precise float _1499 = 1.0 - _1476;
    precise float _1500 = _1476 * (((_1401 == 0.0) || (_1449 == 0.0)) ? 0.0 : _1469);
    precise float _1502 = _1499 * (((_1420 == 0.0) || (_1465 == 0.0)) ? 0.0 : _1497);
    precise float _1503 = _1502 + _1500;
    precise float _1504 = 10.0 * (1.0 / _1478);
    precise float _1505 = _1503 * _1504;
    precise float _1506 = 1.0 - _620;
    precise float _1508 = _1505 * uintBitsToFloat(ssbo_2_1.data[78u + buf1_dword_off]);
    precise float _1509 = _1508 + _618;
    vec4 _1515 = vec4(ssbo_5_3.data[(((_1353 + 8u) * 4u) + 3u) + buf4_dword_off], 0.0, 0.0, 0.0);
    vec4 _1516 = vec4(_1515.x, _1515.y, _1515.z, _1515.x);
    float _1517 = _1516.x;
    vec4 _1522 = texture(sampler2D(fs_img10, fs_samp1), vec2(_1509, _1506));
    precise float _1526 = texture(sampler2D(fs_img6, fs_samp2), vec2(_1148, _1151)).x - _1180;
    precise float _1527 = _616 * _1526;
    precise float _1528 = _1527 + _1180;
    precise float _1532 = _1352 * _1449;
    precise float _1537 = _1365 * _1465;
    precise float _1566 = _946 * _946;
    precise float _1571 = _964 * _964;
    precise float _1572 = _1571 + (((_946 == 0.0) || (_946 == 0.0)) ? 0.0 : _1566);
    precise float _1573 = _974 * _974;
    precise float _1574 = _1573 + _1572;
    float _1575 = inversesqrt(_1574);
    float _1576 = uintBitsToFloat(ssbo_6_1.data[6u + buf5_dword_off]);
    precise float _1577 = _946 * _1575;
    precise float _1578 = _1577 + _1576;
    float _1580 = uintBitsToFloat(ssbo_6_1.data[2u + buf5_dword_off]);
    precise float _1581 = _946 * _1575;
    precise float _1582 = _1581 + _1580;
    float _1583 = uintBitsToFloat(ssbo_6_1.data[5u + buf5_dword_off]);
    precise float _1584 = _964 * _1575;
    precise float _1585 = _1584 + _1583;
    precise float _1589 = _1578 * _1578;
    precise float _1592 = uintBitsToFloat(ssbo_7_1.data[8u + buf6_dword_off]) * _1528;
    precise float _1595 = uintBitsToFloat(ssbo_4_1.data[42u + buf3_dword_off]) * _711;
    precise float _1596 = _1595 + uintBitsToFloat(ssbo_4_1.data[43u + buf3_dword_off]);
    float _1597 = uintBitsToFloat(ssbo_6_1.data[1u + buf5_dword_off]);
    precise float _1598 = _964 * _1575;
    precise float _1599 = _1598 + _1597;
    precise float _1603 = _1582 * _1582;
    float _1605 = uintBitsToFloat(ssbo_6_1.data[4u + buf5_dword_off]);
    precise float _1606 = _974 * _1575;
    precise float _1607 = _1606 + _1605;
    precise float _1608 = _1585 * _1585;
    precise float _1609 = _1608 + (((_1578 == 0.0) || (_1578 == 0.0)) ? 0.0 : _1589);
    precise float _1611 = 13.0 * _1592;
    precise float _1613 = uintBitsToFloat(ssbo_4_1.data[38u + buf3_dword_off]) * _711;
    precise float _1614 = _1613 + uintBitsToFloat(ssbo_4_1.data[39u + buf3_dword_off]);
    precise float _1616 = uintBitsToFloat(ssbo_4_1.data[41u + buf3_dword_off]) * _612;
    precise float _1617 = _1616 + _1596;
    float _1618 = uintBitsToFloat(ssbo_6_1.data[0u + buf5_dword_off]);
    precise float _1619 = _974 * _1575;
    precise float _1620 = _1619 + _1618;
    precise float _1621 = _1599 * _1599;
    precise float _1622 = _1621 + (((_1582 == 0.0) || (_1582 == 0.0)) ? 0.0 : _1603);
    precise float _1623 = _1607 * _1607;
    precise float _1624 = _1623 + _1609;
    precise float _1626 = 0.00390625 * _1611;
    precise float _1628 = uintBitsToFloat(ssbo_4_1.data[37u + buf3_dword_off]) * _612;
    precise float _1629 = _1628 + _1614;
    precise float _1631 = uintBitsToFloat(ssbo_4_1.data[40u + buf3_dword_off]) * _611;
    precise float _1632 = _1631 + _1617;
    precise float _1633 = _1620 * _1620;
    precise float _1634 = _1633 + _1622;
    float _1635 = inversesqrt(_1624);
    precise float _1639 = _946 * _1575;
    float _1640 = ((_946 == 0.0) || (_1575 == 0.0)) ? 0.0 : _1639;
    precise float _1644 = _1366 * _1449;
    precise float _1646 = _1476 * (((_1352 == 0.0) || (_1449 == 0.0)) ? 0.0 : _1532);
    float _1651 = exp2(_1626);
    precise float _1653 = uintBitsToFloat(ssbo_4_1.data[36u + buf3_dword_off]) * _611;
    precise float _1654 = _1653 + _1629;
    precise float _1655 = _1632 * _744;
    precise float _1656 = _753 * _753;
    float _1657 = inversesqrt(_1634);
    precise float _1661 = _1578 * _1635;
    float _1662 = ((_1578 == 0.0) || (_1635 == 0.0)) ? 0.0 : _1661;
    precise float _1719 = _964 * _1575;
    float _1720 = ((_964 == 0.0) || (_1575 == 0.0)) ? 0.0 : _1719;
    precise float _1724 = _1389 * _1465;
    precise float _1726 = _1476 * (((_1366 == 0.0) || (_1449 == 0.0)) ? 0.0 : _1644);
    precise float _1727 = _1499 * (((_1365 == 0.0) || (_1465 == 0.0)) ? 0.0 : _1537);
    precise float _1728 = _1727 + _1646;
    precise float _1729 = _1654 * _744;
    precise float _1730 = _1655 * _1655;
    precise float _1731 = _1730 + _1656;
    precise float _1735 = _1582 * _1657;
    float _1736 = ((_1582 == 0.0) || (_1657 == 0.0)) ? 0.0 : _1735;
    precise float _1740 = _1585 * _1635;
    float _1741 = ((_1585 == 0.0) || (_1635 == 0.0)) ? 0.0 : _1740;
    float _1742 = uintBitsToFloat(ssbo_6_1.data[3u + buf5_dword_off]);
    precise float _1744 = _1651 * 0.01000213623046875;
    precise float _1745 = _1744 + _1742;
    precise float _1746 = _1640 * _1662;
    precise float _1770 = _974 * _1575;
    float _1771 = ((_974 == 0.0) || (_1575 == 0.0)) ? 0.0 : _1770;
    precise float _1772 = _1499 * (((_1389 == 0.0) || (_1465 == 0.0)) ? 0.0 : _1724);
    precise float _1773 = _1772 + _1726;
    precise float _1774 = _1640 * _1728;
    precise float _1775 = _1729 * _1729;
    precise float _1776 = _1775 + _1731;
    precise float _1780 = _1599 * _1657;
    float _1781 = ((_1599 == 0.0) || (_1657 == 0.0)) ? 0.0 : _1780;
    precise float _1785 = _1607 * _1635;
    float _1786 = ((_1607 == 0.0) || (_1635 == 0.0)) ? 0.0 : _1785;
    precise float _1787 = _1728 * _1736;
    precise float _1788 = _1728 * _1662;
    precise float _1789 = _1742 * _1651;
    float _1791 = uintBitsToFloat(ssbo_6_1.data[7u + buf5_dword_off]);
    precise float _1792 = _1651 * 0.01000213623046875;
    precise float _1793 = _1792 + _1791;
    precise float _1794 = _1640 * _1736;
    precise float _1795 = _1720 * _1741;
    precise float _1796 = _1795 + _1746;
    precise float _1813 = _1720 * _1773;
    precise float _1814 = _1813 + _1774;
    precise float _1816 = 0.25 * vec4(textureLod(sampler2DShadow(fs_img9, fs_samp3), vec3(vec2(_1378, _1379), _1377), 0.0), 0.0, 0.0, 0.0).x;
    float _1818 = uintBitsToFloat(ssbo_4_1.data[73u + buf3_dword_off]);
    precise float _1822 = _1620 * _1657;
    float _1823 = ((_1620 == 0.0) || (_1657 == 0.0)) ? 0.0 : _1822;
    precise float _1824 = _1781 * _1773;
    precise float _1825 = _1824 + _1787;
    precise float _1826 = _1741 * _1773;
    precise float _1827 = _1826 + _1788;
    precise float _1828 = _1789 * (1.0 / _1745);
    precise float _1829 = _1791 * _1651;
    precise float _1831 = _1720 * _1781;
    precise float _1832 = _1831 + _1794;
    precise float _1833 = _1771 * _1786;
    precise float _1834 = _1833 + _1796;
    bool _1847 = (_1330 == 0.0) && (_1329 == 0.0);
    precise float _1848 = _1771 * _1503;
    precise float _1849 = _1848 + _1814;
    bool _1851 = (_1338 == 0.0) && (_1337 == 0.0);
    precise float _1852 = vec4(textureLod(sampler2DShadow(fs_img9, fs_samp3), vec3(vec2(_1404, _1405), _1377), 0.0), 0.0, 0.0, 0.0).x * 0.25;
    precise float _1853 = _1852 + _1816;
    precise float _1855 = uintBitsToFloat(ssbo_4_1.data[72u + buf3_dword_off]) * _1818;
    precise float _1856 = _1818 * sqrt(_1776);
    precise float _1857 = _1823 * _1503;
    precise float _1858 = _1857 + _1825;
    precise float _1860 = _1786 * _1503;
    precise float _1861 = _1860 + _1827;
    float _1863 = max(1.0, _1828);
    precise float _1864 = _1829 * (1.0 / _1793);
    precise float _1865 = _1771 * _1823;
    precise float _1866 = _1865 + _1832;
    precise float _1868 = 1.0 - clamp(_1834, 0.0, 1.0);
    precise float _1881 = 1.0 - clamp(_1849, 0.0, 1.0);
    float _1882 = _1847 ? _1328 : _1330;
    float _1883 = _1847 ? _1328 : _1329;
    precise float _1886 = vec4(textureLod(sampler2DShadow(fs_img9, fs_samp3), vec3(vec2(_1425, _1426), _1377), 0.0), 0.0, 0.0, 0.0).x * 0.25;
    precise float _1887 = _1886 + _1853;
    precise float _1889 = _1855 + (-_1856);
    precise float _1891 = _1580 * _1728;
    precise float _1892 = _1576 * _1728;
    precise float _1897 = fs_in_attr2_p[1u].x - fs_in_attr2_p[0u].x;
    float _1899 = max(1.0, _1864);
    precise float _1902 = 1.0 - clamp(_1866, 0.0, 1.0);
    precise float _1905 = _1863 * 0.125;
    precise float _1906 = _1905 + 0.25;
    precise float _1908 = _1336 - _1328;
    precise float _1909 = (_1851 ? _1336 : _1337) - _1883;
    precise float _1910 = (_1851 ? _1336 : _1338) - _1882;
    precise float _1912 = uintBitsToFloat(ssbo_6_1.data[49u + buf5_dword_off]) * _1773;
    precise float _1914 = uintBitsToFloat(ssbo_6_1.data[53u + buf5_dword_off]) * _1773;
    precise float _1916 = uintBitsToFloat(ssbo_6_1.data[57u + buf5_dword_off]) * _1773;
    precise float _1917 = vec4(textureLod(sampler2DShadow(fs_img9, fs_samp3), vec3(vec2(_1456, _1457), _1377), 0.0), 0.0, 0.0, 0.0).x * 0.25;
    precise float _1918 = _1917 + _1887;
    precise float _1919 = _1486 * clamp(_1889, 0.0, 1.0);
    precise float _1920 = _1597 * _1773;
    precise float _1921 = _1920 + _1891;
    precise float _1922 = _1583 * _1773;
    precise float _1923 = _1922 + _1892;
    precise float _1928 = fs_in_attr2_p[2u].x - fs_in_attr2_p[0u].x;
    precise float _1929 = fma(_1928, gl_BaryCoordEXT.z, fma(_1897, gl_BaryCoordEXT.y, fs_in_attr2_p[0u].x));
    precise float _1930 = _1863 * log2(clamp(_1858, 0.0, 1.0));
    precise float _1931 = _1899 * log2(clamp(_1861, 0.0, 1.0));
    precise float _1934 = 5.0 * log2(_1868);
    precise float _1935 = 0.125 * _1899;
    precise float _1936 = _1935 + 0.25;
    precise float _1938 = uintBitsToFloat(ssbo_6_1.data[32u + buf5_dword_off]) * _1906;
    precise float _1940 = uintBitsToFloat(ssbo_6_1.data[33u + buf5_dword_off]) * _1906;
    precise float _1942 = uintBitsToFloat(ssbo_6_1.data[34u + buf5_dword_off]) * _1906;
    precise float _1943 = 5.0 * log2(_1881);
    precise float _1944 = _616 * _1908;
    precise float _1945 = _1944 + _1328;
    precise float _1946 = _616 * _1909;
    precise float _1947 = _1946 + _1883;
    precise float _1948 = _616 * _1910;
    precise float _1949 = _1948 + _1882;
    precise float _1951 = uintBitsToFloat(ssbo_6_1.data[48u + buf5_dword_off]) * _1503;
    precise float _1952 = _1951 + _1912;
    precise float _1954 = uintBitsToFloat(ssbo_6_1.data[52u + buf5_dword_off]) * _1503;
    precise float _1955 = _1954 + _1914;
    precise float _1957 = uintBitsToFloat(ssbo_6_1.data[56u + buf5_dword_off]) * _1503;
    precise float _1958 = _1957 + _1916;
    precise float _1959 = 1.0 - _1918;
    precise float _1961 = uintBitsToFloat(ssbo_4_1.data[76u + buf3_dword_off]) * _1919;
    precise float _1963 = uintBitsToFloat(ssbo_4_1.data[77u + buf3_dword_off]) * _1919;
    precise float _1965 = uintBitsToFloat(ssbo_4_1.data[78u + buf3_dword_off]) * _1919;
    precise float _1966 = _1618 * _1503;
    precise float _1967 = _1966 + _1921;
    precise float _1968 = _1605 * _1503;
    precise float _1969 = _1968 + _1923;
    float _1970 = exp2(_1930);
    float _1971 = exp2(_1931);
    precise float _1972 = 5.0 * log2(_1902);
    float _1973 = exp2(_1934);
    precise float _1974 = _1929 * _1938;
    precise float _1975 = _1929 * _1940;
    precise float _1976 = _1929 * _1942;
    precise float _1978 = uintBitsToFloat(ssbo_6_1.data[36u + buf5_dword_off]) * _1936;
    precise float _1980 = uintBitsToFloat(ssbo_6_1.data[37u + buf5_dword_off]) * _1936;
    precise float _1982 = uintBitsToFloat(ssbo_6_1.data[38u + buf5_dword_off]) * _1936;
    precise float _1986 = uintBitsToFloat(ssbo_6_1.data[50u + buf5_dword_off]) * _1728;
    precise float _1987 = _1986 + _1952;
    precise float _1989 = uintBitsToFloat(ssbo_6_1.data[54u + buf5_dword_off]) * _1728;
    precise float _1990 = _1989 + _1955;
    precise float _1992 = uintBitsToFloat(ssbo_6_1.data[58u + buf5_dword_off]) * _1728;
    precise float _1993 = _1992 + _1958;
    precise float _1995 = (-_1959) * _1961;
    precise float _1996 = _1995 + _1486;
    precise float _1998 = (-_1959) * _1963;
    precise float _1999 = _1998 + _1486;
    precise float _2001 = (-_1959) * _1965;
    precise float _2002 = _2001 + _1486;
    float _2004 = clamp(max(_1969, _1969), 0.0, 1.0);
    float _2005 = exp2(_1972);
    precise float _2006 = _1945 + _1973;
    precise float _2007 = _1947 + _1973;
    precise float _2008 = _1949 + _1973;
    precise float _2010 = _1967 * 16.0;
    float _2011 = clamp(_2010, 0.0, 1.0);
    precise float _2012 = _1969 * 16.0;
    float _2013 = clamp(_2012, 0.0, 1.0);
    precise float _2014 = _1970 * _1974;
    precise float _2015 = _1970 * _1975;
    precise float _2016 = _1970 * _1976;
    precise float _2017 = _1971 * _1978;
    precise float _2018 = _1971 * _1980;
    precise float _2019 = _1971 * _1982;
    precise float _2021 = uintBitsToFloat(ssbo_2_1.data[84u + buf1_dword_off]) * exp2(_1943);
    precise float _2022 = _2021 + uintBitsToFloat(ssbo_2_1.data[85u + buf1_dword_off]);
    precise float _2024 = uintBitsToFloat(ssbo_6_1.data[51u + buf5_dword_off]) + _1987;
    precise float _2026 = uintBitsToFloat(ssbo_6_1.data[55u + buf5_dword_off]) + _1990;
    precise float _2028 = uintBitsToFloat(ssbo_6_1.data[59u + buf5_dword_off]) + _1993;
    precise float _2029 = (-1.0) + _1996;
    precise float _2030 = (-1.0) + _1999;
    precise float _2031 = (-1.0) + _2002;
    float _2033 = clamp(max(_1967, _1967), 0.0, 1.0);
    precise float _2035 = (-_1945) * _2004;
    precise float _2036 = _2035 + _2004;
    precise float _2038 = (-_1947) * _2004;
    precise float _2039 = _2038 + _2004;
    precise float _2041 = (-_1949) * _2004;
    precise float _2042 = _2041 + _2004;
    precise float _2044 = uintBitsToFloat(ssbo_6_1.data[16u + buf5_dword_off]) * _1929;
    precise float _2046 = uintBitsToFloat(ssbo_6_1.data[17u + buf5_dword_off]) * _1929;
    precise float _2048 = uintBitsToFloat(ssbo_6_1.data[18u + buf5_dword_off]) * _1929;
    precise float _2049 = _1945 + _2005;
    precise float _2050 = _1947 + _2005;
    precise float _2051 = _1949 + _2005;
    precise float _2053 = (-_1945) * _1973;
    precise float _2054 = _2053 + _2006;
    precise float _2056 = (-_1947) * _1973;
    precise float _2057 = _2056 + _2007;
    precise float _2059 = (-_1949) * _1973;
    precise float _2060 = _2059 + _2008;
    precise float _2061 = _2011 * _2014;
    precise float _2062 = _2011 * _2015;
    precise float _2063 = _2011 * _2016;
    precise float _2064 = _2013 * _2017;
    precise float _2065 = _2013 * _2018;
    precise float _2066 = _2013 * _2019;
    precise float _2070 = 1.0 - _2022;
    precise float _2075 = (-_1945) * _2033;
    precise float _2076 = _2075 + _2033;
    precise float _2078 = (-_1947) * _2033;
    precise float _2079 = _2078 + _2033;
    precise float _2081 = (-_1949) * _2033;
    precise float _2082 = _2081 + _2033;
    precise float _2083 = _1996 * _2044;
    precise float _2084 = _1999 * _2046;
    precise float _2085 = _2002 * _2048;
    precise float _2087 = uintBitsToFloat(ssbo_6_1.data[20u + buf5_dword_off]) * _2036;
    precise float _2089 = uintBitsToFloat(ssbo_6_1.data[21u + buf5_dword_off]) * _2039;
    precise float _2091 = uintBitsToFloat(ssbo_6_1.data[22u + buf5_dword_off]) * _2042;
    precise float _2093 = (-_1945) * _2005;
    precise float _2094 = _2093 + _2049;
    precise float _2096 = (-_1947) * _2005;
    precise float _2097 = _2096 + _2050;
    precise float _2099 = (-_1949) * _2005;
    precise float _2100 = _2099 + _2051;
    precise float _2101 = _1996 * _2061;
    precise float _2102 = _1999 * _2062;
    precise float _2103 = _2002 * _2063;
    precise float _2104 = _2054 * _2064;
    precise float _2105 = _2057 * _2065;
    precise float _2106 = _2060 * _2066;
    uint _2107 = 0u + buf7_dword_off;
    precise float _2110 = _2022 * _1522.x;
    precise float _2111 = _2022 * _1522.y;
    precise float _2112 = _2022 * _1522.z;
    precise float _2113 = max(0.0, _2024) * _2070;
    precise float _2114 = max(0.0, _2026) * _2070;
    precise float _2115 = max(0.0, _2028) * _2070;
    precise float _2116 = _1486 * fma(_1517, _2029, 1.0);
    precise float _2117 = _1486 * fma(_1517, _2030, 1.0);
    precise float _2118 = _1486 * fma(_1517, _2031, 1.0);
    precise float _2119 = _2083 * _2076;
    precise float _2120 = _2119 + _2087;
    precise float _2121 = _2084 * _2079;
    precise float _2122 = _2121 + _2089;
    precise float _2123 = _2085 * _2082;
    precise float _2124 = _2123 + _2091;
    precise float _2125 = _2101 * _2094;
    precise float _2126 = _2125 + _2104;
    precise float _2127 = _2102 * _2097;
    precise float _2128 = _2127 + _2105;
    precise float _2129 = _2103 * _2100;
    precise float _2130 = _2129 + _2106;
    float _2132;
    float _2133;
    float _2134;
    float _2135;
    float _2136;
    float _2137;
    _2132 = _2120;
    _2133 = _2122;
    _2134 = _2124;
    _2135 = _2126;
    _2136 = _2128;
    _2137 = _2130;
    uint _2210;
    precise float _2321;
    precise float _2323;
    precise float _2325;
    precise float _2327;
    precise float _2329;
    precise float _2331;
    uint _2131 = 0u;
    for (;;)
    {
        if (int(ssbo_8_1.data[_2107]) <= int(_2131))
        {
            break;
        }
        else
        {
            uint _2139 = _2131 << 2u;
            uint _2142 = ((_2139 + 1u) * 4u) + buf7_dword_off;
            vec4 _2159 = vec4(vec4(ssbo_8_3.data[_2142], ssbo_8_3.data[_2142 + 1u], ssbo_8_3.data[_2142 + 2u], ssbo_8_3.data[_2142 + 3u]));
            vec4 _2160 = vec4(_2159.x, _2159.y, _2159.z, _2159.w);
            float _2164 = _2160.w;
            uint _2167 = ((_2139 + 2u) * 4u) + buf7_dword_off;
            vec4 _2184 = vec4(vec4(ssbo_8_3.data[_2167], ssbo_8_3.data[_2167 + 1u], ssbo_8_3.data[_2167 + 2u], ssbo_8_3.data[_2167 + 3u]));
            vec4 _2185 = vec4(_2184.x, _2184.y, _2184.z, _2184.w);
            float _2189 = _2185.w;
            uint _2192 = ((_2139 + 3u) * 4u) + buf7_dword_off;
            vec4 _2205 = vec4(vec3(ssbo_8_3.data[_2192], ssbo_8_3.data[_2192 + 1u], ssbo_8_3.data[_2192 + 2u]), 0.0);
            vec4 _2206 = vec4(_2205.x, _2205.y, _2205.z, _2205.w);
            _2210 = _2131 + 1u;
            precise float _2211 = _946 + _2160.z;
            precise float _2212 = _964 + _2160.y;
            precise float _2216 = _2211 * _2211;
            precise float _2218 = _974 + _2160.x;
            precise float _2219 = _2212 * _2212;
            precise float _2220 = _2219 + (((_2211 == 0.0) || (_2211 == 0.0)) ? 0.0 : _2216);
            precise float _2221 = _2218 * _2218;
            precise float _2222 = _2221 + _2220;
            float _2223 = inversesqrt(_2222);
            precise float _2227 = _2211 * _2223;
            float _2228 = ((_2211 == 0.0) || (_2223 == 0.0)) ? 0.0 : _2227;
            precise float _2232 = _2212 * _2223;
            float _2233 = ((_2212 == 0.0) || (_2223 == 0.0)) ? 0.0 : _2232;
            precise float _2234 = _946 * _1575;
            precise float _2235 = _2234 + _2228;
            precise float _2239 = _2218 * _2223;
            float _2240 = ((_2218 == 0.0) || (_2223 == 0.0)) ? 0.0 : _2239;
            precise float _2241 = _964 * _1575;
            precise float _2242 = _2241 + _2233;
            precise float _2246 = _2235 * _2235;
            precise float _2248 = _974 * _1575;
            precise float _2249 = _2248 + _2240;
            precise float _2250 = _2242 * _2242;
            precise float _2251 = _2250 + (((_2235 == 0.0) || (_2235 == 0.0)) ? 0.0 : _2246);
            precise float _2252 = _2249 * _2249;
            precise float _2253 = _2252 + _2251;
            float _2254 = inversesqrt(_2253);
            precise float _2258 = _2235 * _2254;
            precise float _2263 = _2242 * _2254;
            precise float _2265 = _1651 * 0.01000213623046875;
            precise float _2266 = _2265 + _2189;
            precise float _2267 = _1728 * (((_2235 == 0.0) || (_2254 == 0.0)) ? 0.0 : _2258);
            precise float _2268 = _1728 * _2228;
            precise float _2272 = _2249 * _2254;
            precise float _2274 = _1651 * _2189;
            precise float _2276 = (((_2242 == 0.0) || (_2254 == 0.0)) ? 0.0 : _2263) * _1773;
            precise float _2277 = _2276 + _2267;
            precise float _2278 = _1773 * _2233;
            precise float _2279 = _2278 + _2268;
            precise float _2280 = _2274 * (1.0 / _2266);
            precise float _2281 = (((_2249 == 0.0) || (_2254 == 0.0)) ? 0.0 : _2272) * _1503;
            precise float _2282 = _2281 + _2277;
            precise float _2284 = _1503 * _2240;
            precise float _2285 = _2284 + _2279;
            float _2286 = clamp(_2285, 0.0, 1.0);
            precise float _2287 = _2211 * _2211;
            float _2288 = max(1.0, _2280);
            precise float _2290 = _2212 * _2212;
            precise float _2291 = _2290 + _2287;
            precise float _2292 = _2288 * log2(clamp(_2282, 0.0, 1.0));
            precise float _2294 = _2218 * _2218;
            precise float _2295 = _2294 + _2291;
            float _2296 = exp2(_2292);
            precise float _2298 = 0.0999755859375 * log2(_2286);
            precise float _2300 = _2164 * _2295;
            precise float _2302 = _2206.x * _2296;
            precise float _2303 = _2206.y * _2296;
            precise float _2304 = _2206.z * _2296;
            float _2305 = exp2(_2298);
            precise float _2306 = (1.0 / _2295) - _2164;
            precise float _2307 = 1.0 - clamp(_2300, 0.0, 1.0);
            precise float _2308 = _2302 * _2305;
            precise float _2309 = _2303 * _2305;
            precise float _2310 = _2304 * _2305;
            float _2311 = max(0.0, _2306);
            precise float _2312 = _2185.x * _2286;
            precise float _2313 = _2185.y * _2286;
            precise float _2314 = _2185.z * _2286;
            precise float _2315 = _2307 * _2308;
            precise float _2316 = _2307 * _2309;
            precise float _2317 = _2307 * _2310;
            precise float _2318 = 0.125 * _2288;
            precise float _2319 = _2318 + 0.25;
            precise float _2320 = _2312 * _2311;
            _2321 = _2320 + _2132;
            precise float _2322 = _2313 * _2311;
            _2323 = _2322 + _2133;
            precise float _2324 = _2314 * _2311;
            _2325 = _2324 + _2134;
            precise float _2326 = _2315 * _2319;
            _2327 = _2326 + _2135;
            precise float _2328 = _2316 * _2319;
            _2329 = _2328 + _2136;
            precise float _2330 = _2317 * _2319;
            _2331 = _2330 + _2137;
            if (true)
            {
                _2131 = _2210;
                _2132 = _2321;
                _2133 = _2323;
                _2134 = _2325;
                _2135 = _2327;
                _2136 = _2329;
                _2137 = _2331;
                continue;
            }
            else
            {
                break;
            }
        }
    }
    precise float _2372 = _1156 * _1728;
    precise float _2373 = _1773 * _1205;
    precise float _2374 = _2373 + _2372;
    precise float _2375 = _1503 * _1227;
    precise float _2376 = _2375 + _2374;
    float _2379 = uintBitsToFloat(ssbo_1_1.data[_189]);
    precise float _2380 = _1504 * _2376;
    precise float _2381 = _2379 * uintBitsToFloat(ssbo_2_1.data[68u + buf1_dword_off]);
    precise float _2382 = _2381 + _303;
    precise float _2383 = _2379 * uintBitsToFloat(ssbo_2_1.data[69u + buf1_dword_off]);
    precise float _2384 = _2383 + _309;
    precise float _2388 = uintBitsToFloat(ssbo_2_1.data[70u + buf1_dword_off]) * _2379;
    precise float _2389 = _2388 + _284;
    precise float _2391 = uintBitsToFloat(ssbo_2_1.data[71u + buf1_dword_off]) * _2379;
    precise float _2392 = _2391 + _290;
    precise float _2396 = uintBitsToFloat(ssbo_3_1.data[0u + buf2_dword_off]) * _2382;
    precise float _2397 = _2396 + uintBitsToFloat(ssbo_3_1.data[2u + buf2_dword_off]);
    precise float _2399 = uintBitsToFloat(ssbo_3_1.data[1u + buf2_dword_off]) * _2384;
    precise float _2400 = _2399 + uintBitsToFloat(ssbo_3_1.data[3u + buf2_dword_off]);
    precise float _2402 = uintBitsToFloat(ssbo_3_1.data[28u + buf2_dword_off]) * _2389;
    precise float _2403 = _2402 + uintBitsToFloat(ssbo_3_1.data[30u + buf2_dword_off]);
    precise float _2405 = uintBitsToFloat(ssbo_3_1.data[29u + buf2_dword_off]) * _2392;
    precise float _2406 = _2405 + uintBitsToFloat(ssbo_3_1.data[31u + buf2_dword_off]);
    precise float _2408 = uintBitsToFloat(ssbo_2_1.data[79u + buf1_dword_off]) * _2380;
    precise float _2409 = _2408 + _618;
    vec4 _2414 = texture(sampler2D(fs_img11, fs_samp4), vec2(_2397, _2400));
    float _2415 = _2414.x;
    float _2416 = _2414.y;
    float _2417 = _2414.z;
    float _2418 = _2414.w;
    vec4 _2423 = texture(sampler2D(fs_img12, fs_samp4), vec2(_2403, _2406));
    vec4 _2432 = texture(sampler2D(fs_img13, fs_samp1), vec2(_2409, _620));
    vec4 _2441 = texture(sampler2D(fs_img13, fs_samp1), vec2(_618, _620));
    float _2442 = _2441.x;
    float _2443 = _2441.y;
    float _2444 = _2441.z;
    precise float _2449 = _2114 * _2117;
    precise float _2450 = _2449 + _2133;
    precise float _2451 = _2113 * _2116;
    precise float _2452 = _2451 + _2132;
    precise float _2453 = _2111 * _2117;
    precise float _2454 = _2453 + _2136;
    uint _2456 = ((_1353 + 7u) * 4u) + buf4_dword_off;
    vec4 _2473 = vec4(vec4(ssbo_5_3.data[_2456], ssbo_5_3.data[_2456 + 1u], ssbo_5_3.data[_2456 + 2u], ssbo_5_3.data[_2456 + 3u]));
    vec4 _2474 = vec4(_2473.x, _2473.y, _2473.z, _2473.w);
    float _2475 = _2474.x;
    float _2476 = _2474.y;
    float _2477 = _2474.z;
    precise float _2479 = _2115 * _2118;
    precise float _2480 = _2479 + _2134;
    precise float _2481 = _2110 * _2116;
    precise float _2482 = _2481 + _2135;
    precise float _2483 = _2112 * _2118;
    precise float _2484 = _2483 + _2137;
    precise float _2519 = _637 * _1640;
    precise float _2520 = _1720 * _638;
    precise float _2521 = _2520 + _2519;
    precise float _2523 = _1771 * uintBitsToFloat(_639);
    precise float _2524 = _2523 + _2521;
    float _2527 = uintBitsToFloat(ssbo_2_1.data[87u + buf1_dword_off]);
    precise float _2528 = uintBitsToFloat(ssbo_2_1.data[88u + buf1_dword_off]) - _2527;
    precise float _2529 = clamp(_2524, 0.0, 1.0) * _2528;
    precise float _2530 = _2529 + _2527;
    precise float _2531 = _2423.y - _2416;
    bool _2532 = _2432.w == 0.0;
    precise float _2533 = _2423.x - _2415;
    precise float _2534 = _616 * _2531;
    precise float _2535 = _2534 + _2416;
    precise float _2537 = _2423.z - _2417;
    precise float _2538 = _616 * _2533;
    precise float _2539 = _2538 + _2415;
    precise float _2541 = uintBitsToFloat(ssbo_7_1.data[1u + buf6_dword_off]) * _2535;
    precise float _2543 = _2070 * (_2532 ? _2432.y : _2443);
    precise float _2553 = _616 * _2537;
    precise float _2554 = _2553 + _2417;
    precise float _2556 = uintBitsToFloat(ssbo_7_1.data[0u + buf6_dword_off]) * _2539;
    float _2558 = uintBitsToFloat(ssbo_1_1.data[12u + buf0_dword_off]);
    precise float _2559 = _2070 * (_2532 ? _2432.x : _2442);
    precise float _2561 = _2450 * _2541;
    precise float _2562 = _2561 + (-_2543);
    precise float _2564 = uintBitsToFloat(ssbo_7_1.data[2u + buf6_dword_off]) * _2554;
    precise float _2566 = uintBitsToFloat(ssbo_7_1.data[5u + buf6_dword_off]) * _2558;
    precise float _2567 = _2070 * (_2532 ? _2432.z : _2444);
    precise float _2569 = _2452 * _2556;
    precise float _2570 = _2569 + (-_2559);
    float _2571 = uintBitsToFloat(ssbo_2_1.data[86u + buf1_dword_off]);
    precise float _2572 = _2571 * _2562;
    precise float _2573 = _2572 + _2543;
    precise float _2575 = uintBitsToFloat(ssbo_7_1.data[4u + buf6_dword_off]) * _2558;
    precise float _2577 = _2480 * _2564;
    precise float _2578 = _2577 + (-_2567);
    precise float _2579 = _2571 * _2570;
    precise float _2580 = _2579 + _2559;
    precise float _2581 = _2566 * _2454;
    precise float _2582 = _2581 + _2573;
    precise float _2596 = uintBitsToFloat(ssbo_7_1.data[6u + buf6_dword_off]) * _2558;
    precise float _2597 = _2571 * _2578;
    precise float _2598 = _2597 + _2567;
    precise float _2599 = _2575 * _2482;
    precise float _2600 = _2599 + _2580;
    precise float _2601 = _2582 * _2476;
    precise float _2614 = _2596 * _2484;
    precise float _2615 = _2614 + _2598;
    precise float _2616 = _2600 * _2475;
    precise float _2619 = (-_946) * (-_946);
    precise float _2621 = 0.586610019207000732421875 * _2601;
    precise float _2622 = _2615 * _2477;
    precise float _2625 = (-_974) * (-_974);
    precise float _2626 = _2625 + _2619;
    float _2627 = uintBitsToFloat(ssbo_9_1.data[10u + buf8_dword_off]);
    precise float _2629 = _2616 * 0.2989099919795989990234375;
    precise float _2630 = _2629 + _2621;
    precise float _2646 = uintBitsToFloat(ssbo_9_1.data[9u + buf8_dword_off]) * _2627;
    precise float _2648 = _2622 * 0.11448000371456146240234375;
    precise float _2649 = _2648 + _2630;
    precise float _2651 = _2627 * sqrt(_2626);
    precise float _2652 = _2651 + (-_2646);
    precise float _2653 = (-1.0) + _2649;
    precise float _2657 = uintBitsToFloat(ssbo_9_1.data[7u + buf8_dword_off]) * _2653;
    precise float _2658 = _2657 + 1.0;
    precise float _2660 = uintBitsToFloat(ssbo_9_1.data[15u + buf8_dword_off]) - _964;
    float _2661 = uintBitsToFloat(ssbo_9_1.data[14u + buf8_dword_off]);
    float _2662 = uintBitsToFloat(ssbo_9_1.data[8u + buf8_dword_off]);
    precise float _2664 = _2662 * (-exp2(-_2652));
    precise float _2666 = uintBitsToFloat(ssbo_9_1.data[4u + buf8_dword_off]) * _2658;
    precise float _2668 = uintBitsToFloat(ssbo_9_1.data[5u + buf8_dword_off]) * _2658;
    precise float _2670 = uintBitsToFloat(ssbo_9_1.data[6u + buf8_dword_off]) * _2658;
    precise float _2671 = _2661 * _2660;
    precise float _2673 = uintBitsToFloat(ssbo_9_1.data[13u + buf8_dword_off]) * _2661;
    precise float _2674 = _2662 + _2664;
    float _2675 = clamp(_2674, 0.0, 1.0);
    precise float _2677 = (-_2600) * _2475;
    precise float _2678 = _2677 + _2666;
    precise float _2680 = (-_2582) * _2476;
    precise float _2681 = _2680 + _2668;
    precise float _2683 = (-_2615) * _2477;
    precise float _2684 = _2683 + _2670;
    precise float _2685 = _2423.w - _2418;
    precise float _2690 = fs_in_attr2_p[1u].w - fs_in_attr2_p[0u].w;
    precise float _2693 = _2671 + (-_2673);
    precise float _2696 = uintBitsToFloat(ssbo_9_1.data[19u + buf8_dword_off]) * _2653;
    precise float _2697 = _2696 + 1.0;
    precise float _2698 = _2675 * _2678;
    precise float _2699 = _2698 + _2616;
    precise float _2700 = _2675 * _2681;
    precise float _2701 = _2700 + _2601;
    precise float _2702 = _2675 * _2684;
    precise float _2703 = _2702 + _2622;
    precise float _2705 = uintBitsToFloat(ssbo_4_1.data[68u + buf3_dword_off]) - texture(sampler2D(fs_img14, fs_samp5), vec2(_618, _620)).x;
    precise float _2706 = _616 * _2685;
    precise float _2707 = _2706 + _2418;
    precise float _2712 = fs_in_attr2_p[2u].w - fs_in_attr2_p[0u].w;
    precise float _2713 = fma(_2712, gl_BaryCoordEXT.z, fma(_2690, gl_BaryCoordEXT.y, fs_in_attr2_p[0u].w));
    precise float _2715 = uintBitsToFloat(ssbo_9_1.data[12u + buf8_dword_off]) * clamp(_2693, 0.0, 1.0);
    float _2716 = clamp(_2715, 0.0, 1.0);
    precise float _2719 = uintBitsToFloat(ssbo_9_1.data[16u + buf8_dword_off]) * _2697;
    precise float _2720 = _2719 + (-_2699);
    precise float _2723 = uintBitsToFloat(ssbo_9_1.data[17u + buf8_dword_off]) * _2697;
    precise float _2724 = _2723 + (-_2701);
    precise float _2727 = uintBitsToFloat(ssbo_9_1.data[18u + buf8_dword_off]) * _2697;
    precise float _2728 = _2727 + (-_2703);
    precise float _2730 = _2707 * _2713;
    precise float _2731 = _2716 * _2720;
    precise float _2732 = _2731 + _2699;
    precise float _2733 = _2716 * _2724;
    precise float _2734 = _2733 + _2701;
    precise float _2735 = _2716 * _2728;
    precise float _2736 = _2735 + _2703;
    precise float _2740 = (-uintBitsToFloat(ssbo_4_1.data[70u + buf3_dword_off])) * (1.0 / _2705);
    precise float _2741 = _2740 + (-_562);
    precise float _2742 = _2713 * _2730;
    precise float _2743 = _2741 * _2530;
    float _2744 = clamp(_2743, 0.0, 1.0);
    precise float _2745 = _2732 - _2442;
    precise float _2746 = _2734 - _2443;
    precise float _2747 = _2736 - _2444;
    precise float _2748 = _2742 * _2474.w;
    precise float _2749 = _2744 * _2745;
    precise float _2750 = _2749 + _2442;
    precise float _2751 = _2744 * _2746;
    precise float _2752 = _2751 + _2443;
    precise float _2753 = _2744 * _2747;
    precise float _2754 = _2753 + _2444;
    // bbport: the surface for the WATER_SURFACE pass, as rt_water_surface.frag writes it: the
    // ripple normal's world x and z (y up), the negated view depth, how much of the water the
    // game shows (_2744) and the water's own colour in steps. The normal is the game's blend of
    // the ripples' (_1420 _1389 _1365) and the extra map's.
    if (_2744 < 1.0 / 64.0) {
        discard;
    }
    const vec3 ripple = normalize(vec3(_1503, _1773, _1728));
    const vec3 own = _2571 * _1929 *
                     vec3(_2556 * uintBitsToFloat(ssbo_6_1.data[16u + buf5_dword_off]),
                          _2541 * uintBitsToFloat(ssbo_6_1.data[17u + buf5_dword_off]),
                          _2564 * uintBitsToFloat(ssbo_6_1.data[18u + buf5_dword_off]));
    const ivec2 at = ivec2(gl_FragCoord.xy);
    const float channel = max(own[(at.x + at.y) % 3], 0.0);
    const float step_of =
        channel < 0.006 ? 0.0 : clamp(round(31.0 + 3.0 * log2(channel / 8.0)), 1.0, 31.0);
    frag_color0 = vec4(ripple.x, ripple.z, -_562, step_of + round(_2744 * 63.0) / 64.0);
}
