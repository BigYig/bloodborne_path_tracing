#version 450
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's water pixel shader (PS e3021062, the sewer's forward water;
// docs/RT_SHADOWS.md, "The water surface path traced") as the shader recompiler emits it (its
// SPIR-V through SPIRV-Cross), with its colour output replaced. A water pixel leaves the
// surface's ripple normal, view depth, shore fade and own colour in the picture for RtBounce's
// WATER_SURFACE pass (rt_bounce.comp), which shades the water by path tracing. Everything else
// is the game's (the scrolling normal maps, the ripple field, the vertex inputs), so this file
// must match the recompiler's interface for that shader. Regenerate it from
// user/cache/CUSA03173/0x00000000e3021062_0.spv (spirv-cross -V, then the output lines below)
// when the recompiler's bindings change. The pipeline cache compiles this in place of the
// game's shader when RtBounce::WaterSurface() is set.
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
layout(set = 0, binding = 23) uniform sampler fs_samp0;
layout(set = 0, binding = 24) uniform sampler fs_samp1;
layout(set = 0, binding = 25) uniform sampler fs_samp2;
layout(set = 0, binding = 26) uniform samplerShadow fs_samp3;
layout(set = 0, binding = 27) uniform sampler fs_samp4;
layout(set = 0, binding = 28) uniform sampler fs_samp5;

layout(location = 0) pervertexEXT in vec4 fs_in_attr0_p[3];
layout(location = 1) pervertexEXT in vec4 fs_in_attr1_p[3];
layout(location = 4) pervertexEXT in vec4 fs_in_attr2_p[3];
layout(location = 5) pervertexEXT in vec4 fs_in_attr3_p[3];
layout(location = 7) pervertexEXT in vec4 fs_in_attr4_p[3];
layout(location = 8) pervertexEXT in vec4 fs_in_attr5_p[3];
layout(location = 9) pervertexEXT in vec4 fs_in_attr6_p[3];
layout(location = 0) out vec4 frag_color0;
#ifdef WATER_PRECISE_COLOR
layout(location = 1) out vec4 water_color;
#elif defined(WATER_TINT_FADE)
layout(location = 1) out float water_tint;
#endif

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
    uint _186 = uint(gl_FrontFacing);
    uint _188 = 36u + buf0_dword_off;
    precise float _263 = fs_in_attr3_p[1u].z - fs_in_attr3_p[0u].z;
    precise float _270 = fs_in_attr3_p[1u].w - fs_in_attr3_p[0u].w;
    precise float _276 = fs_in_attr3_p[1u].x - fs_in_attr3_p[0u].x;
    precise float _282 = fs_in_attr3_p[2u].z - fs_in_attr3_p[0u].z;
    precise float _283 = fma(_282, gl_BaryCoordEXT.z, fma(_263, gl_BaryCoordEXT.y, fs_in_attr3_p[0u].z));
    precise float _288 = fs_in_attr3_p[2u].w - fs_in_attr3_p[0u].w;
    precise float _289 = fma(_288, gl_BaryCoordEXT.z, fma(_270, gl_BaryCoordEXT.y, fs_in_attr3_p[0u].w));
    precise float _294 = fs_in_attr3_p[1u].y - fs_in_attr3_p[0u].y;
    float _296 = uintBitsToFloat(ssbo_1_1.data[_188]);
    precise float _301 = fs_in_attr3_p[2u].x - fs_in_attr3_p[0u].x;
    precise float _302 = fma(_301, gl_BaryCoordEXT.z, fma(_276, gl_BaryCoordEXT.y, fs_in_attr3_p[0u].x));
    precise float _307 = fs_in_attr3_p[2u].y - fs_in_attr3_p[0u].y;
    precise float _308 = fma(_307, gl_BaryCoordEXT.z, fma(_294, gl_BaryCoordEXT.y, fs_in_attr3_p[0u].y));
    precise float _310 = uintBitsToFloat(ssbo_2_1.data[66u + buf1_dword_off]) * _296;
    precise float _311 = _310 + _283;
    precise float _313 = uintBitsToFloat(ssbo_2_1.data[67u + buf1_dword_off]) * _296;
    precise float _314 = _313 + _289;
    precise float _321 = fs_in_attr6_p[1u].x - fs_in_attr6_p[0u].x;
    precise float _327 = fs_in_attr6_p[1u].y - fs_in_attr6_p[0u].y;
    precise float _330 = uintBitsToFloat(ssbo_2_1.data[64u + buf1_dword_off]) * _296;
    precise float _331 = _330 + _302;
    precise float _333 = uintBitsToFloat(ssbo_2_1.data[65u + buf1_dword_off]) * _296;
    precise float _334 = _333 + _308;
    precise float _338 = uintBitsToFloat(ssbo_3_1.data[40u + buf2_dword_off]) * _311;
    precise float _339 = _338 + uintBitsToFloat(ssbo_3_1.data[42u + buf2_dword_off]);
    precise float _341 = uintBitsToFloat(ssbo_3_1.data[41u + buf2_dword_off]) * _314;
    precise float _342 = _341 + uintBitsToFloat(ssbo_3_1.data[43u + buf2_dword_off]);
    precise float _347 = fs_in_attr6_p[2u].x - fs_in_attr6_p[0u].x;
    precise float _353 = fs_in_attr6_p[2u].y - fs_in_attr6_p[0u].y;
    precise float _356 = uintBitsToFloat(ssbo_3_1.data[12u + buf2_dword_off]) * _331;
    precise float _357 = _356 + uintBitsToFloat(ssbo_3_1.data[14u + buf2_dword_off]);
    precise float _359 = uintBitsToFloat(ssbo_3_1.data[13u + buf2_dword_off]) * _334;
    precise float _360 = _359 + uintBitsToFloat(ssbo_3_1.data[15u + buf2_dword_off]);
    precise float _362 = uintBitsToFloat(ssbo_2_1.data[72u + buf1_dword_off]) * _296;
    precise float _363 = _362 + fma(_347, gl_BaryCoordEXT.z, fma(_321, gl_BaryCoordEXT.y, fs_in_attr6_p[0u].x));
    precise float _365 = uintBitsToFloat(ssbo_2_1.data[73u + buf1_dword_off]) * _296;
    precise float _366 = _365 + fma(_353, gl_BaryCoordEXT.z, fma(_327, gl_BaryCoordEXT.y, fs_in_attr6_p[0u].y));
    vec4 _373 = texture(sampler2D(fs_img0, fs_samp0), vec2(_339, _342));
    precise float _378 = uintBitsToFloat(ssbo_3_1.data[64u + buf2_dword_off]) * _363;
    precise float _379 = _378 + uintBitsToFloat(ssbo_3_1.data[66u + buf2_dword_off]);
    precise float _381 = uintBitsToFloat(ssbo_3_1.data[65u + buf2_dword_off]) * _366;
    precise float _382 = _381 + uintBitsToFloat(ssbo_3_1.data[67u + buf2_dword_off]);
    vec4 _387 = texture(sampler2D(fs_img1, fs_samp0), vec2(_357, _360));
    vec4 _395 = texture(sampler2D(fs_img2, fs_samp0), vec2(_379, _382));
    precise float _403 = fs_in_attr0_p[1u].z - fs_in_attr0_p[0u].z;
    precise float _409 = fs_in_attr1_p[1u].z - fs_in_attr1_p[0u].z;
    precise float _415 = fs_in_attr0_p[1u].y - fs_in_attr0_p[0u].y;
    precise float _421 = fs_in_attr0_p[2u].z - fs_in_attr0_p[0u].z;
    precise float _422 = fma(_421, gl_BaryCoordEXT.z, fma(_403, gl_BaryCoordEXT.y, fs_in_attr0_p[0u].z));
    precise float _427 = fs_in_attr1_p[1u].y - fs_in_attr1_p[0u].y;
    precise float _433 = fs_in_attr1_p[2u].z - fs_in_attr1_p[0u].z;
    precise float _434 = fma(_433, gl_BaryCoordEXT.z, fma(_409, gl_BaryCoordEXT.y, fs_in_attr1_p[0u].z));
    precise float _439 = fs_in_attr0_p[1u].x - fs_in_attr0_p[0u].x;
    precise float _445 = fs_in_attr0_p[2u].y - fs_in_attr0_p[0u].y;
    precise float _446 = fma(_445, gl_BaryCoordEXT.z, fma(_415, gl_BaryCoordEXT.y, fs_in_attr0_p[0u].y));
    precise float _450 = _422 * _422;
    precise float _456 = fs_in_attr1_p[1u].x - fs_in_attr1_p[0u].x;
    precise float _462 = fs_in_attr1_p[2u].y - fs_in_attr1_p[0u].y;
    precise float _463 = fma(_462, gl_BaryCoordEXT.z, fma(_427, gl_BaryCoordEXT.y, fs_in_attr1_p[0u].y));
    precise float _467 = _434 * _434;
    precise float _473 = fs_in_attr0_p[2u].x - fs_in_attr0_p[0u].x;
    precise float _474 = fma(_473, gl_BaryCoordEXT.z, fma(_439, gl_BaryCoordEXT.y, fs_in_attr0_p[0u].x));
    precise float _475 = _446 * _446;
    precise float _476 = _475 + (((_422 == 0.0) || (_422 == 0.0)) ? 0.0 : _450);
    precise float _481 = fs_in_attr1_p[2u].x - fs_in_attr1_p[0u].x;
    precise float _482 = fma(_481, gl_BaryCoordEXT.z, fma(_456, gl_BaryCoordEXT.y, fs_in_attr1_p[0u].x));
    precise float _483 = _463 * _463;
    precise float _484 = _483 + (((_434 == 0.0) || (_434 == 0.0)) ? 0.0 : _467);
    precise float _485 = _474 * _474;
    precise float _486 = _485 + _476;
    precise float _487 = _482 * _482;
    precise float _488 = _487 + _484;
    float _489 = inversesqrt(_486);
    float _490 = inversesqrt(_488);
    precise float _494 = _474 * _489;
    float _495 = ((_474 == 0.0) || (_489 == 0.0)) ? 0.0 : _494;
    precise float _499 = _446 * _489;
    float _500 = ((_446 == 0.0) || (_489 == 0.0)) ? 0.0 : _499;
    precise float _504 = _422 * _489;
    float _505 = ((_422 == 0.0) || (_489 == 0.0)) ? 0.0 : _504;
    precise float _509 = _482 * _490;
    float _510 = ((_482 == 0.0) || (_490 == 0.0)) ? 0.0 : _509;
    precise float _514 = _463 * _490;
    float _515 = ((_463 == 0.0) || (_490 == 0.0)) ? 0.0 : _514;
    precise float _519 = _434 * _490;
    float _520 = ((_434 == 0.0) || (_490 == 0.0)) ? 0.0 : _519;
    precise float _522 = 1.0 - _373.z;
    precise float _524 = (-_387.z) * _522;
    precise float _525 = _524 + _522;
    precise float _526 = 1.0 - _525;
    precise float _527 = 1.0 - _395.z;
    precise float _529 = (-_526) * _527;
    precise float _530 = _529 + _527;
    precise float _535 = fs_in_attr2_p[1u].z - fs_in_attr2_p[0u].z;
    precise float _541 = fs_in_attr4_p[1u].w - fs_in_attr4_p[0u].w;
    precise float _543 = 1.0 - _530;
    precise float _548 = fs_in_attr2_p[2u].z - fs_in_attr2_p[0u].z;
    precise float _554 = fs_in_attr4_p[1u].x - fs_in_attr4_p[0u].x;
    precise float _560 = fs_in_attr4_p[2u].w - fs_in_attr4_p[0u].w;
    precise float _561 = fma(_560, gl_BaryCoordEXT.z, fma(_541, gl_BaryCoordEXT.y, fs_in_attr4_p[0u].w));
    precise float _566 = fs_in_attr4_p[1u].y - fs_in_attr4_p[0u].y;
    precise float _572 = fs_in_attr1_p[1u].w - fs_in_attr1_p[0u].w;
    precise float _574 = _505 * _515;
    precise float _575 = _495 * _520;
    precise float _576 = _500 * _510;
    precise float _577 = _543 * _543;
    precise float _578 = 1.0 - fma(_548, gl_BaryCoordEXT.z, fma(_535, gl_BaryCoordEXT.y, fs_in_attr2_p[0u].z));
    precise float _583 = fs_in_attr4_p[2u].x - fs_in_attr4_p[0u].x;
    precise float _589 = fs_in_attr4_p[2u].y - fs_in_attr4_p[0u].y;
    float _591 = 1.0 / _561;
    precise float _596 = fs_in_attr1_p[2u].w - fs_in_attr1_p[0u].w;
    precise float _597 = fma(_596, gl_BaryCoordEXT.z, fma(_572, gl_BaryCoordEXT.y, fs_in_attr1_p[0u].w));
    precise float _599 = _500 * _520;
    precise float _600 = _599 + (-_574);
    precise float _602 = _505 * _510;
    precise float _603 = _602 + (-_575);
    precise float _605 = _495 * _515;
    precise float _606 = _605 + (-_576);
    precise float _608 = (-_577) * _578;
    precise float _609 = _608 + _578;
    precise float _610 = fma(_583, gl_BaryCoordEXT.z, fma(_554, gl_BaryCoordEXT.y, fs_in_attr4_p[0u].x)) * _591;
    precise float _611 = fma(_589, gl_BaryCoordEXT.z, fma(_566, gl_BaryCoordEXT.y, fs_in_attr4_p[0u].y)) * _591;
    precise float _612 = _597 * _600;
    precise float _613 = _597 * _603;
    precise float _614 = _597 * _606;
    precise float _615 = 1.0 - _609;
    precise float _617 = fma(0.5, _610, 0.5);
    precise float _619 = fma(-0.5, _611, 0.5);
    bool _620 = 0u == _186;
    uint _625;
    if (_620)
    {
        _625 = floatBitsToUint(max(-_495, -_495));
    }
    else
    {
        _625 = _186;
    }
    float _632;
    float _633;
    if (_620)
    {
        _632 = max(-_505, -_505);
        _633 = max(-_500, -_500);
    }
    else
    {
        _632 = _500;
        _633 = _505;
    }
    float _636;
    float _637;
    uint _638;
    if (!_620)
    {
        _636 = _633;
        _637 = _632;
        _638 = floatBitsToUint(_495);
    }
    else
    {
        _636 = _632;
        _637 = _633;
        _638 = _625;
    }
    precise float _702 = fs_in_attr4_p[1u].z - fs_in_attr4_p[0u].z;
    precise float _708 = fs_in_attr4_p[2u].z - fs_in_attr4_p[0u].z;
    precise float _710 = fma(_708, gl_BaryCoordEXT.z, fma(_702, gl_BaryCoordEXT.y, fs_in_attr4_p[0u].z)) * _591;
    precise float _726 = uintBitsToFloat(ssbo_4_1.data[50u + buf3_dword_off]) * _710;
    precise float _727 = _726 + uintBitsToFloat(ssbo_4_1.data[51u + buf3_dword_off]);
    precise float _729 = uintBitsToFloat(ssbo_4_1.data[46u + buf3_dword_off]) * _710;
    precise float _730 = _729 + uintBitsToFloat(ssbo_4_1.data[47u + buf3_dword_off]);
    precise float _732 = uintBitsToFloat(ssbo_4_1.data[49u + buf3_dword_off]) * _611;
    precise float _733 = _732 + _727;
    precise float _735 = uintBitsToFloat(ssbo_4_1.data[45u + buf3_dword_off]) * _611;
    precise float _736 = _735 + _730;
    precise float _738 = uintBitsToFloat(ssbo_4_1.data[48u + buf3_dword_off]) * _610;
    precise float _739 = _738 + _733;
    precise float _741 = uintBitsToFloat(ssbo_4_1.data[44u + buf3_dword_off]) * _610;
    precise float _742 = _741 + _736;
    float _743 = 1.0 / _739;
    precise float _744 = _742 * _743;
    uint _766 = ((floatBitsToUint((uintBitsToFloat(ssbo_4_1.data[176u + buf3_dword_off]) < _744) ? 1.4012984643248170709237295832899e-45 : 0.0) + uint(_744 > uintBitsToFloat(ssbo_4_1.data[177u + buf3_dword_off]))) + uint(_744 > uintBitsToFloat(ssbo_4_1.data[178u + buf3_dword_off]))) << 2u;
    float _767 = uintBitsToFloat(ssbo_4_1.data[6u + buf3_dword_off]);
    precise float _768 = _767 * 0.0;
    precise float _769 = _768 + _617;
    float _770 = uintBitsToFloat(ssbo_4_1.data[7u + buf3_dword_off]);
    precise float _772 = _770 * 2.0;
    precise float _773 = _772 + _619;
    precise float _780 = _767 * 2.0;
    precise float _781 = _780 + _617;
    precise float _782 = _770 * 0.0;
    precise float _783 = _782 + _619;
    vec4 _790 = texture(sampler2D(fs_img3, fs_samp1), vec2(_617, _619));
    float _791 = _790.x;
    vec4 _796 = texture(sampler2D(fs_img3, fs_samp1), vec2(_769, _773));
    float _797 = _796.x;
    vec4 _802 = texture(sampler2D(fs_img3, fs_samp1), vec2(_781, _783));
    float _803 = _802.x;
    uint _806 = ((_766 + 28u) * 4u) + buf3_dword_off;
    vec4 _823 = vec4(vec4(ssbo_4_3.data[_806], ssbo_4_3.data[_806 + 1u], ssbo_4_3.data[_806 + 2u], ssbo_4_3.data[_806 + 3u]));
    vec4 _825 = vec4(_823.x, _823.y, _823.z, _823.w);
    uint _831 = ((_766 + 29u) * 4u) + buf3_dword_off;
    vec4 _848 = vec4(vec4(ssbo_4_3.data[_831], ssbo_4_3.data[_831 + 1u], ssbo_4_3.data[_831 + 2u], ssbo_4_3.data[_831 + 3u]));
    vec4 _849 = vec4(_848.x, _848.y, _848.z, _848.w);
    uint _855 = ((_766 + 31u) * 4u) + buf3_dword_off;
    vec4 _872 = vec4(vec4(ssbo_4_3.data[_855], ssbo_4_3.data[_855 + 1u], ssbo_4_3.data[_855 + 2u], ssbo_4_3.data[_855 + 3u]));
    vec4 _873 = vec4(_872.x, _872.y, _872.z, _872.w);
    uint _879 = ((_766 + 30u) * 4u) + buf3_dword_off;
    vec4 _896 = vec4(vec4(ssbo_4_3.data[_879], ssbo_4_3.data[_879 + 1u], ssbo_4_3.data[_879 + 2u], ssbo_4_3.data[_879 + 3u]));
    vec4 _897 = vec4(_896.x, _896.y, _896.z, _896.w);
    precise float _906 = fs_in_attr5_p[1u].z - fs_in_attr5_p[0u].z;
    precise float _912 = fs_in_attr5_p[1u].y - fs_in_attr5_p[0u].y;
    precise float _918 = fs_in_attr5_p[2u].z - fs_in_attr5_p[0u].z;
    precise float _919 = fma(_918, gl_BaryCoordEXT.z, fma(_906, gl_BaryCoordEXT.y, fs_in_attr5_p[0u].z));
    precise float _924 = fs_in_attr5_p[1u].x - fs_in_attr5_p[0u].x;
    precise float _930 = fs_in_attr5_p[2u].y - fs_in_attr5_p[0u].y;
    precise float _931 = fma(_930, gl_BaryCoordEXT.z, fma(_912, gl_BaryCoordEXT.y, fs_in_attr5_p[0u].y));
    uint _935 = floatBitsToUint(max(-_919, -_919));
    precise float _967 = fs_in_attr5_p[2u].x - fs_in_attr5_p[0u].x;
    precise float _968 = fma(_967, gl_BaryCoordEXT.z, fma(_924, gl_BaryCoordEXT.y, fs_in_attr5_p[0u].x));
    precise float _969 = _387.x + _373.x;
    uint _973 = floatBitsToUint(max(-_931, -_931));
    precise float _976 = _387.y + _373.y;
    precise float _977 = _395.x + _969;
    uint _981 = floatBitsToUint(max(-_968, -_968));
    float _986 = uintBitsToFloat(subgroupQuadBroadcast(_935, 0u));
    precise float _987 = uintBitsToFloat(subgroupQuadBroadcast(_935, 2u)) - _986;
    precise float _988 = _395.y + _976;
    precise float _990 = fma(2.0, _977, -3.0);
    precise float _994 = uintBitsToFloat(subgroupQuadBroadcast(_935, 1u)) - _986;
    float _997 = uintBitsToFloat(subgroupQuadBroadcast(_973, 0u));
    precise float _998 = uintBitsToFloat(subgroupQuadBroadcast(_973, 2u)) - _997;
    precise float _1002 = _987 * _987;
    precise float _1004 = fma(2.0, _988, -3.0);
    precise float _1005 = _990 * _990;
    precise float _1008 = uintBitsToFloat(subgroupQuadBroadcast(_973, 1u)) - _997;
    float _1010 = uintBitsToFloat(subgroupQuadBroadcast(_981, 0u));
    precise float _1011 = uintBitsToFloat(subgroupQuadBroadcast(_981, 2u)) - _1010;
    precise float _1015 = _994 * _994;
    precise float _1017 = _987 * _987;
    precise float _1018 = _998 * _998;
    precise float _1019 = _1018 + (((_987 == 0.0) || (_987 == 0.0)) ? 0.0 : _1002);
    precise float _1023 = _614 * _614;
    precise float _1025 = _1004 * _1004;
    precise float _1026 = _1025 + _1005;
    precise float _1029 = uintBitsToFloat(subgroupQuadBroadcast(_981, 1u)) - _1010;
    precise float _1030 = _994 * _994;
    precise float _1031 = _1008 * _1008;
    precise float _1032 = _1031 + (((_994 == 0.0) || (_994 == 0.0)) ? 0.0 : _1015);
    precise float _1033 = _998 * _998;
    precise float _1034 = _1033 + _1017;
    precise float _1035 = _1011 * _1011;
    precise float _1036 = _1035 + _1019;
    precise float _1066 = _613 * _613;
    precise float _1067 = _1066 + (((_614 == 0.0) || (_614 == 0.0)) ? 0.0 : _1023);
    precise float _1068 = 1.0 - clamp(_1026, 0.0, 1.0);
    precise float _1069 = _1008 * _1008;
    precise float _1070 = _1069 + _1030;
    precise float _1071 = _1029 * _1029;
    precise float _1072 = _1071 + _1032;
    precise float _1073 = _1011 * _1011;
    precise float _1074 = _1073 + _1034;
    float _1075 = inversesqrt(_1036);
    precise float _1080 = _612 * _612;
    precise float _1081 = _1080 + _1067;
    float _1082 = sqrt(_1068);
    precise float _1083 = _1029 * _1029;
    precise float _1084 = _1083 + _1070;
    float _1085 = inversesqrt(_1072);
    bool _1086 = _1074 > 0.0;
    precise float _1090 = _987 * _1075;
    precise float _1093 = uintBitsToFloat(ssbo_3_1.data[8u + buf2_dword_off]) * _302;
    precise float _1094 = _1093 + uintBitsToFloat(ssbo_3_1.data[10u + buf2_dword_off]);
    precise float _1096 = uintBitsToFloat(ssbo_3_1.data[9u + buf2_dword_off]) * _308;
    precise float _1097 = _1096 + uintBitsToFloat(ssbo_3_1.data[11u + buf2_dword_off]);
    precise float _1099 = _283 * uintBitsToFloat(ssbo_3_1.data[36u + buf2_dword_off]);
    precise float _1100 = _1099 + uintBitsToFloat(ssbo_3_1.data[38u + buf2_dword_off]);
    precise float _1102 = _289 * uintBitsToFloat(ssbo_3_1.data[37u + buf2_dword_off]);
    precise float _1103 = _1102 + uintBitsToFloat(ssbo_3_1.data[39u + buf2_dword_off]);
    float _1104 = inversesqrt(_1081);
    precise float _1105 = _636 * _1082;
    precise float _1109 = _994 * _1085;
    precise float _1114 = _998 * _1075;
    precise float _1117 = _791 - _797;
    bool _1118 = _1084 > 0.0;
    vec4 _1123 = texture(sampler2D(fs_img4, fs_samp2), vec2(_1094, _1097));
    float _1124 = _1123.x;
    precise float _1148 = _614 * _1104;
    float _1149 = ((_614 == 0.0) || (_1104 == 0.0)) ? 0.0 : _1148;
    precise float _1150 = _637 * _1082;
    precise float _1151 = _520 * _1004;
    precise float _1152 = _1151 + _1105;
    precise float _1153 = _791 - _803;
    precise float _1154 = _791 + _803;
    precise float _1158 = _1008 * _1085;
    precise float _1164 = _1011 * _1075;
    precise float _1167 = (_1086 ? (((_987 == 0.0) || (_1075 == 0.0)) ? 0.0 : _1090) : 0.0) * _1117;
    precise float _1171 = _613 * _1104;
    float _1172 = ((_613 == 0.0) || (_1104 == 0.0)) ? 0.0 : _1171;
    precise float _1174 = uintBitsToFloat(_638) * _1082;
    precise float _1175 = _515 * _1004;
    precise float _1176 = _1175 + _1150;
    precise float _1177 = _1149 * _990;
    precise float _1178 = _1177 + _1152;
    precise float _1179 = _797 + _1154;
    precise float _1183 = _1029 * _1085;
    precise float _1188 = (_1118 ? (((_994 == 0.0) || (_1085 == 0.0)) ? 0.0 : _1109) : 0.0) * _1153;
    precise float _1189 = _1188 + _1167;
    precise float _1193 = _612 * _1104;
    float _1194 = ((_612 == 0.0) || (_1104 == 0.0)) ? 0.0 : _1193;
    precise float _1195 = _510 * _1004;
    precise float _1196 = _1195 + _1174;
    precise float _1197 = _1172 * _990;
    precise float _1198 = _1197 + _1176;
    precise float _1202 = _1178 * _1178;
    precise float _1205 = _1179 * 0.6639003753662109375;
    precise float _1207 = _1205 + (-1.0);
    precise float _1209 = (_1086 ? (((_1011 == 0.0) || (_1075 == 0.0)) ? 0.0 : _1164) : 0.0) * _1117;
    precise float _1210 = (_1118 ? (((_1008 == 0.0) || (_1085 == 0.0)) ? 0.0 : _1158) : 0.0) * _1153;
    precise float _1211 = _1210 + fma(_1086 ? (((_998 == 0.0) || (_1075 == 0.0)) ? 0.0 : _1114) : 0.0, _1117, 1.0);
    precise float _1215 = _1189 * _1189;
    precise float _1225 = fs_in_attr0_p[1u].w - fs_in_attr0_p[0u].w;
    precise float _1227 = _825.z * _710;
    precise float _1228 = _1227 + _825.w;
    precise float _1229 = _849.z * _710;
    precise float _1230 = _1229 + _849.w;
    precise float _1231 = _873.z * _710;
    precise float _1232 = _1231 + _873.w;
    precise float _1233 = _1194 * _990;
    precise float _1234 = _1233 + _1196;
    precise float _1235 = _1198 * _1198;
    precise float _1236 = _1235 + (((_1178 == 0.0) || (_1178 == 0.0)) ? 0.0 : _1202);
    precise float _1239 = (-abs(_1207)) + 1.0;
    precise float _1240 = (_1118 ? (((_1029 == 0.0) || (_1085 == 0.0)) ? 0.0 : _1183) : 0.0) * _1153;
    precise float _1241 = _1240 + _1209;
    precise float _1242 = _1211 * _1211;
    precise float _1243 = _1242 + (((_1189 == 0.0) || (_1189 == 0.0)) ? 0.0 : _1215);
    precise float _1245 = _302 * uintBitsToFloat(ssbo_3_1.data[4u + buf2_dword_off]);
    precise float _1246 = _1245 + uintBitsToFloat(ssbo_3_1.data[6u + buf2_dword_off]);
    precise float _1248 = uintBitsToFloat(ssbo_3_1.data[5u + buf2_dword_off]) * _308;
    precise float _1249 = _1248 + uintBitsToFloat(ssbo_3_1.data[7u + buf2_dword_off]);
    precise float _1251 = _283 * uintBitsToFloat(ssbo_3_1.data[32u + buf2_dword_off]);
    precise float _1252 = _1251 + uintBitsToFloat(ssbo_3_1.data[34u + buf2_dword_off]);
    precise float _1254 = _289 * uintBitsToFloat(ssbo_3_1.data[33u + buf2_dword_off]);
    precise float _1255 = _1254 + uintBitsToFloat(ssbo_3_1.data[35u + buf2_dword_off]);
    precise float _1260 = fs_in_attr0_p[2u].w - fs_in_attr0_p[0u].w;
    precise float _1262 = _897.z * _710;
    precise float _1263 = _1262 + _897.w;
    precise float _1264 = _825.y * _611;
    precise float _1265 = _1264 + _1228;
    precise float _1266 = _849.y * _611;
    precise float _1267 = _1266 + _1230;
    precise float _1268 = _873.y * _611;
    precise float _1269 = _1268 + _1232;
    precise float _1270 = _1234 * _1234;
    precise float _1271 = _1270 + _1236;
    precise float _1274 = (-abs(_1207)) * _1239;
    precise float _1275 = _1274 + _1239;
    precise float _1276 = _1241 * _1241;
    precise float _1277 = _1276 + _1243;
    precise float _1279 = _897.y * _611;
    precise float _1280 = _1279 + _1263;
    precise float _1281 = _825.x * _610;
    precise float _1282 = _1281 + _1265;
    precise float _1283 = _849.x * _610;
    precise float _1284 = _1283 + _1267;
    precise float _1285 = _873.x * _610;
    precise float _1286 = _1285 + _1269;
    vec4 _1291 = texture(sampler2D(fs_img6, fs_samp2), vec2(_1246, _1249));
    float _1292 = _1291.x;
    float _1293 = _1291.y;
    float _1294 = _1291.z;
    vec4 _1299 = texture(sampler2D(fs_img7, fs_samp2), vec2(_1252, _1255));
    float _1300 = _1299.x;
    float _1301 = _1299.y;
    float _1302 = _1299.z;
    float _1303 = inversesqrt(_1271);
    precise float _1304 = 1.0 - _1275;
    float _1305 = inversesqrt(_1277);
    uint _1306 = uint(fma(_1260, gl_BaryCoordEXT.z, fma(_1225, gl_BaryCoordEXT.y, fs_in_attr0_p[0u].w))) * 13u;
    precise float _1307 = _897.x * _610;
    precise float _1308 = _1307 + _1280;
    float _1309 = 1.0 / _1286;
    float _1310 = uintBitsToFloat(ssbo_4_1.data[75u + buf3_dword_off]);
    precise float _1311 = _1286 * _1310;
    precise float _1312 = _1311 + _1282;
    float _1314 = uintBitsToFloat(ssbo_4_1.data[74u + buf3_dword_off]);
    precise float _1315 = (-_1286) * _1314;
    precise float _1316 = _1315 + _1284;
    precise float _1320 = _1178 * _1303;
    precise float _1325 = _1189 * _1305;
    precise float _1328 = (((_1189 == 0.0) || (_1305 == 0.0)) ? 0.0 : _1325) * 4.0;
    precise float _1329 = 1.0 - _1304;
    precise float _1331 = _1286 * _1314;
    precise float _1332 = _1331 + _1282;
    precise float _1333 = _1286 * _1310;
    precise float _1334 = _1333 + _1284;
    precise float _1335 = _1308 * _1309;
    precise float _1336 = _1312 * _1309;
    precise float _1337 = _1316 * _1309;
    precise float _1338 = (((_1178 == 0.0) || (_1303 == 0.0)) ? 0.0 : _1320) * _1329;
    precise float _1339 = _1338 + _1328;
    precise float _1340 = _1332 * _1309;
    precise float _1341 = _1334 * _1309;
    precise float _1343 = (-_1286) * _1314;
    precise float _1344 = _1343 + _1282;
    precise float _1346 = (-_1286) * _1310;
    precise float _1347 = _1346 + _1284;
    precise float _1358 = _1234 * _1303;
    precise float _1363 = _1198 * _1303;
    float _1364 = ((_1198 == 0.0) || (_1303 == 0.0)) ? 0.0 : _1363;
    precise float _1368 = _1241 * _1305;
    precise float _1370 = (((_1241 == 0.0) || (_1305 == 0.0)) ? 0.0 : _1368) * 4.0;
    precise float _1374 = _1339 * _1339;
    precise float _1376 = _1344 * _1309;
    precise float _1377 = _1347 * _1309;
    precise float _1379 = (-_1286) * _1310;
    precise float _1380 = _1379 + _1282;
    precise float _1381 = _1314 * _1286;
    precise float _1382 = _1381 + _1284;
    precise float _1398 = (((_1234 == 0.0) || (_1303 == 0.0)) ? 0.0 : _1358) * _1329;
    precise float _1399 = _1398 + _1370;
    precise float _1400 = _1364 * _1364;
    precise float _1401 = _1400 + (((_1339 == 0.0) || (_1339 == 0.0)) ? 0.0 : _1374);
    precise float _1402 = _1380 * _1309;
    precise float _1403 = _1382 * _1309;
    precise float _1411 = _1399 * _1399;
    precise float _1412 = _1411 + _1401;
    precise float _1414 = 10.0 + _561;
    vec4 _1420 = vec4(ssbo_5_3.data[((_1306 + 12u) * 4u) + buf4_dword_off], 0.0, 0.0, 0.0);
    vec4 _1421 = vec4(_1420.x, _1420.y, _1420.z, _1420.x);
    float _1422 = _1421.x;
    float _1430 = inversesqrt(_1412);
    precise float _1435 = _1399 * _1430;
    float _1436 = ((_1399 == 0.0) || (_1430 == 0.0)) ? 0.0 : _1435;
    precise float _1437 = 10.0 * (1.0 / _1414);
    precise float _1438 = _1436 * _1437;
    precise float _1439 = 1.0 - _619;
    precise float _1441 = _1438 * uintBitsToFloat(ssbo_2_1.data[78u + buf1_dword_off]);
    precise float _1442 = _1441 + _617;
    vec4 _1448 = vec4(ssbo_5_3.data[(((_1306 + 8u) * 4u) + 3u) + buf4_dword_off], 0.0, 0.0, 0.0);
    vec4 _1449 = vec4(_1448.x, _1448.y, _1448.z, _1448.x);
    float _1450 = _1449.x;
    vec4 _1455 = texture(sampler2D(fs_img9, fs_samp1), vec2(_1442, _1439));
    precise float _1459 = texture(sampler2D(fs_img5, fs_samp2), vec2(_1100, _1103)).x - _1124;
    precise float _1460 = _615 * _1459;
    precise float _1461 = _1460 + _1124;
    precise float _1465 = _1339 * _1430;
    float _1466 = ((_1339 == 0.0) || (_1430 == 0.0)) ? 0.0 : _1465;
    precise float _1470 = _1364 * _1430;
    float _1471 = ((_1364 == 0.0) || (_1430 == 0.0)) ? 0.0 : _1470;
    precise float _1499 = _919 * _919;
    precise float _1504 = _931 * _931;
    precise float _1505 = _1504 + (((_919 == 0.0) || (_919 == 0.0)) ? 0.0 : _1499);
    precise float _1506 = _968 * _968;
    precise float _1507 = _1506 + _1505;
    float _1508 = inversesqrt(_1507);
    float _1509 = uintBitsToFloat(ssbo_6_1.data[6u + buf5_dword_off]);
    precise float _1510 = _919 * _1508;
    precise float _1511 = _1510 + _1509;
    float _1513 = uintBitsToFloat(ssbo_6_1.data[2u + buf5_dword_off]);
    precise float _1514 = _919 * _1508;
    precise float _1515 = _1514 + _1513;
    float _1516 = uintBitsToFloat(ssbo_6_1.data[5u + buf5_dword_off]);
    precise float _1517 = _931 * _1508;
    precise float _1518 = _1517 + _1516;
    precise float _1522 = _1511 * _1511;
    precise float _1525 = uintBitsToFloat(ssbo_7_1.data[8u + buf6_dword_off]) * _1461;
    precise float _1528 = uintBitsToFloat(ssbo_4_1.data[42u + buf3_dword_off]) * _710;
    precise float _1529 = _1528 + uintBitsToFloat(ssbo_4_1.data[43u + buf3_dword_off]);
    float _1530 = uintBitsToFloat(ssbo_6_1.data[1u + buf5_dword_off]);
    precise float _1531 = _931 * _1508;
    precise float _1532 = _1531 + _1530;
    precise float _1536 = _1515 * _1515;
    float _1538 = uintBitsToFloat(ssbo_6_1.data[4u + buf5_dword_off]);
    precise float _1539 = _968 * _1508;
    precise float _1540 = _1539 + _1538;
    precise float _1541 = _1518 * _1518;
    precise float _1542 = _1541 + (((_1511 == 0.0) || (_1511 == 0.0)) ? 0.0 : _1522);
    precise float _1544 = 13.0 * _1525;
    precise float _1546 = uintBitsToFloat(ssbo_4_1.data[38u + buf3_dword_off]) * _710;
    precise float _1547 = _1546 + uintBitsToFloat(ssbo_4_1.data[39u + buf3_dword_off]);
    precise float _1549 = uintBitsToFloat(ssbo_4_1.data[41u + buf3_dword_off]) * _611;
    precise float _1550 = _1549 + _1529;
    float _1551 = uintBitsToFloat(ssbo_6_1.data[0u + buf5_dword_off]);
    precise float _1552 = _968 * _1508;
    precise float _1553 = _1552 + _1551;
    precise float _1554 = _1532 * _1532;
    precise float _1555 = _1554 + (((_1515 == 0.0) || (_1515 == 0.0)) ? 0.0 : _1536);
    precise float _1556 = _1540 * _1540;
    precise float _1557 = _1556 + _1542;
    precise float _1559 = 0.00390625 * _1544;
    precise float _1561 = uintBitsToFloat(ssbo_4_1.data[37u + buf3_dword_off]) * _611;
    precise float _1562 = _1561 + _1547;
    precise float _1564 = uintBitsToFloat(ssbo_4_1.data[40u + buf3_dword_off]) * _610;
    precise float _1565 = _1564 + _1550;
    precise float _1566 = _1553 * _1553;
    precise float _1567 = _1566 + _1555;
    float _1568 = inversesqrt(_1557);
    precise float _1572 = _919 * _1508;
    float _1573 = ((_919 == 0.0) || (_1508 == 0.0)) ? 0.0 : _1572;
    float _1578 = exp2(_1559);
    precise float _1580 = uintBitsToFloat(ssbo_4_1.data[36u + buf3_dword_off]) * _610;
    precise float _1581 = _1580 + _1562;
    precise float _1582 = _1565 * _743;
    precise float _1583 = _744 * _744;
    float _1584 = inversesqrt(_1567);
    precise float _1588 = _1511 * _1568;
    float _1589 = ((_1511 == 0.0) || (_1568 == 0.0)) ? 0.0 : _1588;
    precise float _1646 = _931 * _1508;
    float _1647 = ((_931 == 0.0) || (_1508 == 0.0)) ? 0.0 : _1646;
    precise float _1648 = _1581 * _743;
    precise float _1649 = _1582 * _1582;
    precise float _1650 = _1649 + _1583;
    precise float _1654 = _1515 * _1584;
    float _1655 = ((_1515 == 0.0) || (_1584 == 0.0)) ? 0.0 : _1654;
    precise float _1659 = _1518 * _1568;
    float _1660 = ((_1518 == 0.0) || (_1568 == 0.0)) ? 0.0 : _1659;
    float _1661 = uintBitsToFloat(ssbo_6_1.data[3u + buf5_dword_off]);
    precise float _1663 = _1578 * 0.01000213623046875;
    precise float _1664 = _1663 + _1661;
    precise float _1665 = _1573 * _1589;
    precise float _1689 = _968 * _1508;
    float _1690 = ((_968 == 0.0) || (_1508 == 0.0)) ? 0.0 : _1689;
    precise float _1691 = _1573 * _1466;
    precise float _1692 = _1648 * _1648;
    precise float _1693 = _1692 + _1650;
    precise float _1697 = _1532 * _1584;
    float _1698 = ((_1532 == 0.0) || (_1584 == 0.0)) ? 0.0 : _1697;
    precise float _1702 = _1540 * _1568;
    float _1703 = ((_1540 == 0.0) || (_1568 == 0.0)) ? 0.0 : _1702;
    precise float _1704 = _1466 * _1655;
    precise float _1705 = _1466 * _1589;
    precise float _1706 = _1661 * _1578;
    float _1708 = uintBitsToFloat(ssbo_6_1.data[7u + buf5_dword_off]);
    precise float _1709 = _1578 * 0.01000213623046875;
    precise float _1710 = _1709 + _1708;
    precise float _1711 = _1573 * _1655;
    precise float _1712 = _1647 * _1660;
    precise float _1713 = _1712 + _1665;
    precise float _1730 = _1647 * _1471;
    precise float _1731 = _1730 + _1691;
    precise float _1733 = 0.25 * vec4(textureLod(sampler2DShadow(fs_img8, fs_samp3), vec3(vec2(_1336, _1337), _1335), 0.0), 0.0, 0.0, 0.0).x;
    float _1735 = uintBitsToFloat(ssbo_4_1.data[73u + buf3_dword_off]);
    precise float _1739 = _1553 * _1584;
    float _1740 = ((_1553 == 0.0) || (_1584 == 0.0)) ? 0.0 : _1739;
    precise float _1741 = _1698 * _1471;
    precise float _1742 = _1741 + _1704;
    precise float _1743 = _1660 * _1471;
    precise float _1744 = _1743 + _1705;
    precise float _1745 = _1706 * (1.0 / _1664);
    precise float _1746 = _1708 * _1578;
    precise float _1748 = _1647 * _1698;
    precise float _1749 = _1748 + _1711;
    precise float _1750 = _1690 * _1703;
    precise float _1751 = _1750 + _1713;
    bool _1764 = (_1294 == 0.0) && (_1293 == 0.0);
    precise float _1765 = _1690 * _1436;
    precise float _1766 = _1765 + _1731;
    bool _1768 = (_1302 == 0.0) && (_1301 == 0.0);
    precise float _1769 = vec4(textureLod(sampler2DShadow(fs_img8, fs_samp3), vec3(vec2(_1340, _1341), _1335), 0.0), 0.0, 0.0, 0.0).x * 0.25;
    precise float _1770 = _1769 + _1733;
    precise float _1772 = uintBitsToFloat(ssbo_4_1.data[72u + buf3_dword_off]) * _1735;
    precise float _1773 = _1735 * sqrt(_1693);
    precise float _1774 = _1740 * _1436;
    precise float _1775 = _1774 + _1742;
    precise float _1777 = _1703 * _1436;
    precise float _1778 = _1777 + _1744;
    float _1780 = max(1.0, _1745);
    precise float _1781 = _1746 * (1.0 / _1710);
    precise float _1782 = _1690 * _1740;
    precise float _1783 = _1782 + _1749;
    precise float _1785 = 1.0 - clamp(_1751, 0.0, 1.0);
    precise float _1798 = 1.0 - clamp(_1766, 0.0, 1.0);
    float _1799 = _1764 ? _1292 : _1294;
    float _1800 = _1764 ? _1292 : _1293;
    precise float _1803 = vec4(textureLod(sampler2DShadow(fs_img8, fs_samp3), vec3(vec2(_1376, _1377), _1335), 0.0), 0.0, 0.0, 0.0).x * 0.25;
    precise float _1804 = _1803 + _1770;
    precise float _1806 = _1772 + (-_1773);
    precise float _1808 = _1513 * _1466;
    precise float _1809 = _1509 * _1466;
    precise float _1814 = fs_in_attr2_p[1u].x - fs_in_attr2_p[0u].x;
    float _1816 = max(1.0, _1781);
    precise float _1819 = 1.0 - clamp(_1783, 0.0, 1.0);
    precise float _1822 = _1780 * 0.125;
    precise float _1823 = _1822 + 0.25;
    precise float _1825 = _1300 - _1292;
    precise float _1826 = (_1768 ? _1300 : _1301) - _1800;
    precise float _1827 = (_1768 ? _1300 : _1302) - _1799;
    precise float _1829 = uintBitsToFloat(ssbo_6_1.data[49u + buf5_dword_off]) * _1471;
    precise float _1831 = uintBitsToFloat(ssbo_6_1.data[53u + buf5_dword_off]) * _1471;
    precise float _1833 = uintBitsToFloat(ssbo_6_1.data[57u + buf5_dword_off]) * _1471;
    precise float _1834 = vec4(textureLod(sampler2DShadow(fs_img8, fs_samp3), vec3(vec2(_1402, _1403), _1335), 0.0), 0.0, 0.0, 0.0).x * 0.25;
    precise float _1835 = _1834 + _1804;
    precise float _1836 = _1422 * clamp(_1806, 0.0, 1.0);
    precise float _1837 = _1530 * _1471;
    precise float _1838 = _1837 + _1808;
    precise float _1839 = _1516 * _1471;
    precise float _1840 = _1839 + _1809;
    precise float _1845 = fs_in_attr2_p[2u].x - fs_in_attr2_p[0u].x;
    precise float _1846 = fma(_1845, gl_BaryCoordEXT.z, fma(_1814, gl_BaryCoordEXT.y, fs_in_attr2_p[0u].x));
    precise float _1847 = _1780 * log2(clamp(_1775, 0.0, 1.0));
    precise float _1848 = _1816 * log2(clamp(_1778, 0.0, 1.0));
    precise float _1851 = 5.0 * log2(_1785);
    precise float _1852 = 0.125 * _1816;
    precise float _1853 = _1852 + 0.25;
    precise float _1855 = uintBitsToFloat(ssbo_6_1.data[32u + buf5_dword_off]) * _1823;
    precise float _1857 = uintBitsToFloat(ssbo_6_1.data[33u + buf5_dword_off]) * _1823;
    precise float _1859 = uintBitsToFloat(ssbo_6_1.data[34u + buf5_dword_off]) * _1823;
    precise float _1860 = 5.0 * log2(_1798);
    precise float _1861 = _615 * _1825;
    precise float _1862 = _1861 + _1292;
    precise float _1863 = _615 * _1826;
    precise float _1864 = _1863 + _1800;
    precise float _1865 = _615 * _1827;
    precise float _1866 = _1865 + _1799;
    precise float _1868 = uintBitsToFloat(ssbo_6_1.data[48u + buf5_dword_off]) * _1436;
    precise float _1869 = _1868 + _1829;
    precise float _1871 = uintBitsToFloat(ssbo_6_1.data[52u + buf5_dword_off]) * _1436;
    precise float _1872 = _1871 + _1831;
    precise float _1874 = uintBitsToFloat(ssbo_6_1.data[56u + buf5_dword_off]) * _1436;
    precise float _1875 = _1874 + _1833;
    precise float _1876 = 1.0 - _1835;
    precise float _1878 = uintBitsToFloat(ssbo_4_1.data[76u + buf3_dword_off]) * _1836;
    precise float _1880 = uintBitsToFloat(ssbo_4_1.data[77u + buf3_dword_off]) * _1836;
    precise float _1882 = uintBitsToFloat(ssbo_4_1.data[78u + buf3_dword_off]) * _1836;
    precise float _1883 = _1551 * _1436;
    precise float _1884 = _1883 + _1838;
    precise float _1885 = _1538 * _1436;
    precise float _1886 = _1885 + _1840;
    float _1887 = exp2(_1847);
    float _1888 = exp2(_1848);
    precise float _1889 = 5.0 * log2(_1819);
    float _1890 = exp2(_1851);
    precise float _1891 = _1846 * _1855;
    precise float _1892 = _1846 * _1857;
    precise float _1893 = _1846 * _1859;
    precise float _1895 = uintBitsToFloat(ssbo_6_1.data[36u + buf5_dword_off]) * _1853;
    precise float _1897 = uintBitsToFloat(ssbo_6_1.data[37u + buf5_dword_off]) * _1853;
    precise float _1899 = uintBitsToFloat(ssbo_6_1.data[38u + buf5_dword_off]) * _1853;
    precise float _1903 = uintBitsToFloat(ssbo_6_1.data[50u + buf5_dword_off]) * _1466;
    precise float _1904 = _1903 + _1869;
    precise float _1906 = uintBitsToFloat(ssbo_6_1.data[54u + buf5_dword_off]) * _1466;
    precise float _1907 = _1906 + _1872;
    precise float _1909 = uintBitsToFloat(ssbo_6_1.data[58u + buf5_dword_off]) * _1466;
    precise float _1910 = _1909 + _1875;
    precise float _1912 = (-_1876) * _1878;
    precise float _1913 = _1912 + _1422;
    precise float _1915 = (-_1876) * _1880;
    precise float _1916 = _1915 + _1422;
    precise float _1918 = (-_1876) * _1882;
    precise float _1919 = _1918 + _1422;
    float _1921 = clamp(max(_1886, _1886), 0.0, 1.0);
    float _1922 = exp2(_1889);
    precise float _1923 = _1862 + _1890;
    precise float _1924 = _1864 + _1890;
    precise float _1925 = _1866 + _1890;
    precise float _1927 = _1884 * 16.0;
    float _1928 = clamp(_1927, 0.0, 1.0);
    precise float _1929 = _1886 * 16.0;
    float _1930 = clamp(_1929, 0.0, 1.0);
    precise float _1931 = _1887 * _1891;
    precise float _1932 = _1887 * _1892;
    precise float _1933 = _1887 * _1893;
    precise float _1934 = _1888 * _1895;
    precise float _1935 = _1888 * _1897;
    precise float _1936 = _1888 * _1899;
    precise float _1938 = uintBitsToFloat(ssbo_2_1.data[84u + buf1_dword_off]) * exp2(_1860);
    precise float _1939 = _1938 + uintBitsToFloat(ssbo_2_1.data[85u + buf1_dword_off]);
    precise float _1941 = uintBitsToFloat(ssbo_6_1.data[51u + buf5_dword_off]) + _1904;
    precise float _1943 = uintBitsToFloat(ssbo_6_1.data[55u + buf5_dword_off]) + _1907;
    precise float _1945 = uintBitsToFloat(ssbo_6_1.data[59u + buf5_dword_off]) + _1910;
    precise float _1946 = (-1.0) + _1913;
    precise float _1947 = (-1.0) + _1916;
    precise float _1948 = (-1.0) + _1919;
    float _1950 = clamp(max(_1884, _1884), 0.0, 1.0);
    precise float _1952 = (-_1862) * _1921;
    precise float _1953 = _1952 + _1921;
    precise float _1955 = (-_1864) * _1921;
    precise float _1956 = _1955 + _1921;
    precise float _1958 = (-_1866) * _1921;
    precise float _1959 = _1958 + _1921;
    precise float _1961 = uintBitsToFloat(ssbo_6_1.data[16u + buf5_dword_off]) * _1846;
    precise float _1963 = uintBitsToFloat(ssbo_6_1.data[17u + buf5_dword_off]) * _1846;
    precise float _1965 = uintBitsToFloat(ssbo_6_1.data[18u + buf5_dword_off]) * _1846;
    precise float _1966 = _1862 + _1922;
    precise float _1967 = _1864 + _1922;
    precise float _1968 = _1866 + _1922;
    precise float _1970 = (-_1862) * _1890;
    precise float _1971 = _1970 + _1923;
    precise float _1973 = (-_1864) * _1890;
    precise float _1974 = _1973 + _1924;
    precise float _1976 = (-_1866) * _1890;
    precise float _1977 = _1976 + _1925;
    precise float _1978 = _1928 * _1931;
    precise float _1979 = _1928 * _1932;
    precise float _1980 = _1928 * _1933;
    precise float _1981 = _1930 * _1934;
    precise float _1982 = _1930 * _1935;
    precise float _1983 = _1930 * _1936;
    precise float _1987 = 1.0 - _1939;
    precise float _1992 = (-_1862) * _1950;
    precise float _1993 = _1992 + _1950;
    precise float _1995 = (-_1864) * _1950;
    precise float _1996 = _1995 + _1950;
    precise float _1998 = (-_1866) * _1950;
    precise float _1999 = _1998 + _1950;
    precise float _2000 = _1913 * _1961;
    precise float _2001 = _1916 * _1963;
    precise float _2002 = _1919 * _1965;
    precise float _2004 = uintBitsToFloat(ssbo_6_1.data[20u + buf5_dword_off]) * _1953;
    precise float _2006 = uintBitsToFloat(ssbo_6_1.data[21u + buf5_dword_off]) * _1956;
    precise float _2008 = uintBitsToFloat(ssbo_6_1.data[22u + buf5_dword_off]) * _1959;
    precise float _2010 = (-_1862) * _1922;
    precise float _2011 = _2010 + _1966;
    precise float _2013 = (-_1864) * _1922;
    precise float _2014 = _2013 + _1967;
    precise float _2016 = (-_1866) * _1922;
    precise float _2017 = _2016 + _1968;
    precise float _2018 = _1913 * _1978;
    precise float _2019 = _1916 * _1979;
    precise float _2020 = _1919 * _1980;
    precise float _2021 = _1971 * _1981;
    precise float _2022 = _1974 * _1982;
    precise float _2023 = _1977 * _1983;
    uint _2024 = 0u + buf7_dword_off;
    precise float _2027 = _1939 * _1455.x;
    precise float _2028 = _1939 * _1455.y;
    precise float _2029 = _1939 * _1455.z;
    precise float _2030 = max(0.0, _1941) * _1987;
    precise float _2031 = max(0.0, _1943) * _1987;
    precise float _2032 = max(0.0, _1945) * _1987;
    precise float _2033 = _1422 * fma(_1450, _1946, 1.0);
    precise float _2034 = _1422 * fma(_1450, _1947, 1.0);
    precise float _2035 = _1422 * fma(_1450, _1948, 1.0);
    precise float _2036 = _2000 * _1993;
    precise float _2037 = _2036 + _2004;
    precise float _2038 = _2001 * _1996;
    precise float _2039 = _2038 + _2006;
    precise float _2040 = _2002 * _1999;
    precise float _2041 = _2040 + _2008;
    precise float _2042 = _2018 * _2011;
    precise float _2043 = _2042 + _2021;
    precise float _2044 = _2019 * _2014;
    precise float _2045 = _2044 + _2022;
    precise float _2046 = _2020 * _2017;
    precise float _2047 = _2046 + _2023;
    float _2049;
    float _2050;
    float _2051;
    float _2052;
    float _2053;
    float _2054;
    _2049 = _2037;
    _2050 = _2039;
    _2051 = _2041;
    _2052 = _2043;
    _2053 = _2045;
    _2054 = _2047;
    uint _2127;
    precise float _2238;
    precise float _2240;
    precise float _2242;
    precise float _2244;
    precise float _2246;
    precise float _2248;
    uint _2048 = 0u;
    for (;;)
    {
        if (int(ssbo_8_1.data[_2024]) <= int(_2048))
        {
            break;
        }
        else
        {
            uint _2056 = _2048 << 2u;
            uint _2059 = ((_2056 + 1u) * 4u) + buf7_dword_off;
            vec4 _2076 = vec4(vec4(ssbo_8_3.data[_2059], ssbo_8_3.data[_2059 + 1u], ssbo_8_3.data[_2059 + 2u], ssbo_8_3.data[_2059 + 3u]));
            vec4 _2077 = vec4(_2076.x, _2076.y, _2076.z, _2076.w);
            float _2081 = _2077.w;
            uint _2084 = ((_2056 + 2u) * 4u) + buf7_dword_off;
            vec4 _2101 = vec4(vec4(ssbo_8_3.data[_2084], ssbo_8_3.data[_2084 + 1u], ssbo_8_3.data[_2084 + 2u], ssbo_8_3.data[_2084 + 3u]));
            vec4 _2102 = vec4(_2101.x, _2101.y, _2101.z, _2101.w);
            float _2106 = _2102.w;
            uint _2109 = ((_2056 + 3u) * 4u) + buf7_dword_off;
            vec4 _2122 = vec4(vec3(ssbo_8_3.data[_2109], ssbo_8_3.data[_2109 + 1u], ssbo_8_3.data[_2109 + 2u]), 0.0);
            vec4 _2123 = vec4(_2122.x, _2122.y, _2122.z, _2122.w);
            _2127 = _2048 + 1u;
            precise float _2128 = _919 + _2077.z;
            precise float _2129 = _931 + _2077.y;
            precise float _2133 = _2128 * _2128;
            precise float _2135 = _968 + _2077.x;
            precise float _2136 = _2129 * _2129;
            precise float _2137 = _2136 + (((_2128 == 0.0) || (_2128 == 0.0)) ? 0.0 : _2133);
            precise float _2138 = _2135 * _2135;
            precise float _2139 = _2138 + _2137;
            float _2140 = inversesqrt(_2139);
            precise float _2144 = _2128 * _2140;
            float _2145 = ((_2128 == 0.0) || (_2140 == 0.0)) ? 0.0 : _2144;
            precise float _2149 = _2129 * _2140;
            float _2150 = ((_2129 == 0.0) || (_2140 == 0.0)) ? 0.0 : _2149;
            precise float _2151 = _919 * _1508;
            precise float _2152 = _2151 + _2145;
            precise float _2156 = _2135 * _2140;
            float _2157 = ((_2135 == 0.0) || (_2140 == 0.0)) ? 0.0 : _2156;
            precise float _2158 = _931 * _1508;
            precise float _2159 = _2158 + _2150;
            precise float _2163 = _2152 * _2152;
            precise float _2165 = _968 * _1508;
            precise float _2166 = _2165 + _2157;
            precise float _2167 = _2159 * _2159;
            precise float _2168 = _2167 + (((_2152 == 0.0) || (_2152 == 0.0)) ? 0.0 : _2163);
            precise float _2169 = _2166 * _2166;
            precise float _2170 = _2169 + _2168;
            float _2171 = inversesqrt(_2170);
            precise float _2175 = _2152 * _2171;
            precise float _2180 = _2159 * _2171;
            precise float _2182 = _1578 * 0.01000213623046875;
            precise float _2183 = _2182 + _2106;
            precise float _2184 = _1466 * (((_2152 == 0.0) || (_2171 == 0.0)) ? 0.0 : _2175);
            precise float _2185 = _1466 * _2145;
            precise float _2189 = _2166 * _2171;
            precise float _2191 = _1578 * _2106;
            precise float _2193 = (((_2159 == 0.0) || (_2171 == 0.0)) ? 0.0 : _2180) * _1471;
            precise float _2194 = _2193 + _2184;
            precise float _2195 = _1471 * _2150;
            precise float _2196 = _2195 + _2185;
            precise float _2197 = _2191 * (1.0 / _2183);
            precise float _2198 = (((_2166 == 0.0) || (_2171 == 0.0)) ? 0.0 : _2189) * _1436;
            precise float _2199 = _2198 + _2194;
            precise float _2201 = _1436 * _2157;
            precise float _2202 = _2201 + _2196;
            float _2203 = clamp(_2202, 0.0, 1.0);
            precise float _2204 = _2128 * _2128;
            float _2205 = max(1.0, _2197);
            precise float _2207 = _2129 * _2129;
            precise float _2208 = _2207 + _2204;
            precise float _2209 = _2205 * log2(clamp(_2199, 0.0, 1.0));
            precise float _2211 = _2135 * _2135;
            precise float _2212 = _2211 + _2208;
            float _2213 = exp2(_2209);
            precise float _2215 = 0.0999755859375 * log2(_2203);
            precise float _2217 = _2081 * _2212;
            precise float _2219 = _2123.x * _2213;
            precise float _2220 = _2123.y * _2213;
            precise float _2221 = _2123.z * _2213;
            float _2222 = exp2(_2215);
            precise float _2223 = (1.0 / _2212) - _2081;
            precise float _2224 = 1.0 - clamp(_2217, 0.0, 1.0);
            precise float _2225 = _2219 * _2222;
            precise float _2226 = _2220 * _2222;
            precise float _2227 = _2221 * _2222;
            float _2228 = max(0.0, _2223);
            precise float _2229 = _2102.x * _2203;
            precise float _2230 = _2102.y * _2203;
            precise float _2231 = _2102.z * _2203;
            precise float _2232 = _2224 * _2225;
            precise float _2233 = _2224 * _2226;
            precise float _2234 = _2224 * _2227;
            precise float _2235 = 0.125 * _2205;
            precise float _2236 = _2235 + 0.25;
            precise float _2237 = _2229 * _2228;
            _2238 = _2237 + _2049;
            precise float _2239 = _2230 * _2228;
            _2240 = _2239 + _2050;
            precise float _2241 = _2231 * _2228;
            _2242 = _2241 + _2051;
            precise float _2243 = _2232 * _2236;
            _2244 = _2243 + _2052;
            precise float _2245 = _2233 * _2236;
            _2246 = _2245 + _2053;
            precise float _2247 = _2234 * _2236;
            _2248 = _2247 + _2054;
            if (true)
            {
                _2048 = _2127;
                _2049 = _2238;
                _2050 = _2240;
                _2051 = _2242;
                _2052 = _2244;
                _2053 = _2246;
                _2054 = _2248;
                continue;
            }
            else
            {
                break;
            }
        }
    }
    precise float _2289 = _1149 * _1466;
    precise float _2290 = _1471 * _1172;
    precise float _2291 = _2290 + _2289;
    precise float _2292 = _1436 * _1194;
    precise float _2293 = _2292 + _2291;
    float _2296 = uintBitsToFloat(ssbo_1_1.data[_188]);
    precise float _2297 = _1437 * _2293;
    precise float _2298 = _2296 * uintBitsToFloat(ssbo_2_1.data[68u + buf1_dword_off]);
    precise float _2299 = _2298 + _302;
    precise float _2300 = _2296 * uintBitsToFloat(ssbo_2_1.data[69u + buf1_dword_off]);
    precise float _2301 = _2300 + _308;
    precise float _2305 = uintBitsToFloat(ssbo_2_1.data[70u + buf1_dword_off]) * _2296;
    precise float _2306 = _2305 + _283;
    precise float _2308 = uintBitsToFloat(ssbo_2_1.data[71u + buf1_dword_off]) * _2296;
    precise float _2309 = _2308 + _289;
    precise float _2313 = uintBitsToFloat(ssbo_3_1.data[0u + buf2_dword_off]) * _2299;
    precise float _2314 = _2313 + uintBitsToFloat(ssbo_3_1.data[2u + buf2_dword_off]);
    precise float _2316 = uintBitsToFloat(ssbo_3_1.data[1u + buf2_dword_off]) * _2301;
    precise float _2317 = _2316 + uintBitsToFloat(ssbo_3_1.data[3u + buf2_dword_off]);
    precise float _2319 = uintBitsToFloat(ssbo_3_1.data[28u + buf2_dword_off]) * _2306;
    precise float _2320 = _2319 + uintBitsToFloat(ssbo_3_1.data[30u + buf2_dword_off]);
    precise float _2322 = uintBitsToFloat(ssbo_3_1.data[29u + buf2_dword_off]) * _2309;
    precise float _2323 = _2322 + uintBitsToFloat(ssbo_3_1.data[31u + buf2_dword_off]);
    precise float _2325 = uintBitsToFloat(ssbo_2_1.data[79u + buf1_dword_off]) * _2297;
    precise float _2326 = _2325 + _617;
    vec4 _2331 = texture(sampler2D(fs_img10, fs_samp4), vec2(_2314, _2317));
    float _2332 = _2331.x;
    float _2333 = _2331.y;
    float _2334 = _2331.z;
    float _2335 = _2331.w;
    vec4 _2340 = texture(sampler2D(fs_img11, fs_samp4), vec2(_2320, _2323));
    vec4 _2349 = texture(sampler2D(fs_img12, fs_samp1), vec2(_2326, _619));
    vec4 _2358 = texture(sampler2D(fs_img12, fs_samp1), vec2(_617, _619));
    float _2359 = _2358.x;
    float _2360 = _2358.y;
    float _2361 = _2358.z;
    precise float _2366 = _2031 * _2034;
    precise float _2367 = _2366 + _2050;
    precise float _2368 = _2030 * _2033;
    precise float _2369 = _2368 + _2049;
    precise float _2370 = _2028 * _2034;
    precise float _2371 = _2370 + _2053;
    uint _2373 = ((_1306 + 7u) * 4u) + buf4_dword_off;
    vec4 _2390 = vec4(vec4(ssbo_5_3.data[_2373], ssbo_5_3.data[_2373 + 1u], ssbo_5_3.data[_2373 + 2u], ssbo_5_3.data[_2373 + 3u]));
    vec4 _2391 = vec4(_2390.x, _2390.y, _2390.z, _2390.w);
    float _2392 = _2391.x;
    float _2393 = _2391.y;
    float _2394 = _2391.z;
    precise float _2396 = _2032 * _2035;
    precise float _2397 = _2396 + _2051;
    precise float _2398 = _2027 * _2033;
    precise float _2399 = _2398 + _2052;
    precise float _2400 = _2029 * _2035;
    precise float _2401 = _2400 + _2054;
    precise float _2436 = _636 * _1573;
    precise float _2437 = _1647 * _637;
    precise float _2438 = _2437 + _2436;
    precise float _2440 = _1690 * uintBitsToFloat(_638);
    precise float _2441 = _2440 + _2438;
    float _2444 = uintBitsToFloat(ssbo_2_1.data[87u + buf1_dword_off]);
    precise float _2445 = uintBitsToFloat(ssbo_2_1.data[88u + buf1_dword_off]) - _2444;
    precise float _2446 = clamp(_2441, 0.0, 1.0) * _2445;
    precise float _2447 = _2446 + _2444;
    precise float _2448 = _2340.y - _2333;
    bool _2449 = _2349.w == 0.0;
    precise float _2450 = _2340.x - _2332;
    precise float _2451 = _615 * _2448;
    precise float _2452 = _2451 + _2333;
    precise float _2454 = _2340.z - _2334;
    precise float _2455 = _615 * _2450;
    precise float _2456 = _2455 + _2332;
    precise float _2458 = uintBitsToFloat(ssbo_7_1.data[1u + buf6_dword_off]) * _2452;
    precise float _2460 = _1987 * (_2449 ? _2349.y : _2360);
    precise float _2470 = _615 * _2454;
    precise float _2471 = _2470 + _2334;
    precise float _2473 = uintBitsToFloat(ssbo_7_1.data[0u + buf6_dword_off]) * _2456;
    float _2475 = uintBitsToFloat(ssbo_1_1.data[12u + buf0_dword_off]);
    precise float _2476 = _1987 * (_2449 ? _2349.x : _2359);
    precise float _2478 = _2367 * _2458;
    precise float _2479 = _2478 + (-_2460);
    precise float _2481 = uintBitsToFloat(ssbo_7_1.data[2u + buf6_dword_off]) * _2471;
    precise float _2483 = uintBitsToFloat(ssbo_7_1.data[5u + buf6_dword_off]) * _2475;
    precise float _2484 = _1987 * (_2449 ? _2349.z : _2361);
    precise float _2486 = _2369 * _2473;
    precise float _2487 = _2486 + (-_2476);
    float _2488 = uintBitsToFloat(ssbo_2_1.data[86u + buf1_dword_off]);
    precise float _2489 = _2488 * _2479;
    precise float _2490 = _2489 + _2460;
    precise float _2492 = uintBitsToFloat(ssbo_7_1.data[4u + buf6_dword_off]) * _2475;
    precise float _2494 = _2397 * _2481;
    precise float _2495 = _2494 + (-_2484);
    precise float _2496 = _2488 * _2487;
    precise float _2497 = _2496 + _2476;
    precise float _2498 = _2483 * _2371;
    precise float _2499 = _2498 + _2490;
    precise float _2513 = uintBitsToFloat(ssbo_7_1.data[6u + buf6_dword_off]) * _2475;
    precise float _2514 = _2488 * _2495;
    precise float _2515 = _2514 + _2484;
    precise float _2516 = _2492 * _2399;
    precise float _2517 = _2516 + _2497;
    precise float _2518 = _2499 * _2393;
    precise float _2531 = _2513 * _2401;
    precise float _2532 = _2531 + _2515;
    precise float _2533 = _2517 * _2392;
    precise float _2536 = (-_919) * (-_919);
    precise float _2538 = 0.586610019207000732421875 * _2518;
    precise float _2539 = _2532 * _2394;
    precise float _2542 = (-_968) * (-_968);
    precise float _2543 = _2542 + _2536;
    float _2544 = uintBitsToFloat(ssbo_9_1.data[10u + buf8_dword_off]);
    precise float _2546 = _2533 * 0.2989099919795989990234375;
    precise float _2547 = _2546 + _2538;
    precise float _2563 = uintBitsToFloat(ssbo_9_1.data[9u + buf8_dword_off]) * _2544;
    precise float _2565 = _2539 * 0.11448000371456146240234375;
    precise float _2566 = _2565 + _2547;
    precise float _2568 = _2544 * sqrt(_2543);
    precise float _2569 = _2568 + (-_2563);
    precise float _2570 = (-1.0) + _2566;
    precise float _2574 = uintBitsToFloat(ssbo_9_1.data[7u + buf8_dword_off]) * _2570;
    precise float _2575 = _2574 + 1.0;
    precise float _2577 = uintBitsToFloat(ssbo_9_1.data[15u + buf8_dword_off]) - _931;
    float _2578 = uintBitsToFloat(ssbo_9_1.data[14u + buf8_dword_off]);
    float _2579 = uintBitsToFloat(ssbo_9_1.data[8u + buf8_dword_off]);
    precise float _2581 = _2579 * (-exp2(-_2569));
    precise float _2583 = uintBitsToFloat(ssbo_9_1.data[4u + buf8_dword_off]) * _2575;
    precise float _2585 = uintBitsToFloat(ssbo_9_1.data[5u + buf8_dword_off]) * _2575;
    precise float _2587 = uintBitsToFloat(ssbo_9_1.data[6u + buf8_dword_off]) * _2575;
    precise float _2588 = _2578 * _2577;
    precise float _2590 = uintBitsToFloat(ssbo_9_1.data[13u + buf8_dword_off]) * _2578;
    precise float _2591 = _2579 + _2581;
    float _2592 = clamp(_2591, 0.0, 1.0);
    precise float _2594 = (-_2517) * _2392;
    precise float _2595 = _2594 + _2583;
    precise float _2597 = (-_2499) * _2393;
    precise float _2598 = _2597 + _2585;
    precise float _2600 = (-_2532) * _2394;
    precise float _2601 = _2600 + _2587;
    precise float _2602 = _2340.w - _2335;
    precise float _2607 = fs_in_attr2_p[1u].w - fs_in_attr2_p[0u].w;
    precise float _2610 = _2588 + (-_2590);
    precise float _2613 = uintBitsToFloat(ssbo_9_1.data[19u + buf8_dword_off]) * _2570;
    precise float _2614 = _2613 + 1.0;
    precise float _2615 = _2592 * _2595;
    precise float _2616 = _2615 + _2533;
    precise float _2617 = _2592 * _2598;
    precise float _2618 = _2617 + _2518;
    precise float _2619 = _2592 * _2601;
    precise float _2620 = _2619 + _2539;
    precise float _2622 = uintBitsToFloat(ssbo_4_1.data[68u + buf3_dword_off]) - texture(sampler2D(fs_img13, fs_samp5), vec2(_617, _619)).x;
    precise float _2623 = _615 * _2602;
    precise float _2624 = _2623 + _2335;
    precise float _2629 = fs_in_attr2_p[2u].w - fs_in_attr2_p[0u].w;
    precise float _2630 = fma(_2629, gl_BaryCoordEXT.z, fma(_2607, gl_BaryCoordEXT.y, fs_in_attr2_p[0u].w));
    precise float _2632 = uintBitsToFloat(ssbo_9_1.data[12u + buf8_dword_off]) * clamp(_2610, 0.0, 1.0);
    float _2633 = clamp(_2632, 0.0, 1.0);
    precise float _2636 = uintBitsToFloat(ssbo_9_1.data[16u + buf8_dword_off]) * _2614;
    precise float _2637 = _2636 + (-_2616);
    precise float _2640 = uintBitsToFloat(ssbo_9_1.data[17u + buf8_dword_off]) * _2614;
    precise float _2641 = _2640 + (-_2618);
    precise float _2644 = uintBitsToFloat(ssbo_9_1.data[18u + buf8_dword_off]) * _2614;
    precise float _2645 = _2644 + (-_2620);
    precise float _2647 = _2624 * _2630;
    precise float _2648 = _2633 * _2637;
    precise float _2649 = _2648 + _2616;
    precise float _2650 = _2633 * _2641;
    precise float _2651 = _2650 + _2618;
    precise float _2652 = _2633 * _2645;
    precise float _2653 = _2652 + _2620;
    precise float _2657 = (-uintBitsToFloat(ssbo_4_1.data[70u + buf3_dword_off])) * (1.0 / _2622);
    precise float _2658 = _2657 + (-_561);
    precise float _2659 = _2630 * _2647;
    precise float _2660 = _2658 * _2447;
    float _2661 = clamp(_2660, 0.0, 1.0);
    precise float _2662 = _2649 - _2359;
    precise float _2663 = _2651 - _2360;
    precise float _2664 = _2653 - _2361;
    precise float _2665 = _2659 * _2391.w;
    precise float _2666 = _2661 * _2662;
    precise float _2667 = _2666 + _2359;
    precise float _2668 = _2661 * _2663;
    precise float _2669 = _2668 + _2360;
    precise float _2670 = _2661 * _2664;
    precise float _2671 = _2670 + _2361;
    // bbport: the surface for the WATER_SURFACE pass: the ripple normal's world x and z (y up),
    // the negated view depth (which marks a water pixel), and how much of the water the game
    // shows over what is behind it (_2661, which fades in with the water's depth; the game's
    // colour _2667.. is dropped). Where it shows none, the pixel is left as it is.
    if (_2661 < 1.0 / 64.0) {
        discard;
    }
    const vec3 ripple = normalize(vec3(_1399, _1364, _1339));
    // The water's own colour: the game's diffuse term without the light's shape, that is its
    // opacity (_2488) times its colour maps (_2473..) times the material's own sun colour (the
    // Hunter's Nightmare's blood is 1% of pure red under a sun of 18). One channel per pixel,
    // the three in turn along a row, coded as a whole log step (1-31) above the fade's 6-bit
    // fraction (WaterOwnColour in rt_bounce.comp).
    const vec3 own = _2488 * _1846 *
                     vec3(_2473 * uintBitsToFloat(ssbo_6_1.data[16u + buf5_dword_off]),
                          _2458 * uintBitsToFloat(ssbo_6_1.data[17u + buf5_dword_off]),
                          _2481 * uintBitsToFloat(ssbo_6_1.data[18u + buf5_dword_off]));
    const ivec2 at = ivec2(gl_FragCoord.xy);
    const float channel = max(own[(at.x + at.y) % 3], 0.0);
    const float step_of =
        channel < 0.006 ? 0.0 : clamp(round(31.0 + 3.0 * log2(channel / 8.0)), 1.0, 31.0);
    // Restore the slow-fading water's optical weight where the depth gap is large enough.
    // Project the gap onto world Y to keep shallow water at the bank from gaining weight.
    float water_weight = _2661;
    if (_2444 == 0.2 && _2445 == 0.0 && _2488 == 1.0 && _2658 > 0.0 && !isinf(_2658)) {
        const float vertical_gap = _2658 * abs(_1647);
        if (vertical_gap > 0.0 && !isinf(vertical_gap)) {
            water_weight = max(water_weight, smoothstep(0.10, 0.20, vertical_gap));
        }
    }
    frag_color0 = vec4(ripple.x, ripple.z, -_561, step_of + round(water_weight * 63.0) / 64.0);
#if defined(WATER_PRECISE_COLOR) || defined(WATER_TINT_FADE)
    // Carry the original tint fade relative to the packed optical weight, where it increased.
    const float optical_step = round(water_weight * 63.0);
    const float tint_fade = optical_step > round(_2661 * 63.0)
                                ? min(_2661 / (optical_step / 63.0), 1.0)
                                : 1.0;
#ifdef WATER_PRECISE_COLOR
    water_color = vec4(max(own, vec3(0.0)), tint_fade);
#else
    water_tint = tint_fade;
#endif
#endif
}
