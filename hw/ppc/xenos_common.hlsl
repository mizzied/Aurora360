/*
 * Xenos (Xbox 360 GPU) on Direct3D 12: shared shader library (HLSL).
 *
 * A port of xenos_common.metal for xenos_d3d12.c, compiled at run time with
 * DXC (Shader Model 6, HLSL 2021).  It keeps the Metal library's structure
 * and semantics so the two can be compared function by function:
 *
 *   Metal                          HLSL
 *   device [const] uint *p         [RW]StructuredBuffer<uint> (bound as a
 *                                  root descriptor at the same byte offset)
 *   constant T &a                  ConstantBuffer<T> (root constants)
 *   thread T &x                    inout / out T x
 *   as_type<float>/<uint>          asfloat / asuint
 *   select(a, b, c)                select(c, b, a)   (argument order!)
 *   raster_order_group             RasterizerOrdered* views
 *
 * Port status: number formats, EDRAM addressing, render target pack and
 * unpack, the resolve / clear / memory-write kernels (XE_BASE), vertex
 * fetch, texture fetch from guest memory, the guest VS kernel (XE_VS),
 * primitive assembly (XE_ASM) and the guest PS with the ROV output merger
 * (XE_PS).  Still to port from xenos_common.metal: memory export, host
 * textures (xe_untile, tfetch_hw), render-backend specialisation
 * (function constants), and the host render target paths.
 *
 * Semantics follow Xenia (shader_interpreter.cc, the ROV output merger,
 * xenos.cc conversions) and the software renderer in xenos_gpu.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define XE_EDRAM_WORDS  2621440u            /* 10 MiB */
#define XE_RAM_MASK     0x1fffffffu

/*
 * Internal resolution scale (X360_D3D12_SCALE, XE_SCALE defined by
 * xenos_d3d12.c): every guest pixel is XE_SCALE x XE_SCALE sub-pixels.
 *
 * Memory at scale is made of XE_SS interleaved planes: dword i of the
 * EDRAM becomes the dwords i * XE_SS + sub, and plane `sub` holds what the
 * guest's own resolution would give with its pixels moved by that fraction
 * of a pixel.  So the guest's address arithmetic (tiles, 64bpp samples,
 * the swapped halves of depth tiles, one format aliased onto another)
 * holds for every plane as it is.  Plane XE_SUB is the one guest memory
 * gets: its sub-pixels are the nearest to the guest's pixel centres that
 * the same edges cover.
 *
 * Resolved memory is kept the same way, in a pool of 4 KiB guest pages
 * (XE_SS times as large each) that follows the mirror of guest RAM in one
 * buffer.  Between them is a page table: the dword index of each guest
 * page in the pool, 0 = the page exists only in the mirror, at 1x.
 */
#ifndef XE_SCALE
#define XE_SCALE 1
#endif
#define XE_SS       uint(XE_SCALE * XE_SCALE)
#define XE_SUB      uint((XE_SCALE / 2) * (XE_SCALE + 1))
#define XE_PT_BASE  0x08000000u             /* dword index: after 512 MiB */
#if XE_SCALE > 1 && defined(XE_PS)
#define XE_HIRES                            /* textures may be at scale */
#endif

/*
 * Guest RAM.  Metal makes it read-only unless the shader exports to memory;
 * here it is always the one root UAV (u0) the backend binds, so every
 * pipeline sees the same view of it.
 */
#define XE_RAM RWStructuredBuffer<uint>

/* Metal names the HLSL library lacks (used by translated guest shaders) */
#define FLT_MAX 3.402823466e+38f
#define INFINITY asfloat(0x7f800000u)

/* ------------------------------------------------------------------ */
/* per-draw parameters (layout shared with xenos_d3d12.c)              */

struct XeDraw {
    uint count;         /* guest vertices = VS invocations */
    uint prim;          /* VGT primitive type */
    uint index_mode;    /* 0 = DMA, 1 = immediate, 2 = auto */
    uint index_base;    /* DMA: byte address, immediate: word offset */
    uint index_endian;
    uint index32;
    uint ninterp;       /* interpolators exported by the VS */
    uint vtx_base;      /* first float4 of the draw in the post-VS buffer */
    uint stride;        /* float4s per post-VS vertex */
    uint rt_w, rt_h;    /* render pass size (pixels) */
    uint corner_base;   /* prim 0x40: word offset of the corner table */
    uint hires;         /* bit n: texture n has pages at scale (XE_HIRES) */
};
#if defined(XE_VS) || defined(XE_PS) || defined(XE_ASM)
ConstantBuffer<XeDraw> g_draw : register(b0);
#endif

struct XeResolveArgs {
    int x0, y0, x1, y1;         /* EDRAM pixel rectangle */
    uint copy;                  /* do the copy */
    uint clear_color, clear_depth;
    uint pad;
};

/*
 * Register snapshot: words 0..1023 = registers 0x2000..0x23ff, words
 * 1024.. = registers 0x4000..0x49ff (ALU, fetch, bool and loop constants).
 */
uint reg(StructuredBuffer<uint> st, uint r)
{
    return r >= 0x4000u ? st[1024u + (r - 0x4000u)] : st[r - 0x2000u];
}

float regf(StructuredBuffer<uint> st, uint r)
{
    return asfloat(reg(st, r));
}

/* Metal's clz (count leading zeros; 32 for 0) */
uint xe_clz(uint x)
{
    return x ? 31u - firstbithigh(x) : 32u;
}

/* ------------------------------------------------------------------ */
/* memory                                                              */

uint gswap(uint v, uint e)
{
    switch (e & 3u) {
    case 1u: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    case 2u: return (v << 24) | ((v & 0xff00u) << 8) | ((v >> 8) & 0xff00u) |
                    (v >> 24);
    case 3u: return (v << 16) | (v >> 16);
    }
    return v;
}

uint rd32(XE_RAM ram, uint addr, uint e)
{
    return gswap(ram[(addr & XE_RAM_MASK) >> 2], e);
}

/* 2D tiled layout (Xenia / UModel): element index of (x, y) */
uint tiled_offset(uint x, uint y, uint pitch, uint log_bpb)
{
    uint aw = (pitch + 31u) & ~31u;
    uint macro_ = ((x >> 5) + (y >> 5) * (aw >> 5)) << (log_bpb + 7u);
    uint micro = ((x & 7u) + ((y & 0xeu) << 2)) << log_bpb;
    uint off = macro_ + ((micro & ~0xfu) << 1) + (micro & 0xfu) + ((y & 1u) << 4);
    return (((off & ~0x1ffu) << 3) + ((y & 16u) << 7) + ((off & 0x1c0u) << 2) +
            (((((y & 8u) >> 2) + (x >> 3)) & 3u) << 6) + (off & 0x3fu)) >> log_bpb;
}

/* 3D tiled layout (Xenia texture_address.h Tiled3D): byte offset of block
 * (x, y, z); pitch and height in blocks, aligned to 32 */
uint tiled_offset_3d(uint x, uint y, uint z, uint pitch, uint height,
                     uint log_bpb)
{
    uint outer = ((((z >> 2) * (height >> 4) + (y >> 4)) * (pitch >> 5)) +
                  (x >> 5)) << 7;
    uint inner = ((z & 3u) << 5) | (((y >> 1) & 3u) << 3) | (x & 7u);
    uint oib = (outer | inner) << log_bpb;
    uint bank = ((y >> 3) ^ (z >> 2)) & 1u;
    uint pipe = ((x >> 3) & 3u) ^ (bank << 1);
    return ((y & 1u) << 4) | (pipe << 6) | (bank << 11) | (oib & 0xfu) |
           (((oib >> 4) & 1u) << 5) | (((oib >> 5) & 7u) << 8) |
           ((oib >> 8) << 12);
}

/* ------------------------------------------------------------------ */
/* number formats                                                      */

/* Xenos 16-bit float: no infinity/NaN, exponent 31 is a normal number */
float xhalf2f(uint h)
{
    uint s = (h >> 15) & 1u, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
    float v = e == 0u ? float(m) * 5.9604644775390625e-8f
                      : ldexp(float(m | 0x400u), float(int(e) - 25));
    return s ? -v : v;
}

uint f2xhalf(float f)
{
    if (isnan(f)) {
        return 0u;
    }
    uint s = f < 0.0f ? 0x8000u : 0u;
    float a = min(abs(f), 131008.0f);
    uint u = asuint(a);
    int e = int((u >> 23) & 0xffu) - 127 + 15;
    uint m = u & 0x7fffffu;
    if (e <= 0) {
        if (e < -10) {
            return s;
        }
        m |= 0x800000u;
        uint sh = uint(14 - e);
        uint r = m >> sh;
        uint rem = m & ((1u << sh) - 1u), half_ = 1u << (sh - 1u);
        r += (rem > half_ || (rem == half_ && (r & 1u))) ? 1u : 0u;
        return s | r;
    }
    uint r2 = (uint(e) << 10) | (m >> 13);
    uint rem2 = m & 0x1fffu;
    r2 += (rem2 > 0x1000u || (rem2 == 0x1000u && (r2 & 1u))) ? 1u : 0u;
    return s | min(r2, 0x7fffu);
}

float f7e3_to_f32(uint f10)
{
    f10 &= 0x3ffu;
    if (!f10) {
        return 0.0f;
    }
    uint mant = f10 & 0x7fu, ex = f10 >> 7;
    if (!ex) {
        uint lz = xe_clz(mant) - 24u;
        ex = uint(1 - int(lz));
        mant = (mant << lz) & 0x7fu;
    }
    return asfloat(((ex + 124u) << 23) | (mant << 16));
}

uint f32_to_7e3(float f)
{
    f = isnan(f) ? 0.0f : clamp(f, 0.0f, 31.875f);
    uint u = asuint(f);
    uint b;
    if (u < 0x3e800000u) {
        uint sh = min(125u - (u >> 23), 24u);
        b = ((u & 0x7fffffu) | 0x800000u) >> sh;
    } else {
        b = u - (124u << 23);
    }
    return ((b + 0x7fffu + ((b >> 16) & 1u)) >> 16) & 0x3ffu;
}

uint f32_to_20e4(float f)
{
    if (!(f > 0.0f)) {
        return 0u;
    }
    uint u = asuint(f);
    if (u >= 0x3ffffff8u) {
        return 0xffffffu;
    }
    if (u < 0x38800000u) {
        uint sh = min(113u - (u >> 23), 24u);
        u = (0x800000u | (u & 0x7fffffu)) >> sh;
    } else {
        u += 0xc8000000u;
    }
    u += 3u + ((u >> 3) & 1u);
    return (u >> 3) & 0xffffffu;
}

float f20e4_to_f32(uint f24)
{
    f24 &= 0xffffffu;
    if (!f24) {
        return 0.0f;
    }
    uint mant = f24 & 0xfffffu, ex = f24 >> 20;
    if (!ex) {
        uint lz = xe_clz(mant) - 11u;
        ex = uint(1 - int(lz));
        mant = (mant << lz) & 0xfffffu;
    }
    return asfloat(((ex + 112u) << 23) | (mant << 3));
}

/* piecewise-linear gamma (Xenia xenos.cc) */
float pwl_to_linear(float g)
{
    g = clamp(isnan(g) ? 0.0f : g, 0.0f, 1.0f);
    float scale, offset;
    if (g >= 96.0f / 255.0f) {
        if (g >= 192.0f / 255.0f) {
            scale = 8.0f / 1024.0f; offset = -1024.0f;
        } else {
            scale = 4.0f / 1024.0f; offset = -256.0f;
        }
    } else if (g >= 64.0f / 255.0f) {
        scale = 2.0f / 1024.0f; offset = -64.0f;
    } else {
        scale = 1.0f / 1024.0f; offset = 0.0f;
    }
    float l = g * ((255.0f * 1024.0f) * scale) + offset;
    l += trunc(l * scale);
    return l * (1.0f / 1023.0f);
}

float linear_to_pwl(float l)
{
    l = clamp(isnan(l) ? 0.0f : l, 0.0f, 1.0f);
    float scale, offset;
    if (l >= 128.0f / 1023.0f) {
        if (l >= 512.0f / 1023.0f) {
            scale = 1023.0f / 8.0f; offset = 128.0f / 255.0f;
        } else {
            scale = 1023.0f / 4.0f; offset = 64.0f / 255.0f;
        }
    } else if (l >= 64.0f / 1023.0f) {
        scale = 1023.0f / 2.0f; offset = 32.0f / 255.0f;
    } else {
        scale = 1023.0f; offset = 0.0f;
    }
    return trunc(l * scale) * (1.0f / 255.0f) + offset;
}

float sat(float v)
{
    return isnan(v) ? 0.0f : clamp(v, 0.0f, 1.0f);
}

uint xe_unorm(float v, float maxv)
{
    return uint(floor(sat(v) * maxv + 0.5f));
}

/* 16-bit fixed point render target components: [-32, 32) */
uint fixed16(float v)
{
    v = isnan(v) ? 0.0f : clamp(v, -32.0f, 32767.0f / 1024.0f);
    return uint(int(floor(v * 1024.0f + 0.5f))) & 0xffffu;
}

float unfixed16(uint v)
{
    return max(float(int(v << 16) >> 16) * (1.0f / 1024.0f), -32.0f);
}

/* ------------------------------------------------------------------ */
/* EDRAM: 2048 tiles of 80x16 32-bit samples (40x16 for 64bpp)         */

uint edram_addr(uint base_tile, uint pitch_samples, uint xs, uint ys, bool wide)
{
    uint tiles_x = ((pitch_samples + 79u) / 80u) * (wide ? 2u : 1u);
    uint tw = wide ? 40u : 80u;
    uint tile = base_tile + (ys >> 4) * tiles_x + xs / tw;
    uint in_ = (ys & 15u) * tw + xs % tw;
    return (tile * 1280u + in_ * (wide ? 2u : 1u)) % XE_EDRAM_WORDS;
}

/*
 * Depth surfaces keep the two 40-sample halves of every 80x16 tile swapped
 * relative to colour (as Xenia).  It shows when a guest aliases one onto
 * the other, e.g. restores a depth buffer by drawing the resolved depth as
 * an 8888 colour target over the depth tiles.
 */
uint edram_daddr(uint base_tile, uint pitch_samples, uint xs, uint ys)
{
    uint c = xs % 80u;
    return edram_addr(base_tile, pitch_samples,
                      xs - c + (c < 40u ? c + 40u : c - 40u), ys, false);
}

bool rt_wide(uint fmt)
{
    return fmt == 5u || fmt == 7u || fmt == 15u;
}

/* RB_COLOR_INFO format -> float4 */
float4 rt_unpack(uint fmt, uint w0, uint w1)
{
    switch (fmt) {
    case 0u:
        return float4(float(w0 & 0xffu), float((w0 >> 8) & 0xffu),
                      float((w0 >> 16) & 0xffu), float(w0 >> 24)) / 255.0f;
    case 1u:
        return float4(pwl_to_linear(float(w0 & 0xffu) / 255.0f),
                      pwl_to_linear(float((w0 >> 8) & 0xffu) / 255.0f),
                      pwl_to_linear(float((w0 >> 16) & 0xffu) / 255.0f),
                      float(w0 >> 24) / 255.0f);
    case 2u: case 10u:
        return float4(float(w0 & 0x3ffu) / 1023.0f,
                      float((w0 >> 10) & 0x3ffu) / 1023.0f,
                      float((w0 >> 20) & 0x3ffu) / 1023.0f,
                      float(w0 >> 30) / 3.0f);
    case 3u: case 12u:
        return float4(f7e3_to_f32(w0), f7e3_to_f32(w0 >> 10),
                      f7e3_to_f32(w0 >> 20), float(w0 >> 30) / 3.0f);
    case 4u:
        return float4(unfixed16(w0), unfixed16(w0 >> 16), 0.0f, 1.0f);
    case 5u:
        return float4(unfixed16(w0), unfixed16(w0 >> 16), unfixed16(w1),
                      unfixed16(w1 >> 16));
    case 6u:
        return float4(xhalf2f(w0 & 0xffffu), xhalf2f(w0 >> 16), 0.0f, 1.0f);
    case 7u:
        return float4(xhalf2f(w0 & 0xffffu), xhalf2f(w0 >> 16),
                      xhalf2f(w1 & 0xffffu), xhalf2f(w1 >> 16));
    case 14u:
        return float4(asfloat(w0), 0.0f, 0.0f, 1.0f);
    case 15u:
        return float4(asfloat(w0), asfloat(w1), 0.0f, 1.0f);
    }
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}

uint2 rt_pack(uint fmt, float4 c)
{
    switch (fmt) {
    case 0u:
        return uint2(xe_unorm(c.x, 255.0f) | xe_unorm(c.y, 255.0f) << 8 |
                     xe_unorm(c.z, 255.0f) << 16 | xe_unorm(c.w, 255.0f) << 24, 0u);
    case 1u:
        return uint2(xe_unorm(linear_to_pwl(c.x), 255.0f) |
                     xe_unorm(linear_to_pwl(c.y), 255.0f) << 8 |
                     xe_unorm(linear_to_pwl(c.z), 255.0f) << 16 |
                     xe_unorm(c.w, 255.0f) << 24, 0u);
    case 2u: case 10u:
        return uint2(xe_unorm(c.x, 1023.0f) | xe_unorm(c.y, 1023.0f) << 10 |
                     xe_unorm(c.z, 1023.0f) << 20 | xe_unorm(c.w, 3.0f) << 30, 0u);
    case 3u: case 12u:
        return uint2(f32_to_7e3(c.x) | f32_to_7e3(c.y) << 10 |
                     f32_to_7e3(c.z) << 20 | xe_unorm(c.w, 3.0f) << 30, 0u);
    case 4u:
        return uint2(fixed16(c.x) | fixed16(c.y) << 16, 0u);
    case 5u:
        return uint2(fixed16(c.x) | fixed16(c.y) << 16,
                     fixed16(c.z) | fixed16(c.w) << 16);
    case 6u:
        return uint2(f2xhalf(c.x) | f2xhalf(c.y) << 16, 0u);
    case 7u:
        return uint2(f2xhalf(c.x) | f2xhalf(c.y) << 16,
                     f2xhalf(c.z) | f2xhalf(c.w) << 16);
    case 14u:
        return uint2(asuint(c.x), 0u);
    case 15u:
        return uint2(asuint(c.x), asuint(c.y));
    }
    return uint2(0u, 0u);
}

/* source colour clamped the way the format stores it (before blending) */
float4 rt_clamp_src(uint fmt, float4 c)
{
    switch (fmt) {
    case 0u: case 1u: case 2u: case 10u:
        return clamp(select(isnan(c), (float4)0.0f, c), 0.0f, 1.0f);
    case 3u: case 12u:
        return float4(clamp(select(isnan(c.xyz), (float3)0.0f, c.xyz), 0.0f,
                            31.875f), sat(c.w));
    case 4u: case 5u:
        return clamp(select(isnan(c), (float4)0.0f, c), -32.0f, 32.0f);
    }
    return c;
}

/* ------------------------------------------------------------------ */
/* texture formats                                                     */

/* k_*_AS_16_16_16_16 formats: same bits as the base format (they only ask
 * for more filtering precision) */
uint tex_canon_fmt(uint fmt)
{
    switch (fmt) {
    case 50u: return 6u;                    /* 8_8_8_8 */
    case 51u: return 18u;                   /* DXT1 */
    case 52u: return 19u;                   /* DXT2_3 */
    case 53u: return 20u;                   /* DXT4_5 */
    case 54u: return 7u;                    /* 2_10_10_10 */
    case 55u: return 16u;                   /* 10_11_11 */
    case 56u: return 17u;                   /* 11_11_10 */
    /*
     * 16_EXPAND, 16_16_EXPAND, 16_16_16_16_EXPAND: half floats, like the
     * _FLOAT formats (guests sample _FLOAT resolves through them).
     */
    case 27u: return 30u;
    case 28u: return 31u;
    case 29u: return 32u;
    }
    return fmt;
}

uint tex_log_bpb(uint fmt, out bool block)
{
    fmt = tex_canon_fmt(fmt);
    block = false;
    switch (fmt) {
    case 2u: case 8u: case 9u: case 0u: case 1u: return 0u;
    case 3u: case 4u: case 5u: case 10u: case 11u: case 13u: case 15u:
    case 24u: case 27u: case 30u: return 1u;
    case 18u: case 58u: case 59u: case 60u: block = true; return 3u;
    case 19u: case 20u: case 49u: block = true; return 4u;
    case 26u: case 29u: case 32u: case 34u: case 37u: return 3u;
    case 35u: case 38u: return 4u;
    }
    return 2u;
}

/* ------------------------------------------------------------------ */
/* vertex fetch                                                        */

float vf_norm(int v, uint bits, bool sgn, bool norm, bool nozero)
{
    if (!norm) {
        return float(v);
    }
    if (sgn) {
        if (nozero) {
            return (float(v) + 0.5f) * 2.0f / float((1u << bits) - 1u);
        }
        return max(-1.0f, float(v) / float((1u << (bits - 1u)) - 1u));
    }
    return float(uint(v)) / (bits >= 32u ? 4294967295.0f :
                             float((1u << bits) - 1u));
}

float vf_comp(uint word, uint off, uint bits, bool sgn, bool norm,
              bool nozero)
{
    int v = sgn ? (int(word << (32u - off - bits)) >> (32u - bits))
                : int((word >> off) & ((1u << bits) - 1u));
    return vf_norm(v, bits, sgn, norm, nozero);
}

/*
 * One vertex fetch: addr_dw = dword address of the element (fetch constant
 * address + stride * index + offset), range-checked against the buffer.
 */
float4 vfetch(XE_RAM ram, StructuredBuffer<uint> st, uint slot, int addr_dw,
              uint fmt, bool sgn, bool norm, bool nozero, int exp_adj)
{
    uint f0 = reg(st, 0x4800u + slot * 2u);
    uint f1 = reg(st, 0x4800u + slot * 2u + 1u);
    uint endian = f1 & 3u;
    int base = int(f0 >> 2), size = int((f1 >> 2) & 0xffffffu);
    uint dw[4];
    for (int i = 0; i < 4; i++) {
        int a = addr_dw + i;
#ifdef XE_NO_VFRANGE
        dw[i] = gswap(ram[uint(a) & 0x07ffffffu], endian);
#else
        dw[i] = (a >= base && a < base + size)
                    ? gswap(ram[uint(a) & 0x07ffffffu], endian) : 0u;
#endif
    }
    float4 o = float4(0.0f, 0.0f, 0.0f, 1.0f);
    switch (fmt) {
    case 6u:                                        /* 8_8_8_8 */
        o = float4(vf_comp(dw[0], 0u, 8u, sgn, norm, nozero),
                   vf_comp(dw[0], 8u, 8u, sgn, norm, nozero),
                   vf_comp(dw[0], 16u, 8u, sgn, norm, nozero),
                   vf_comp(dw[0], 24u, 8u, sgn, norm, nozero));
        break;
    case 7u:                                        /* 2_10_10_10 */
        o = float4(vf_comp(dw[0], 0u, 10u, sgn, norm, nozero),
                   vf_comp(dw[0], 10u, 10u, sgn, norm, nozero),
                   vf_comp(dw[0], 20u, 10u, sgn, norm, nozero),
                   vf_comp(dw[0], 30u, 2u, sgn, norm, nozero));
        break;
    case 16u:                                       /* 10_11_11 */
        o.xyz = float3(vf_comp(dw[0], 0u, 11u, sgn, norm, nozero),
                       vf_comp(dw[0], 11u, 11u, sgn, norm, nozero),
                       vf_comp(dw[0], 22u, 10u, sgn, norm, nozero));
        break;
    case 17u:                                       /* 11_11_10 */
        o.xyz = float3(vf_comp(dw[0], 0u, 10u, sgn, norm, nozero),
                       vf_comp(dw[0], 10u, 11u, sgn, norm, nozero),
                       vf_comp(dw[0], 21u, 11u, sgn, norm, nozero));
        break;
    case 25u:                                       /* 16_16 */
        o.xy = float2(vf_comp(dw[0], 0u, 16u, sgn, norm, nozero),
                      vf_comp(dw[0], 16u, 16u, sgn, norm, nozero));
        break;
    case 26u:                                       /* 16_16_16_16 */
        o = float4(vf_comp(dw[0], 0u, 16u, sgn, norm, nozero),
                   vf_comp(dw[0], 16u, 16u, sgn, norm, nozero),
                   vf_comp(dw[1], 0u, 16u, sgn, norm, nozero),
                   vf_comp(dw[1], 16u, 16u, sgn, norm, nozero));
        break;
    case 31u:                                       /* 16_16_FLOAT */
        o.xy = float2(xhalf2f(dw[0] & 0xffffu), xhalf2f(dw[0] >> 16));
        break;
    case 32u:                                       /* 16_16_16_16_FLOAT */
        o = float4(xhalf2f(dw[0] & 0xffffu), xhalf2f(dw[0] >> 16),
                   xhalf2f(dw[1] & 0xffffu), xhalf2f(dw[1] >> 16));
        break;
    case 33u: case 34u: case 35u: {                 /* 32, 32_32, 32 x4 */
        int n = fmt == 33u ? 1 : fmt == 34u ? 2 : 4;
        for (int i = 0; i < n; i++) {
            float v;
            if (sgn) {
                v = float(int(dw[i]));
                if (norm) {
                    v = nozero ? (v + 0.5f) / 2147483647.5f : v / 2147483647.0f;
                }
            } else {
                v = float(dw[i]);
                if (norm) {
                    v /= 4294967295.0f;
                }
            }
            o[i] = v;
        }
        break;
    }
    case 36u:                                       /* 32_FLOAT */
        o.x = asfloat(dw[0]);
        break;
    case 37u:                                       /* 32_32_FLOAT */
        o.xy = float2(asfloat(dw[0]), asfloat(dw[1]));
        break;
    case 57u:                                       /* 32_32_32_FLOAT */
        o.xyz = float3(asfloat(dw[0]), asfloat(dw[1]), asfloat(dw[2]));
        break;
    case 38u:                                       /* 32_32_32_32_FLOAT */
        o = float4(asfloat(dw[0]), asfloat(dw[1]), asfloat(dw[2]),
                   asfloat(dw[3]));
        break;
    }
    if (exp_adj) {
        o *= ldexp(1.0f, float(exp_adj));
    }
    return o;
}

/* ------------------------------------------------------------------ */
/* texture fetch (from guest memory; no host textures yet)             */

struct XeTex {
    uint base, pitch, width, height, fmt, endian, swz, signs;
    uint clamp_x, clamp_y, mag, min_, integer;
    uint dim, depth;            /* 1 = 2D, 2 = 3D, 3 = cube; slices/faces */
    bool tiled;
    int exp_adj;
    uint sub;                   /* plane to read where there is one */
    bool hires;
};

XeTex tex_const(StructuredBuffer<uint> st, uint slot)
{
    XeTex t;
    uint f0 = reg(st, 0x4800u + slot * 6u), f1 = reg(st, 0x4801u + slot * 6u);
    uint f2 = reg(st, 0x4802u + slot * 6u), f3 = reg(st, 0x4803u + slot * 6u);
    t.tiled = (f0 >> 31) != 0u;
    t.pitch = ((f0 >> 22) & 0x1ffu) * 32u;
    t.signs = (f0 >> 2) & 0xffu;
    t.clamp_x = (f0 >> 10) & 7u;
    t.clamp_y = (f0 >> 13) & 7u;
    t.fmt = f1 & 0x3fu;
    t.endian = (f1 >> 6) & 3u;
    t.base = f1 & 0xfffff000u;
    uint f5 = reg(st, 0x4805u + slot * 6u);
    t.dim = (f5 >> 9) & 3u;
#ifdef XE_NO_TEX3D
    t.dim = 1u;
#endif
    if (t.dim == 2u) {                              /* 3D: 11/11/10 bits */
        t.width = (f2 & 0x7ffu) + 1u;
        t.height = ((f2 >> 11) & 0x7ffu) + 1u;
        t.depth = ((f2 >> 22) & 0x3ffu) + 1u;
    } else {
        t.width = (f2 & 0x1fffu) + 1u;
        t.height = ((f2 >> 13) & 0x1fffu) + 1u;
        t.depth = t.dim == 3u ? 6u : 1u;
    }
    t.integer = f3 & 1u;
    t.swz = (f3 >> 1) & 0xfffu;
    t.exp_adj = int(f3 << 13) >> 26;
    t.mag = (f3 >> 19) & 3u;
    t.min_ = (f3 >> 21) & 3u;
    if (!t.pitch) {
        t.pitch = (t.width + 31u) & ~31u;
    }
    t.sub = 0u;
    t.hires = false;
    return t;
}

float3 unpack565(uint c)
{
    return float3(float((c >> 11) & 31u) / 31.0f, float((c >> 5) & 63u) / 63.0f,
                  float(c & 31u) / 31.0f);
}

float bc4(uint q0, uint q1, uint k)
{
    float e0 = float(q0 & 0xffu) / 255.0f, e1 = float((q0 >> 8) & 0xffu) / 255.0f;
    float fk = float(k);
    if (e0 > e1) {
        return k == 0u ? e0 : k == 1u ? e1 :
               ((8.0f - fk) * e0 + (fk - 1.0f) * e1) / 7.0f;
    }
    return k == 0u ? e0 : k == 1u ? e1 : k == 6u ? 0.0f : k == 7u ? 1.0f :
           ((6.0f - fk) * e0 + (fk - 1.0f) * e1) / 5.0f;
}

uint bc4_index(uint q0, uint q1, uint x, uint y)
{
    uint sh = ((y & 3u) * 4u + (x & 3u)) * 3u + 16u;   /* bits after e0/e1 */
    uint lo = sh < 32u ? (q0 >> sh) : 0u;
    uint hi = sh == 0u ? 0u : (sh < 32u ? (q1 << (32u - sh)) : (q1 >> (sh - 32u)));
    return (lo | hi) & 7u;
}

/* raw texel (x, y) of the base level, components in format order */
float4 texel(XE_RAM ram, XeTex t, int x, int y, int z = 0)
{
    bool block;
    uint cf = tex_canon_fmt(t.fmt);
    uint lb = tex_log_bpb(cf, block);
    uint bx = block ? uint(x) >> 2 : uint(x), by = block ? uint(y) >> 2 : uint(y);
    uint bpitch = block ? (t.pitch + 3u) >> 2 : t.pitch;
    uint a;
    if (t.dim == 2u) {                  /* 3D: slices interleaved in tiles */
        uint bh = block ? (t.height + 3u) >> 2 : t.height;
        uint ap = (bpitch + 31u) & ~31u, ah = (bh + 31u) & ~31u;
        a = t.base + (t.tiled ? tiled_offset_3d(bx, by, uint(z), ap, ah, lb)
                              : ((uint(z) * ah + by) * bpitch + bx) << lb);
    } else {
        uint idx = t.tiled ? tiled_offset(bx, by, bpitch, lb) : by * bpitch + bx;
        a = t.base + (idx << lb);
        if (t.dim == 3u && z > 0) {     /* cube: faces 4 KiB aligned */
            uint bh = block ? (t.height + 3u) >> 2 : t.height;
            uint face = ((((bpitch + 31u) & ~31u) * ((bh + 31u) & ~31u) << lb) +
                         4095u) & ~4095u;
            a += uint(z) * face;
        }
    }
    float4 o = float4(0.0f, 0.0f, 0.0f, 1.0f);
    uint e = t.endian;
    /*
     * The element's dwords are ram[w], ram[w + ws], ...; an element never
     * crosses a page, so one look at the page table does for all of them.
     */
    uint w = (a & XE_RAM_MASK) >> 2, ws = 1u;
#ifdef XE_HIRES
    if (t.hires) {
        uint at = ram[XE_PT_BASE + (w >> 10)];
        if (at) {
            w = at + (w & 1023u) * XE_SS + t.sub;
            ws = XE_SS;
        }
    }
#endif
#define TX(n) gswap(ram[w + (n) * ws], e)

    switch (cf) {
    case 22u:                                       /* 24_8: resolved depth */
        o.x = float(TX(0u) >> 8) / 16777215.0f;
        break;
    case 23u:                                       /* 24_8_FLOAT (20e4) */
        o.x = f20e4_to_f32(TX(0u) >> 8);
        break;
    case 16u: {                                     /* 10_11_11 */
        uint v = TX(0u);
        o.xyz = float3(float(v & 0x7ffu) / 2047.0f,
                       float((v >> 11) & 0x7ffu) / 2047.0f,
                       float(v >> 22) / 1023.0f);
        break;
    }
    case 17u: {                                     /* 11_11_10 */
        uint v = TX(0u);
        o.xyz = float3(float(v & 0x3ffu) / 1023.0f,
                       float((v >> 10) & 0x7ffu) / 2047.0f,
                       float(v >> 21) / 2047.0f);
        break;
    }
    case 58u: {                                     /* DXT3A: 4-bit values */
        uint aw = TX((uint(y) & 3u) >> 1);
        o.x = float((aw >> (((uint(y) & 1u) * 4u + (uint(x) & 3u)) * 4u)) & 15u) / 15.0f;
        break;
    }
    case 59u: {                                     /* DXT5A: one BC4 block */
        uint q0 = TX(0u), q1 = TX(1u);
        o.x = bc4(q0, q1, bc4_index(q0, q1, uint(x), uint(y)));
        break;
    }
    case 60u: {                                     /* CTX1: 2-channel, 8:8 ends */
        uint w0 = TX(0u), w1 = TX(1u);
        float2 p0 = float2(float(w0 & 0xffu), float((w0 >> 8) & 0xffu)) / 255.0f;
        float2 p1 = float2(float((w0 >> 16) & 0xffu), float(w0 >> 24)) / 255.0f;
        uint sel = (w1 >> (((uint(y) & 3u) * 4u + (uint(x) & 3u)) * 2u)) & 3u;
        o.xy = sel == 0u ? p0 : sel == 1u ? p1 :
               sel == 2u ? (2.0f * p0 + p1) / 3.0f : (p0 + 2.0f * p1) / 3.0f;
        break;
    }
    case 6u: case 14u: {                            /* 8_8_8_8 */
        uint v = TX(0u);
        o = float4(float(v & 0xffu), float((v >> 8) & 0xffu),
                   float((v >> 16) & 0xffu), float(v >> 24)) / 255.0f;
        break;
    }
    case 2u: case 8u: case 9u: {                    /* 8 */
        uint v = TX(0u);
        o.x = float((v >> ((a & 3u) * 8u)) & 0xffu) / 255.0f;
        break;
    }
    case 3u: case 4u: case 5u: case 10u: case 15u: case 13u: case 24u:
    case 30u: case 11u: {
        uint v = TX(0u);
        uint h = (v >> ((a & 2u) * 8u)) & 0xffffu;
        switch (cf) {
        case 10u:
            o.xy = float2(float(h & 0xffu), float(h >> 8)) / 255.0f;
            break;
        case 4u:                                    /* 5_6_5 */
            o.xyz = float3(float(h & 31u) / 31.0f, float((h >> 5) & 63u) / 63.0f,
                           float(h >> 11) / 31.0f);
            break;
        case 3u:                                    /* 1_5_5_5 */
            o = float4(float(h & 31u) / 31.0f, float((h >> 5) & 31u) / 31.0f,
                       float((h >> 10) & 31u) / 31.0f, float(h >> 15));
            break;
        case 15u:                                   /* 4_4_4_4 */
            o = float4(float(h & 15u), float((h >> 4) & 15u),
                       float((h >> 8) & 15u), float(h >> 12)) / 15.0f;
            break;
        case 24u:
            o.x = float(h) / 65535.0f;
            break;
        case 30u:
            o.x = xhalf2f(h);
            break;
        default:                                    /* 6_5_5 */
            o.xyz = float3(float(h & 31u) / 31.0f, float((h >> 5) & 31u) / 31.0f,
                           float((h >> 10) & 63u) / 63.0f);
        }
        break;
    }
    case 7u: {                                      /* 2_10_10_10 */
        uint v = TX(0u);
        o = float4(float(v & 0x3ffu) / 1023.0f, float((v >> 10) & 0x3ffu) / 1023.0f,
                   float((v >> 20) & 0x3ffu) / 1023.0f, float(v >> 30) / 3.0f);
        break;
    }
    case 25u: {                                     /* 16_16 */
        uint v = TX(0u);
        o.xy = float2(float(v & 0xffffu), float(v >> 16)) / 65535.0f;
        break;
    }
    case 26u: {                                     /* 16_16_16_16 */
        uint v0 = TX(0u), v1 = TX(1u);
        o = float4(float(v0 & 0xffffu), float(v0 >> 16), float(v1 & 0xffffu),
                   float(v1 >> 16)) / 65535.0f;
        break;
    }
    case 31u: {
        uint v = TX(0u);
        o.xy = float2(xhalf2f(v & 0xffffu), xhalf2f(v >> 16));
        break;
    }
    case 32u: {
        uint v0 = TX(0u), v1 = TX(1u);
        o = float4(xhalf2f(v0 & 0xffffu), xhalf2f(v0 >> 16), xhalf2f(v1 & 0xffffu),
                   xhalf2f(v1 >> 16));
        break;
    }
    case 33u:
        o.x = float(TX(0u)) / 4294967295.0f;
        break;
    case 36u:
        o.x = asfloat(TX(0u));
        break;
    case 37u:
        o.xy = float2(asfloat(TX(0u)), asfloat(TX(1u)));
        break;
    case 38u:
        o = float4(asfloat(TX(0u)), asfloat(TX(1u)),
                   asfloat(TX(2u)), asfloat(TX(3u)));
        break;
    case 18u: case 19u: case 20u: {                 /* DXT1, DXT2/3, DXT4/5 */
        uint cb = cf == 18u ? 0u : 2u;
        uint w0 = TX(cb), w1 = TX(cb + 1u);
        uint c0 = w0 & 0xffffu, c1 = w0 >> 16;
        uint sel = (w1 >> (((uint(y) & 3u) * 4u + (uint(x) & 3u)) * 2u)) & 3u;
        float3 p0 = unpack565(c0), p1 = unpack565(c1);
        if (c0 > c1 || cf != 18u) {
            o.xyz = sel == 0u ? p0 : sel == 1u ? p1 :
                    sel == 2u ? (2.0f * p0 + p1) / 3.0f : (p0 + 2.0f * p1) / 3.0f;
        } else {
            o.xyz = sel == 0u ? p0 : sel == 1u ? p1 :
                    sel == 2u ? (p0 + p1) / 2.0f : (float3)0.0f;
        }
        o.w = (cf == 18u && c0 <= c1 && sel == 3u) ? 0.0f : 1.0f;
        if (cf == 19u) {
            uint aw = TX((uint(y) & 3u) >> 1);
            o.w = float((aw >> (((uint(y) & 1u) * 4u + (uint(x) & 3u)) * 4u)) & 15u) / 15.0f;
        } else if (cf == 20u) {
            uint q0 = TX(0u), q1 = TX(1u);
            o.w = bc4(q0, q1, bc4_index(q0, q1, uint(x), uint(y)));
        }
        break;
    }
    case 49u: {                                     /* DXN (2x BC4) */
        for (uint ch = 0u; ch < 2u; ch++) {
            uint q0 = TX(ch * 2u), q1 = TX(ch * 2u + 1u);
            o[ch] = bc4(q0, q1, bc4_index(q0, q1, uint(x), uint(y)));
        }
        o.zw = float2(0.0f, 1.0f);
        break;
    }
    default:
        o = float4(1.0f, 0.0f, 1.0f, 1.0f);
    }
#undef TX
    return o;
}

int wrap_coord(int v, int size, uint mode)
{
    switch (mode) {
    case 0u: {                                      /* wrap */
        int m = v % size;
        return m < 0 ? m + size : m;
    }
    case 1u: {                                      /* mirror */
        int p = size * 2, m = v % p;
        if (m < 0) {
            m += p;
        }
        return m >= size ? p - 1 - m : m;
    }
    case 4u: {                                      /* mirror once */
        int m = v < 0 ? -1 - v : v;
        return min(m, size - 1);
    }
    }
    return clamp(v, 0, size - 1);                   /* clamp variants */
}

/* bits per component of a texture format (for signed reinterpretation) */
uint4 tex_bits(uint fmt)
{
    switch (fmt) {
    case 2u: case 8u: case 9u: case 6u: case 14u: case 10u: return (uint4)8u;
    case 7u: return uint4(10u, 10u, 10u, 2u);
    case 24u: case 25u: case 26u: return (uint4)16u;
    case 4u: return uint4(5u, 6u, 5u, 0u);
    case 3u: return uint4(5u, 5u, 5u, 1u);
    case 15u: return (uint4)4u;
    }
    return (uint4)0u;                               /* float/compressed */
}

/* per-component sign and swizzle (fetch constant), then exp adjust */
float4 tex_finish(XeTex t, float4 c)
{
    uint4 bits = tex_bits(t.fmt);
    for (uint i = 0u; i < 4u; i++) {
        uint sg = (t.signs >> (i * 2u)) & 3u;
        uint b = bits[i];
        if (sg == 1u && b > 1u) {                   /* signed */
            float full = float((1u << b) - 1u);
            int raw = int(floor(c[i] * full + 0.5f));
            if (raw >= int(1u << (b - 1u))) {
                raw -= int(1u << b);
            }
            c[i] = max(float(raw) / float((1u << (b - 1u)) - 1u), -1.0f);
        } else if (sg == 2u) {                      /* unsigned biased */
            c[i] = c[i] * 2.0f - 1.0f;
        } else if (sg == 3u) {                      /* gamma */
            c[i] = pwl_to_linear(c[i]);
        }
    }
    float4 r;
    for (uint j = 0u; j < 4u; j++) {
        uint sw = (t.swz >> (j * 3u)) & 7u;
        r[j] = sw < 4u ? c[sw] : sw == 4u ? 0.0f : 1.0f;
    }
    if (t.exp_adj) {
        r *= ldexp(1.0f, float(t.exp_adj));
    }
    return r;
}

float4 tfetch(XE_RAM ram, StructuredBuffer<uint> st, uint slot, float2 uv,
              bool denorm, uint filter, int offx, int offy)
{
    XeTex t = tex_const(st, slot);
    if (filter == 3u) {
        filter = t.mag;
    }
    float fx = denorm ? uv.x : uv.x * float(t.width);
    float fy = denorm ? uv.y : uv.y * float(t.height);
    fx += float(offx) * 0.5f;
    fy += float(offy) * 0.5f;
    int w = int(t.width), h = int(t.height);
#ifdef XE_HIRES
    /*
     * A texture with pages at scale is addressed in sub-pixels: filtering
     * takes its neighbours from there.  Its pages that are only there at
     * 1x give each texel XE_SS times.
     */
    t.hires = ((g_draw.hires >> slot) & 1u) != 0u;
    int sc = t.hires ? XE_SCALE : 1;
    fx *= float(sc);
    fy *= float(sc);
    w *= sc;
    h *= sc;
#endif
    /*
     * One texel() in a loop, not one per tap: it is inlined with every
     * format's decoder, and a shader with nine fetches took DXC and the
     * driver some 15 s with five copies each (the guest's D3D then reports
     * a hung GPU).
     */
    bool linear_ = filter == 1u;
    float x0 = linear_ ? fx - 0.5f : fx, y0 = linear_ ? fy - 0.5f : fy;
    float flx = floor(x0), fly = floor(y0);
    float ax = x0 - flx, ay = y0 - fly;
    uint taps = linear_ ? 4u : 1u;
    float4 c = (float4)0.0f;
    [loop] for (uint k = 0u; k < taps; k++) {
        int dx = int(k & 1u), dy = int(k >> 1);
        float wt = linear_ ? (dx != 0 ? ax : 1.0f - ax) *
                             (dy != 0 ? ay : 1.0f - ay) : 1.0f;
        int tx = wrap_coord(int(flx) + dx, w, t.clamp_x);
        int ty = wrap_coord(int(fly) + dy, h, t.clamp_y);
#ifdef XE_HIRES
        if (t.hires) {
            uint ux = uint(tx), uy = uint(ty);
            t.sub = (uy % XE_SCALE) * XE_SCALE + ux % XE_SCALE;
            tx = int(ux / XE_SCALE);
            ty = int(uy / XE_SCALE);
        }
#endif
        c += wt * texel(ram, t, tx, ty);
    }
    return tex_finish(t, c);
}

/* ------------------------------------------------------------------ */
/* shader ALU helpers (Direct3D 9 / Xenos semantics, see Xenia)        */

float xmul(float a, float b)
{
    return (a != 0.0f && b != 0.0f) ? a * b : 0.0f;
}

float4 xmul4(float4 a, float4 b)
{
    return float4(xmul(a.x, b.x), xmul(a.y, b.y), xmul(a.z, b.z), xmul(a.w, b.w));
}

float4 xmax4(float4 a, float4 b) { return select(a >= b, a, b); }
float4 xmin4(float4 a, float4 b) { return select(a < b, a, b); }
float xmax(float a, float b) { return a >= b ? a : b; }
float xmin(float a, float b) { return a < b ? a : b; }

float clampmax(float v, float pos, float neg)
{
    return v == INFINITY ? pos : v == -INFINITY ? neg : v;
}

float4 xcube(float4 a)
{
    float x = a.z, y = a.w, z = a.x;
    float ax = abs(x), ay = abs(y), az = abs(z);
    float4 r;
    if (az >= ax && az >= ay) {
        r = float4(-y, z < 0.0f ? -x : x, z, z < 0.0f ? 5.0f : 4.0f);
    } else if (ay >= ax) {
        r = float4(y < 0.0f ? -z : z, x, y, y < 0.0f ? 3.0f : 2.0f);
    } else {
        r = float4(-y, x < 0.0f ? z : -z, x, x < 0.0f ? 1.0f : 0.0f);
    }
    r.z *= 2.0f;
    return r;
}

float xmax4c(float4 a)
{
    if (a.x >= a.y && a.x >= a.z && a.x >= a.w) {
        return a.x;
    }
    if (a.y >= a.z && a.y >= a.w) {
        return a.y;
    }
    return a.z >= a.w ? a.z : a.w;
}

int xmova(float v, bool round_)
{
    v = isnan(v) ? -256.0f : clamp(v, -256.0f, 255.0f);
    return int(floor(v + (round_ ? 0.5f : 0.0f)));
}

/* guest shader interface */
struct XeIO {
    float4 in_[16];     /* PS: interpolators (Metal: in) */
    float4 o[16];       /* VS: interpolators, PS: colours 0-3 */
    float4 pos;         /* VS export 62 */
    float4 misc;        /* VS export 63 (point size, edge flag, kill) */
    float depth;        /* PS export 61 */
    uint written;       /* exports written (bit n = export n, 16 = depth) */
    bool killed;
    uint vindex;
    float2 ppos;        /* PS: pixel position for param gen */
    bool front;
};

float4 xconst(StructuredBuffer<uint> st, bool pixel, int idx)
{
    uint cr = reg(st, pixel ? 0x2308u : 0x2307u);  /* SQ_PS/VS_CONST */
    uint base = cr & 0x1ffu, size = (cr >> 12) & 0x1ffu;
    if (idx < 0 || uint(idx) > size || base + uint(idx) >= 512u) {
        return (float4)0.0f;
    }
    uint r = 0x4000u + (base + uint(idx)) * 4u;
    return float4(regf(st, r), regf(st, r + 1u), regf(st, r + 2u), regf(st, r + 3u));
}

bool xbool(StructuredBuffer<uint> st, uint i)
{
    return ((reg(st, 0x4900u + (i >> 5)) >> (i & 31u)) & 1u) != 0u;
}

/* ------------------------------------------------------------------ */
/* draws: one root signature for the VS kernel, primitive assembly and  */
/* the pixel shader                                                    */

#if defined(XE_VS) || defined(XE_PS) || defined(XE_ASM)
/*
 *   b0  XeDraw (root constants)           u0  guest RAM
 *   u1  EDRAM (a ROV in the pixel shader)  t0  register snapshot (st)
 *   u2  post-VS vertices (float4s)        t1  immediate indices, corners
 */
#define XE_DRAW_RS \
    "RootConstants(num32BitConstants=13, b0), UAV(u0), UAV(u1), SRV(t0), " \
    "UAV(u2), SRV(t1)"

RWStructuredBuffer<uint> g_ram : register(u0);
#ifdef XE_PS
RasterizerOrderedStructuredBuffer<uint> g_edram : register(u1);
#endif
StructuredBuffer<uint> g_st : register(t0);
RWStructuredBuffer<float4> g_pv : register(u2);
StructuredBuffer<uint> g_imm : register(t1);

/* interpolated vertex: Metal's XeV2F */
struct XeV2F {
    float4 pos : SV_Position;
    float4 v[16] : TEXCOORD0;
    nointerpolation float face : XEFACE;    /* 1 = front facing */
};
#endif

/* ------------------------------------------------------------------ */
/* vertex shader stage (compute)                                       */

#ifdef XE_VS
void guest_main(inout XeIO io, XE_RAM ram, StructuredBuffer<uint> st);

[RootSignature(XE_DRAW_RS)]
[numthreads(64, 1, 1)]
void xe_vs(uint tid : SV_DispatchThreadID)
{
    if (tid >= g_draw.count) {
        return;
    }
    uint idx;
    if (g_draw.index_mode == 2u) {
        idx = tid;
    } else if (g_draw.index_mode == 1u) {
        uint w = g_imm[g_draw.index_base + (g_draw.index32 ? tid : tid >> 1)];
        idx = g_draw.index32 ? w : ((w >> ((tid & 1u) * 16u)) & 0xffffu);
    } else if (g_draw.index32) {
        idx = rd32(g_ram, g_draw.index_base + tid * 4u, g_draw.index_endian);
    } else {
        /*
         * The half-word is picked from the byte address, not from tid:
         * index buffers often start 2 bytes into a word.
         */
        uint e = g_draw.index_endian;
        uint a = g_draw.index_base + tid * 2u;
        uint hi = (a >> 1) & 1u;
        uint raw = g_ram[(a & XE_RAM_MASK) >> 2];
        if (e == 1u || e == 2u) {
            uint be = gswap(raw, 2u);
            idx = hi ? (be & 0xffffu) : (be >> 16);
        } else {
            uint v = gswap(raw, e);
            idx = (v >> (hi * 16u)) & 0xffffu;
        }
    }
    idx = (idx + reg(g_st, 0x2102u)) & 0xffffffu;   /* VGT_INDX_OFFSET */
#ifdef XE_VTX_CLAMP
    idx = clamp(idx, reg(g_st, 0x2101u) & 0xffffffu, reg(g_st, 0x2100u) & 0xffffffu);
#endif

    XeIO io;
    for (int i = 0; i < 16; i++) {
        io.in_[i] = (float4)0.0f;
        io.o[i] = (float4)0.0f;
    }
    io.pos = float4(0.0f, 0.0f, 0.0f, 1.0f);
    io.misc = (float4)0.0f;
    io.depth = 0.0f;
    io.written = 0u;
    io.killed = false;
    io.vindex = idx;
    io.ppos = (float2)0.0f;
    io.front = true;
    guest_main(io, g_ram, g_st);

    /* PA_CL_VTE_CNTL viewport transform (as xenos_gpu.c run_vs) */
    float4 p = io.pos;
    uint vte = reg(g_st, 0x2206u);
    bool xy_div = !((vte >> 8) & 1u), z_div = !((vte >> 9) & 1u);
    /* vtx_w0_fmt: 1 = the shader exported W, 0 = it exported 1/W (Xenia) */
    bool w_not_recip = ((vte >> 10) & 1u) != 0u;
    float W = w_not_recip ? p.w : (p.w != 0.0f ? 1.0f / p.w : 1.0f);
    float rw = W != 0.0f ? 1.0f / W : 1.0f;
    float x = p.x, y = p.y, z = p.z;
    if (xy_div) { x *= rw; y *= rw; }
    if (z_div) { z *= rw; }
    if (vte & 1u) x *= regf(g_st, 0x210fu);
    if (vte & 2u) x += regf(g_st, 0x2110u);
    if (vte & 4u) y *= regf(g_st, 0x2111u);
    if (vte & 8u) y += regf(g_st, 0x2112u);
    if (vte & 16u) z *= regf(g_st, 0x2113u);
    if (vte & 32u) z += regf(g_st, 0x2114u);
    /*
     * The clipper gets clip-space z without a divide/multiply round trip:
     * z_clip = z_raw * zscale + zoffset * W.
     */
    float zclip;
    if (z_div) {
        zclip = p.z * ((vte & 16u) ? regf(g_st, 0x2113u) : 1.0f) +
                ((vte & 32u) ? regf(g_st, 0x2114u) * W : 0.0f);
    } else {
        zclip = z * W;
    }
    uint o = g_draw.vtx_base + tid * g_draw.stride;
    g_pv[o] = float4(x, y, zclip, W);
    for (uint k = 0u; k < g_draw.ninterp; k++) {
        g_pv[o + 1u + k] = io.o[k];
    }
}
#endif

/* ------------------------------------------------------------------ */
/* primitive assembly + rasterisation setup (vertex shader)            */

#ifdef XE_ASM
[RootSignature(XE_DRAW_RS)]
XeV2F xe_asm_vs(uint vid : SV_VertexID)
{
    uint t = vid / 3u, k = vid % 3u;
    uint i[3];
    bool rect_d = false;                /* corner 2 is the computed corner */
    uint vb = g_draw.vtx_base, s = g_draw.stride;
    switch (g_draw.prim) {
    case 0x40u:                         /* explicit corners (primitive restart) */
        i[0] = g_imm[g_draw.corner_base + t * 3u];
        i[1] = g_imm[g_draw.corner_base + t * 3u + 1u];
        i[2] = g_imm[g_draw.corner_base + t * 3u + 2u];
        break;
    case 5u:                            /* fan */
        i[0] = 0u; i[1] = t + 1u; i[2] = t + 2u;
        break;
    case 6u:                            /* strip */
        if (t & 1u) {
            i[0] = t + 1u; i[1] = t; i[2] = t + 2u;
        } else {
            i[0] = t; i[1] = t + 1u; i[2] = t + 2u;
        }
        break;
    case 8u: {                          /* rectangle list */
        /*
         * The fourth corner mirrors the right-angle vertex c across the
         * diagonal ab (the longest edge), whatever order the three corners
         * come in (Xenia's rectangle geometry shader).
         */
        uint rr = t >> 1, b0 = rr * 3u;
        float2 q0 = g_pv[vb + b0 * s].xy;
        float2 q1 = g_pv[vb + (b0 + 1u) * s].xy;
        float2 q2 = g_pv[vb + (b0 + 2u) * s].xy;
        float l12 = dot(q1 - q2, q1 - q2), l20 = dot(q2 - q0, q2 - q0);
        float l01 = dot(q0 - q1, q0 - q1);
        uint c, a, b;
        if (l12 >= l20 && l12 >= l01) {
            c = 0u; a = 1u; b = 2u;
        } else if (l20 >= l01) {
            c = 1u; a = 2u; b = 0u;
        } else {
            c = 2u; a = 0u; b = 1u;
        }
        if (t & 1u) {                   /* (b, a, D = a + b - c) */
            i[0] = b0 + b; i[1] = b0 + a; i[2] = b0 + c;
            rect_d = true;
        } else {
            i[0] = b0 + c; i[1] = b0 + a; i[2] = b0 + b;
        }
        break;
    }
    case 13u: {                         /* quad list */
        uint q = t >> 1;
        if (t & 1u) {
            i[0] = q * 4u; i[1] = q * 4u + 2u; i[2] = q * 4u + 3u;
        } else {
            i[0] = q * 4u; i[1] = q * 4u + 1u; i[2] = q * 4u + 2u;
        }
        break;
    }
    default:                            /* triangle list */
        i[0] = t * 3u; i[1] = t * 3u + 1u; i[2] = t * 3u + 2u;
    }
    float4 p[3];
    p[0] = g_pv[vb + i[0] * s];
    p[1] = g_pv[vb + i[1] * s];
    p[2] = g_pv[vb + i[2] * s];
    if (rect_d) {                       /* D = v1 + v2 - v0 */
        p[2] = p[0] + p[1] - p[2];
    }

    /* culling in screen space (y down), like the software rasteriser */
    float area = (p[1].x - p[0].x) * (p[2].y - p[0].y) -
                 (p[1].y - p[0].y) * (p[2].x - p[0].x);
    uint mode = reg(g_st, 0x2205u);     /* PA_SU_SC_MODE_CNTL */
    bool ccw_front = !((mode >> 2) & 1u);
    bool front = ccw_front ? area < 0.0f : area > 0.0f;
    bool all_w_pos = p[0].w > 0.0f && p[1].w > 0.0f && p[2].w > 0.0f;
    bool cull = (all_w_pos && (area == 0.0f || !isfinite(area))) ||
                (all_w_pos && ((front && (mode & 1u)) || (!front && (mode & 2u))));

    float4 me = p[k];
    /* window offset (EDRAM space) and pixel centre */
    float ox = 0.0f, oy = 0.0f;
    if ((mode >> 16) & 1u) {
        uint woff = reg(g_st, 0x2080u);
        ox = float(int(woff << 17) >> 17);
        oy = float(int(woff << 1) >> 17);
    }
    float pc = (reg(g_st, 0x2302u) & 1u) ? 0.5f : 0.0f;
    float sx = me.x + ox + 0.5f - pc, sy = me.y + oy + 0.5f - pc;
    float W = me.w;
#if XE_SCALE > 1
    /*
     * 2D drawn on whole pixel coordinates puts its edges through pixel
     * centres, and the fill rule then gives it those pixels as a whole.
     * At scale that edge would cut them in two (a gap at the left and top
     * of full-screen passes, one sub-pixel too many on the other side), so
     * it is moved to the edge of the pixel, which covers the same pixels.
     * With MSAA such an edge does cut pixels, on the console too.
     */
    if (p[0].w == p[1].w && p[0].w == p[2].w &&
        !((reg(g_st, 0x2000u) >> 16) & 3u)) {
        float fx = floor(sx), fy = floor(sy);
        sx = abs(sx - fx - 0.5f) < 1.0f / 64.0f ? fx : sx;
        sy = abs(sy - fy - 0.5f) < 1.0f / 64.0f ? fy : sy;
    }
#endif
    XeV2F vout;
    vout.face = front ? 1.0f : 0.0f;
    if (cull || !isfinite(W) || W == 0.0f) {
        vout.pos = float4(0.0f, 0.0f, 0.0f, 1.0f);
    } else {
        vout.pos = float4((sx * (2.0f / float(g_draw.rt_w)) - 1.0f) * W,
                          (1.0f - sy * (2.0f / float(g_draw.rt_h))) * W, me.z, W);
    }
    bool rd = rect_d && k == 2u;
    uint v = i[k];
    for (uint a = 0u; a < 16u; a++) {
        float4 val = (float4)0.0f;
        if (a < g_draw.ninterp) {
            val = rd ? g_pv[vb + i[0] * s + 1u + a] + g_pv[vb + i[1] * s + 1u + a] -
                       g_pv[vb + i[2] * s + 1u + a]
                     : g_pv[vb + v * s + 1u + a];
        }
        vout.v[a] = val;
    }
    return vout;
}
#endif

/* ------------------------------------------------------------------ */
/* pixel shader stage + render backend (ROV)                           */

bool xcmp(uint fn, uint a, uint b)
{
    switch (fn & 7u) {
    case 0u: return false;
    case 1u: return a < b;
    case 2u: return a == b;
    case 3u: return a <= b;
    case 4u: return a > b;
    case 5u: return a != b;
    case 6u: return a >= b;
    }
    return true;
}

bool xcmpf(uint fn, float a, float b)
{
    switch (fn & 7u) {
    case 0u: return false;
    case 1u: return a < b;
    case 2u: return a == b;
    case 3u: return a <= b;
    case 4u: return a > b;
    case 5u: return a != b;
    case 6u: return a >= b;
    }
    return true;
}

uint stencil_op(uint op, uint v, uint ref)
{
    switch (op & 7u) {
    case 1u: return 0u;
    case 2u: return ref;
    case 3u: return min(v + 1u, 255u);
    case 4u: return v ? v - 1u : 0u;
    case 5u: return ~v & 0xffu;
    case 6u: return (v + 1u) & 0xffu;
    case 7u: return (v - 1u) & 0xffu;
    }
    return v;
}

float blend_factor(uint f, float4 s, float4 dst, float4 k, uint i)
{
    switch (f) {
    case 0u: return 0.0f;
    case 1u: return 1.0f;
    case 4u: return s[i];
    case 5u: return 1.0f - s[i];
    case 6u: return s.w;
    case 7u: return 1.0f - s.w;
    case 8u: return dst[i];
    case 9u: return 1.0f - dst[i];
    case 10u: return dst.w;
    case 11u: return 1.0f - dst.w;
    case 12u: return k[i];
    case 13u: return 1.0f - k[i];
    case 14u: return k.w;
    case 15u: return 1.0f - k.w;
    case 16u: return i == 3u ? 1.0f : min(s.w, 1.0f - dst.w);
    }
    return 1.0f;
}

float4 do_blend(uint bc, float4 s, float4 dst, float4 k)
{
    float4 res;
    for (uint i = 0u; i < 4u; i++) {
        uint fs = i < 3u ? (bc & 0x1fu) : ((bc >> 16) & 0x1fu);
        uint op = i < 3u ? ((bc >> 5) & 7u) : ((bc >> 21) & 7u);
        uint fd = i < 3u ? ((bc >> 8) & 0x1fu) : ((bc >> 24) & 0x1fu);
        float a = xmul(s[i], blend_factor(fs, s, dst, k, i));
        float b = xmul(dst[i], blend_factor(fd, s, dst, k, i));
        switch (op) {
        case 1u: res[i] = a - b; break;
        case 2u: res[i] = min(s[i], dst[i]); break;
        case 3u: res[i] = max(s[i], dst[i]); break;
        case 4u: res[i] = b - a; break;
        default: res[i] = a + b; break;
        }
    }
    return res;
}

/*
 * True when blending leaves every written channel equal to the destination
 * whatever it holds (source term zero, destination factor one, add or
 * reverse-subtract).  Only factors that do not depend on dst are judged.
 */
bool blend_factor_known(uint f)
{
    return f <= 7u || (f >= 12u && f <= 15u);
}

bool blend_is_noop(uint bc, float4 s, float4 k, uint mask)
{
    for (uint i = 0u; i < 4u; i++) {
        if (!((mask >> i) & 1u)) {
            continue;
        }
        uint fs = i < 3u ? (bc & 0x1fu) : ((bc >> 16) & 0x1fu);
        uint op = i < 3u ? ((bc >> 5) & 7u) : ((bc >> 21) & 7u);
        uint fd = i < 3u ? ((bc >> 8) & 0x1fu) : ((bc >> 24) & 0x1fu);
        if (!blend_factor_known(fs) || !blend_factor_known(fd) ||
            (op != 0u && op != 4u)) {
            return false;
        }
        float4 z = (float4)0.0f;
        if (xmul(s[i], blend_factor(fs, s, z, k, i)) != 0.0f ||
            blend_factor(fd, s, z, k, i) != 1.0f) {
            return false;
        }
    }
    return true;
}

/* the blend result does not depend on the destination at all */
bool blend_is_replace(uint bc, float4 s, float4 k)
{
    for (uint i = 0u; i < 4u; i++) {
        uint fs = i < 3u ? (bc & 0x1fu) : ((bc >> 16) & 0x1fu);
        uint op = i < 3u ? ((bc >> 5) & 7u) : ((bc >> 21) & 7u);
        uint fd = i < 3u ? ((bc >> 8) & 0x1fu) : ((bc >> 24) & 0x1fu);
        if (!blend_factor_known(fs) || !blend_factor_known(fd) ||
            (op != 0u && op != 1u)) {
            return false;
        }
        if (blend_factor(fd, s, (float4)0.0f, k, i) != 0.0f) {
            return false;
        }
    }
    return true;
}

/* guest sample s of a pixel -> sample position (1/16 px) */
static const float2 xe_pos2[2] = { float2(-4.0f, 4.0f), float2(4.0f, -4.0f) };
static const float2 xe_pos4[4] = { float2(-2.0f, -2.0f), float2(2.0f, 2.0f),
                                   float2(-6.0f, 6.0f), float2(6.0f, -6.0f) };

#ifdef XE_PS
/*
 * Metal specialises the render-backend registers into the pipeline
 * (function constants); this port reads them from the snapshot for now.
 */
uint rbreg(StructuredBuffer<uint> st, uint r)
{
    return reg(st, r);
}

void guest_main(inout XeIO io, XE_RAM ram, StructuredBuffer<uint> st);

/*
 * Guest sample mask from the rasteriser's.  D3D12 cannot force 2 samples
 * and has fixed positions, so both MSAA modes rasterise with 4 (D3D's
 * standard pattern: (-2,-6) (6,-2) (-6,2) (2,6) / 16 px) and each guest
 * sample takes the host sample in its quadrant (xe_pos2, xe_pos4).
 */
uint xe_cov(uint c, uint nsamp)
{
    if (nsamp == 4u) {
        return (c & 1u) | ((c >> 2) & 2u) | (c & 4u) | ((c << 2) & 8u);
    }
    return nsamp == 2u ? ((c >> 2) & 1u) | (c & 2u) : 1u;
}

/* sample a of the sub-pixel being shaded (`sub` in xe_ps) */
#define ED_LD(a) (g_edram[(a) * XE_SS + sub])
#define ED_ST(a, v) (g_edram[(a) * XE_SS + sub] = (v))

[RootSignature(XE_DRAW_RS)]
void xe_ps(XeV2F vin, uint cov_in : SV_Coverage)
{
    float zc = vin.pos.z;
    float dzdx = ddx(zc), dzdy = ddy(zc);
    bool front = vin.face > 0.5f;
    /* the rasteriser works in sub-pixels: guest pixel and plane */
    uint hx = uint(vin.pos.x), hy = uint(vin.pos.y);
    uint px = hx / XE_SCALE, py = hy / XE_SCALE;
    uint sub = (hy % XE_SCALE) * XE_SCALE + hx % XE_SCALE;

    XeIO io;
    for (int i = 0; i < 16; i++) {
        io.in_[i] = vin.v[i];
        io.o[i] = (float4)0.0f;
    }
    io.pos = (float4)0.0f;
    io.misc = (float4)0.0f;
    io.depth = zc;
    io.written = 0u;
    io.killed = false;
    io.vindex = 0u;
    io.front = front;
    {
        /* param gen position: pixel position in the guest's convention */
        float pc = (reg(g_st, 0x2302u) & 1u) ? 0.5f : 0.0f;
#if XE_SCALE > 1
        io.ppos = max(vin.pos.xy / float(XE_SCALE) - 0.5f, 0.0f) + pc;
#else
        io.ppos = floor(vin.pos.xy) + pc;
#endif
    }
#if !defined(XE_NO_EARLYZ) && !defined(XE_PS_ZEXPORT)
    /*
     * Early depth reject: with depth testing on, stencil off and no depth
     * export, a fragment whose covered samples all fail the depth test
     * changes nothing, so skip the guest shader for it.  (Texture fetches
     * here read memory and use no derivatives, so leaving early is safe.)
     */
    {
        uint dc = rbreg(g_st, 0x2200u), di = rbreg(g_st, 0x2002u);
        if ((dc & 2u) && !(dc & 1u)) {
            uint si = rbreg(g_st, 0x2000u);
            uint pitch = si & 0x3fffu, ms = (si >> 16) & 3u;
            uint nsamp = ms == 0u ? 1u : ms == 1u ? 2u : 4u;
            uint sxn = ms >= 2u ? 2u : 1u, syn = ms >= 1u ? 2u : 1u;
            uint cov = xe_cov(cov_in, nsamp);
            bool dfloat = ((di >> 16) & 1u) != 0u;
            uint mode = reg(g_st, 0x2205u);
            float poff = 0.0f;
            if (front ? ((mode >> 11) & 1u) : ((mode >> 12) & 1u)) {
                float scale = regf(g_st, front ? 0x2380u : 0x2382u);
                float offset = regf(g_st, front ? 0x2381u : 0x2383u);
                poff = max(abs(dzdx), abs(dzdy)) * scale *
                       (float(XE_SCALE) / 16.0f) + offset;
            }
            bool anyp = false;
            for (uint s = 0u; s < nsamp && !anyp; s++) {
                if (!((cov >> s) & 1u)) {
                    continue;
                }
                float2 so = nsamp == 1u ? (float2)0.0f :
                            (nsamp == 2u ? xe_pos2[s] : xe_pos4[s]) / 16.0f;
                float z = zc + dzdx * so.x + dzdy * so.y + poff;
                z = clamp(isnan(z) ? 0.0f : z, 0.0f, 1.0f);
                uint nz = dfloat ? f32_to_20e4(z) : min(uint(round(z * 16777215.0f)), 0xffffffu);
                uint xs = px * sxn + (sxn == 2u ? (s & 1u) : 0u);
                uint ys = py * syn + (syn == 2u ? (sxn == 2u ? (s >> 1) : s) : 0u);
                uint a = edram_daddr(di & 0xfffu, pitch * sxn, xs, ys);
                anyp = xcmp((dc >> 4) & 7u, nz, ED_LD(a) >> 8);
            }
            if (!anyp) {
                return;
            }
        }
    }
#endif
    guest_main(io, g_ram, g_st);
    /*
     * Depth-only mode (RB_MODECONTROL 5) doesn't run the pixel shader unless
     * it exports depth (as Xenia): no kill, no alpha test, no alpha to
     * coverage.
     */
    bool zonly = (rbreg(g_st, 0x2208u) & 7u) == 5u && !((io.written >> 16) & 1u);
    if (io.killed && !zonly) {
        return;
    }

    uint si = rbreg(g_st, 0x2000u);                   /* RB_SURFACE_INFO */
    uint pitch = si & 0x3fffu, ms = (si >> 16) & 3u;
    uint nsamp = ms == 0u ? 1u : ms == 1u ? 2u : 4u;
    uint sxn = ms >= 2u ? 2u : 1u, syn = ms >= 1u ? 2u : 1u;
    uint cov = xe_cov(cov_in, nsamp);
    float4 c0 = io.o[0];

    /* alpha test (RB_COLORCONTROL / RB_ALPHA_REF) */
    uint cc = rbreg(g_st, 0x2202u);
    if ((cc & 8u) && !zonly && !xcmpf(cc & 7u, c0.w, regf(g_st, 0x210eu))) {
        return;
    }
    /* alpha to coverage, dithered like Xenia */
    if (((cc >> 4) & 1u) && !zonly) {
        uint oi = ((hx & 1u) << 1) | (hy & 1u);
        float off = float((cc >> (24u + oi * 2u)) & 3u);
        uint m = 0u;
        if (nsamp == 4u) {
            m |= (c0.w >= 0.75f - off / 16.0f) ? 1u : 0u;
            m |= (c0.w >= 0.25f - off / 16.0f) ? 2u : 0u;
            m |= (c0.w >= 0.5f - off / 16.0f) ? 4u : 0u;
            m |= (c0.w >= 1.0f - off / 16.0f) ? 8u : 0u;
        } else if (nsamp == 2u) {
            m |= (c0.w >= 0.5f - off / 8.0f) ? 1u : 0u;
            m |= (c0.w >= 1.0f - off / 8.0f) ? 2u : 0u;
        } else {
            m = (c0.w >= 1.0f - off / 4.0f) ? 1u : 0u;
        }
        cov &= m;
    }
    if (!cov) {
        return;
    }

    /* depth / stencil, per sample */
    uint dc = rbreg(g_st, 0x2200u), di = rbreg(g_st, 0x2002u);
    bool zen = (dc & 2u) != 0u, zwr = (dc & 4u) != 0u, sten = (dc & 1u) != 0u;
    if (zen || sten) {
        bool dfloat = ((di >> 16) & 1u) != 0u;
        bool back = !front && ((dc >> 7) & 1u);
        uint srm = reg(g_st, back ? 0x210cu : 0x210du);
        uint sref = srm & 0xffu, smask = (srm >> 8) & 0xffu, swmask = (srm >> 16) & 0xffu;
        uint sfunc = back ? (dc >> 20) : (dc >> 8);
        uint sfail = back ? (dc >> 23) : (dc >> 11);
        uint szpass = back ? (dc >> 26) : (dc >> 14);
        uint szfail = back ? (dc >> 29) : (dc >> 17);
        uint mode = reg(g_st, 0x2205u);
        float poff = 0.0f;
        bool pofs_en = front ? ((mode >> 11) & 1u) : ((mode >> 12) & 1u);
        if (pofs_en) {
            float scale = regf(g_st, front ? 0x2380u : 0x2382u);
            float offset = regf(g_st, front ? 0x2381u : 0x2383u);
            poff = max(abs(dzdx), abs(dzdy)) * scale *
                       (float(XE_SCALE) / 16.0f) + offset;
        }
        bool zexport = ((io.written >> 16) & 1u) != 0u;
        for (uint s = 0u; s < nsamp; s++) {
            if (!((cov >> s) & 1u)) {
                continue;
            }
            float2 so = nsamp == 1u ? (float2)0.0f :
                        (nsamp == 2u ? xe_pos2[s] : xe_pos4[s]) / 16.0f;
            float z = zexport ? io.depth : zc + dzdx * so.x + dzdy * so.y + poff;
            z = clamp(isnan(z) ? 0.0f : z, 0.0f, 1.0f);
            /* round to nearest even, as Metal's rint */
            uint nz = dfloat ? f32_to_20e4(z) : min(uint(round(z * 16777215.0f)), 0xffffffu);
            uint xs = px * sxn + (sxn == 2u ? (s & 1u) : 0u);
            uint ys = py * syn + (syn == 2u ? (sxn == 2u ? (s >> 1) : s) : 0u);
            uint a = edram_daddr(di & 0xfffu, pitch * sxn, xs, ys);
            uint cur = ED_LD(a);
            bool zpass = !zen || xcmp((dc >> 4) & 7u, nz, cur >> 8);
            uint sv = cur & 0xffu;
            bool spass = !sten || xcmp(sfunc, sref & smask, sv & smask);
            uint nv = cur;
            if (sten) {
                uint op = !spass ? sfail : !zpass ? szfail : szpass;
                uint ns = stencil_op(op, sv, sref);
                nv = (nv & ~swmask) | (ns & swmask);
            }
            if (spass && zpass && zen && zwr) {
                nv = (nz << 8) | (nv & 0xffu);
            }
            if (nv != cur) {
                ED_ST(a, nv);
            }
            if (!(spass && zpass)) {
                cov &= ~(1u << s);
            }
        }
        if (!cov) {
            return;
        }
    }
    if ((rbreg(g_st, 0x2208u) & 7u) == 5u) {
        return;                                     /* depth-only pass */
    }

    /* colour targets 0..3 */
    float4 k = float4(regf(g_st, 0x2105u), regf(g_st, 0x2106u), regf(g_st, 0x2107u),
                      regf(g_st, 0x2108u));
    uint cmask = rbreg(g_st, 0x2104u);
    for (uint rt = 0u; rt < 4u; rt++) {
        uint mask = (cmask >> (rt * 4u)) & 0xfu;
        if (!mask || (rt > 0u && !((io.written >> rt) & 1u))) {
            continue;
        }
        uint ci = rbreg(g_st, rt == 0u ? 0x2001u : 0x2002u + rt);
        uint fmt = (ci >> 16) & 0xfu;
        bool wide = rt_wide(fmt);
        int bias = int(ci << 6) >> 26;
        float4 src = io.o[rt];
        if (bias) {
            src *= ldexp(1.0f, float(bias));
        }
        src = rt_clamp_src(fmt, src);
        uint bc = rbreg(g_st, rt == 0u ? 0x2201u : 0x2208u + rt);
        bool blending = bc != 0x00010001u;
        bool4 wm = bool4((mask & 1u) != 0u, (mask & 2u) != 0u, (mask & 4u) != 0u,
                         (mask & 8u) != 0u);
        uint2 packed_src = rt_pack(fmt, src);
        if (blending && blend_is_noop(bc, src, k, mask)) {
            continue;               /* dst unchanged: skip the ordered RMW */
        }
        bool replace = blending && mask == 0xfu && blend_is_replace(bc, src, k);
        if (replace) {
            packed_src = rt_pack(fmt, do_blend(bc, src, (float4)0.0f, k));
        }
        bool need_old = !((!blending && mask == 0xfu) || replace);
        for (uint s = 0u; s < nsamp; s++) {
            if (!((cov >> s) & 1u)) {
                continue;
            }
            uint xs = px * sxn + (sxn == 2u ? (s & 1u) : 0u);
            uint ys = py * syn + (syn == 2u ? (sxn == 2u ? (s >> 1) : s) : 0u);
            uint a = edram_addr(ci & 0xfffu, pitch * sxn, xs, ys, wide);
            uint a1 = (a + 1u) % XE_EDRAM_WORDS;
            uint2 old = need_old ? uint2(ED_LD(a), wide ? ED_LD(a1) : 0u) : (uint2)0u;
            uint2 nw;
            if (!need_old) {
                nw = packed_src;
            } else {
                float4 dst = rt_unpack(fmt, old.x, old.y);
                float4 res = blending ? do_blend(bc, src, dst, k) : src;
                res = select(wm, res, dst);
                nw = rt_pack(fmt, res);
            }
            if (need_old ? nw.x != old.x : true) {
                ED_ST(a, nw.x);
            }
            if (wide && (need_old ? nw.y != old.y : true)) {
                ED_ST(a1, nw.y);
            }
        }
    }
}
#endif

/* ------------------------------------------------------------------ */
/* base kernels: resolve, clear, command-processor memory writes       */

#ifdef XE_BASE

/*
 * One root signature for the base kernels, embedded in the compiled
 * library (xenos_d3d12.c creates it from the blob):
 *   b0  XeResolveArgs (root constants)    u0  guest RAM
 *   u1  EDRAM                             t0  register snapshot (st)
 *   t1  memory writes (uint2 pairs)       b1  memory write count
 *   u2  the mirror of guest RAM, page table and pages at scale (XE_SCALE)
 */
#if XE_SCALE > 1
#define XE_BASE_RS \
    "RootConstants(num32BitConstants=8, b0), UAV(u0), UAV(u1), SRV(t0), " \
    "SRV(t1), RootConstants(num32BitConstants=1, b1), UAV(u2)"
RWStructuredBuffer<uint> g_vram : register(u2);
#else
#define XE_BASE_RS \
    "RootConstants(num32BitConstants=8, b0), UAV(u0), UAV(u1), SRV(t0), " \
    "SRV(t1), RootConstants(num32BitConstants=1, b1)"
#endif

ConstantBuffer<XeResolveArgs> r : register(b0);
RWStructuredBuffer<uint> g_ram : register(u0);
RWStructuredBuffer<uint> g_edram : register(u1);
StructuredBuffer<uint> g_st : register(t0);
StructuredBuffer<uint2> g_writes : register(t1);
cbuffer XeMemWriteArgs : register(b1) { uint g_nwrites; };

uint fmt_log_bpb(uint fmt)
{
    bool block;
    return tex_log_bpb(fmt, block);
}

/* pack one colour for a resolve destination format; bits in a dword */
uint2 dst_pack(uint fmt, float4 c)
{
    switch (fmt) {
    case 2u: case 8u: case 9u: return uint2(xe_unorm(c.x, 255.0f), 0u);
    case 3u: return uint2(xe_unorm(c.x, 31.0f) | xe_unorm(c.y, 31.0f) << 5 |
                          xe_unorm(c.z, 31.0f) << 10 | xe_unorm(c.w, 1.0f) << 15, 0u);
    case 4u: return uint2(xe_unorm(c.x, 31.0f) | xe_unorm(c.y, 63.0f) << 5 |
                          xe_unorm(c.z, 31.0f) << 11, 0u);
    case 10u: return uint2(xe_unorm(c.x, 255.0f) | xe_unorm(c.y, 255.0f) << 8, 0u);
    case 15u: return uint2(xe_unorm(c.x, 15.0f) | xe_unorm(c.y, 15.0f) << 4 |
                           xe_unorm(c.z, 15.0f) << 8 | xe_unorm(c.w, 15.0f) << 12, 0u);
    case 24u: return uint2(xe_unorm(c.x, 65535.0f), 0u);
    case 30u: return uint2(f2xhalf(c.x), 0u);
    case 7u: return uint2(xe_unorm(c.x, 1023.0f) | xe_unorm(c.y, 1023.0f) << 10 |
                          xe_unorm(c.z, 1023.0f) << 20 | xe_unorm(c.w, 3.0f) << 30, 0u);
    case 25u: return uint2(xe_unorm(c.x, 65535.0f) | xe_unorm(c.y, 65535.0f) << 16, 0u);
    case 26u: return uint2(xe_unorm(c.x, 65535.0f) | xe_unorm(c.y, 65535.0f) << 16,
                           xe_unorm(c.z, 65535.0f) | xe_unorm(c.w, 65535.0f) << 16);
    case 31u: return uint2(f2xhalf(c.x) | f2xhalf(c.y) << 16, 0u);
    case 32u: return uint2(f2xhalf(c.x) | f2xhalf(c.y) << 16,
                           f2xhalf(c.z) | f2xhalf(c.w) << 16);
    case 36u: return uint2(asuint(c.x), 0u);
    case 37u: return uint2(asuint(c.x), asuint(c.y));
    }
    /* 8_8_8_8 and anything else 32bpp */
    return uint2(xe_unorm(c.x, 255.0f) | xe_unorm(c.y, 255.0f) << 8 |
                 xe_unorm(c.z, 255.0f) << 16 | xe_unorm(c.w, 255.0f) << 24, 0u);
}

/* one EDRAM sample of the resolve source, decoded */
float4 rs_sample(RWStructuredBuffer<uint> edram, StructuredBuffer<uint> st,
                 bool depth, uint ci, uint fmt, bool wide, uint pitch,
                 uint sxn, uint syn, uint x, uint y, uint s, uint sub,
                 out uint raw)
{
    uint xs = x * sxn + (sxn == 2u ? (s & 1u) : 0u);
    uint ys = y * syn + (syn == 2u ? (sxn == 2u ? (s >> 1) : s) : 0u);
    uint a = depth ? edram_daddr(ci & 0xfffu, pitch * sxn, xs, ys)
                   : edram_addr(ci & 0xfffu, pitch * sxn, xs, ys, wide);
    raw = edram[a * XE_SS + sub];
    if (depth) {
        bool dfloat = ((reg(st, 0x2002u) >> 16) & 1u) != 0u;
        float z = dfloat ? f20e4_to_f32(raw >> 8) : float(raw >> 8) / 16777215.0f;
        return float4(z, 0.0f, 0.0f, 1.0f);
    }
    return rt_unpack(fmt, raw, wide ? edram[((a + 1u) % XE_EDRAM_WORDS) *
                                            XE_SS + sub] : 0u);
}

/* write the bits in mask of a (swapped) dword of plane sub, and of guest
 * RAM for the plane that stands for it */
void rs_store(uint addr, uint v, uint mask, uint sub)
{
    uint w = (addr & XE_RAM_MASK) >> 2;
#if XE_SCALE > 1
    uint at = g_vram[XE_PT_BASE + (w >> 10)];
    if (at) {
        uint i = at + (w & 1023u) * XE_SS + sub;
        g_vram[i] = mask == 0xffffffffu ? v : (g_vram[i] & ~mask) | v;
    }
    if (sub != XE_SUB) {
        return;
    }
#endif
    g_ram[w] = mask == 0xffffffffu ? v : (g_ram[w] & ~mask) | v;
}

/*
 * Resolve: one thread per destination dword (1, 2 or 4 pixels, or one
 * 64-bit pixel), so partial dwords at the edges are merged without races.
 * The host dispatches ceil(width / pixels per dword / 8) x ceil(height / 8)
 * groups; threads past the rectangle return.
 */
[RootSignature(XE_BASE_RS)]
[numthreads(8, 8, 1)]
void xe_resolve(uint2 gid : SV_DispatchThreadID)
{
    uint cc = reg(g_st, 0x2318u), dbase = reg(g_st, 0x2319u);
    uint dp = reg(g_st, 0x231au), dinfo = reg(g_st, 0x231bu);
    uint dpitch = dp & 0x3fffu, dheight = (dp >> 16) & 0x3fffu;
    uint si = reg(g_st, 0x2000u), pitch = si & 0x3fffu, ms = (si >> 16) & 3u;
    uint sxn = ms >= 2u ? 2u : 1u, syn = ms >= 1u ? 2u : 1u;
    uint src_sel = cc & 7u, sample_sel = (cc >> 4) & 7u;
    uint dendian = dinfo & 7u, dfmt = (dinfo >> 7) & 0x3fu;
    bool dswap = ((dinfo >> 24) & 1u) != 0u;
    int dbias = int(dinfo << 10) >> 26;
    bool depth = src_sel >= 4u;
    uint ci = reg(g_st, src_sel == 0u ? 0x2001u : src_sel == 1u ? 0x2003u :
                        src_sel == 2u ? 0x2004u : src_sel == 3u ? 0x2005u :
                        0x2002u);
    uint sfmt = (ci >> 16) & 0xfu;
    bool wide = !depth && rt_wide(sfmt);
    uint lb = fmt_log_bpb(dfmt);
    uint per = lb >= 2u ? 1u : (4u >> lb);          /* pixels per dword */
    uint nsamp = ms == 0u ? 1u : ms == 1u ? 2u : 4u;

    int y = r.y0 + int(gid.y);
    int xg = (r.x0 & ~int(per - 1u)) + int(gid.x * per);   /* first pixel */
    if (y >= r.y1 || xg >= r.x1) {
        return;
    }
    int dy = y - (r.y0 & ~31);
    if (dy < 0 || (dheight && dy >= int(dheight))) {
        return;
    }
    uint wpitch = dpitch ? dpitch : 32u;
  [loop] for (uint sub = 0u; sub < XE_SS; sub++) {  /* every plane alike */
    uint word = 0u, wmask = 0u, word_addr = 0u;
    bool have = false;
    for (uint j = 0u; j < per; j++) {
        int x = xg + int(j);
        int dx = x - (r.x0 & ~31);
        if (x < r.x0 || x >= r.x1 || dx < 0 || (dpitch && dx >= int(dpitch))) {
            continue;
        }
        float4 c = float4(0.0f, 0.0f, 0.0f, 0.0f);
        uint raw = 0u;
        uint s0 = 0u, ns = 1u;
        if (nsamp > 1u) {
            if (sample_sel <= 3u) {
                s0 = min(sample_sel, nsamp - 1u);
            } else if (sample_sel == 4u) {
                ns = 2u;
            } else if (sample_sel == 5u) {
                s0 = nsamp == 4u ? 2u : 0u; ns = 2u;
            } else {
                ns = nsamp;
            }
            if (depth) {
                ns = 1u;                            /* depth: one sample */
            }
        }
        for (uint s = s0; s < s0 + ns; s++) {
            c += rs_sample(g_edram, g_st, depth, ci, sfmt, wide, pitch, sxn,
                           syn, uint(x), uint(y), s, sub, raw);
        }
        c /= float(ns);
        if (dswap) {
            c = c.zyxw;
        }
        if (dbias) {
            c *= ldexp(1.0f, float(dbias));
        }
        uint idx = tiled_offset(uint(dx), uint(dy), wpitch, lb);
        uint addr = dbase + (idx << lb);
        uint2 v;
        if (depth && (dfmt == 6u || dfmt == 22u || dfmt == 23u || dfmt == 33u)) {
            v = uint2(raw, 0u);                     /* raw 24:8 depth/stencil */
        } else {
            v = dst_pack(dfmt, c);
        }
        if (lb >= 2u) {                             /* (per is 1) */
            rs_store(addr, gswap(v.x, dendian), 0xffffffffu, sub);
            if (lb == 3u) {
                rs_store(addr + 4u, gswap(v.y, dendian), 0xffffffffu, sub);
            }
            break;
        }
        /* sub-dword: merge in the (unswapped) dword */
        uint sh = (addr & 3u) * 8u;
        uint m = (lb == 0u ? 0xffu : 0xffffu) << sh;
        word |= (v.x << sh) & m;
        wmask |= m;
        word_addr = addr & ~3u;
        have = true;
    }
    if (have) {
        rs_store(word_addr, gswap(word, dendian), gswap(wmask, dendian), sub);
    }
  }
}

/* command-processor memory writes, in order, on the GPU timeline */
[RootSignature(XE_BASE_RS)]
[numthreads(1, 1, 1)]
void xe_memwrite(uint3 gid : SV_DispatchThreadID)
{
    for (uint i = 0u; i < g_nwrites; i++) {
        g_ram[(g_writes[i].x & XE_RAM_MASK) >> 2] = g_writes[i].y;
    }
}

[RootSignature(XE_BASE_RS)]
[numthreads(8, 8, 1)]
void xe_clear(uint2 gid : SV_DispatchThreadID)
{
    int x = r.x0 + int(gid.x), y = r.y0 + int(gid.y);
    if (x >= r.x1 || y >= r.y1) {
        return;
    }
    uint cc = reg(g_st, 0x2318u);
    uint si = reg(g_st, 0x2000u), pitch = si & 0x3fffu, ms = (si >> 16) & 3u;
    uint sxn = ms >= 2u ? 2u : 1u, syn = ms >= 1u ? 2u : 1u;
    uint src_sel = cc & 7u;
    for (uint ys = uint(y) * syn; ys < uint(y + 1) * syn; ys++) {
        for (uint xs = uint(x) * sxn; xs < uint(x + 1) * sxn; xs++) {
            if (r.clear_color && src_sel < 4u) {
                uint ci = reg(g_st, src_sel == 0u ? 0x2001u : 0x2002u + src_sel);
                bool wide = rt_wide((ci >> 16) & 0xfu);
                uint a = edram_addr(ci & 0xfffu, pitch * sxn, xs, ys, wide);
                uint a1 = (a + 1u) % XE_EDRAM_WORDS;
                for (uint sub = 0u; sub < XE_SS; sub++) {
                    /* RB_COLOR_CLEAR_LO, RB_COLOR_CLEAR */
                    g_edram[a * XE_SS + sub] = reg(g_st, 0x231fu);
                    if (wide) {
                        g_edram[a1 * XE_SS + sub] = reg(g_st, 0x231eu);
                    }
                }
            }
            if (r.clear_depth) {
                uint a = edram_daddr(reg(g_st, 0x2002u) & 0xfffu, pitch * sxn,
                                     xs, ys);
                for (uint sub = 0u; sub < XE_SS; sub++) {
                    g_edram[a * XE_SS + sub] = reg(g_st, 0x231du); /* RB_DEPTH_CLEAR */
                }
            }
        }
    }
}

#if XE_SCALE > 1
/*
 * Start pages of the pool from guest RAM, before a resolve writes only
 * part of them: every plane gets what the guest has.  r.x0 is the first
 * guest page; the host dispatches (16, pages, 1).
 */
[RootSignature(XE_BASE_RS)]
[numthreads(64, 1, 1)]
void xe_hi_fill(uint2 gid : SV_DispatchThreadID)
{
    uint page = uint(r.x0) + gid.y;
    uint at = g_vram[XE_PT_BASE + page];
    if (at) {
        uint v = g_ram[page * 1024u + gid.x];
        for (uint sub = 0u; sub < XE_SS; sub++) {
            g_vram[at + gid.x * XE_SS + sub] = v;
        }
    }
}

/*
 * The EDRAM for the CPU: plane XE_SUB, into u0 (not guest RAM here, but
 * the 1x copy of the EDRAM that the host then copies to g->edram).
 */
[RootSignature(XE_BASE_RS)]
[numthreads(64, 1, 1)]
void xe_ed_down(uint i : SV_DispatchThreadID)
{
    if (i < XE_EDRAM_WORDS) {
        g_ram[i] = g_edram[i * XE_SS + XE_SUB];
    }
}

/*
 * ... and back from g->edram (u2 here): only the samples that are not what
 * xe_ed_down last handed out were written by the CPU, the others keep
 * their planes.
 */
[RootSignature(XE_BASE_RS)]
[numthreads(64, 1, 1)]
void xe_ed_up(uint i : SV_DispatchThreadID)
{
    if (i < XE_EDRAM_WORDS) {
        uint v = g_vram[i];
        if (v != g_ram[i]) {
            g_ram[i] = v;
            for (uint sub = 0u; sub < XE_SS; sub++) {
                g_edram[i * XE_SS + sub] = v;
            }
        }
    }
}

/*
 * Scan-out at scale: de-tile the front buffer's viewport (x0, y0), x1 x y1
 * guest pixels at byte address `copy`, pitch `clear_color`, into u1, a
 * linear picture of clear_depth & 0xffff x clear_depth >> 16 pixels.  That
 * is XE_SCALE times as large, or smaller: then a pixel is the average of
 * what it covers.
 */
uint scan_pixel(uint2 s)
{
    uint2 p = s / XE_SCALE + uint2(uint(r.x0), uint(r.y0));
    uint a = ((r.copy >> 2) + tiled_offset(p.x, p.y, r.clear_color, 2u)) &
             (XE_RAM_MASK >> 2);
    uint at = g_vram[XE_PT_BASE + (a >> 10)];
    uint sub = (s.y % XE_SCALE) * XE_SCALE + s.x % XE_SCALE;
    return (at ? g_vram[at + (a & 1023u) * XE_SS + sub] : g_ram[a]) &
           0xffffffu;
}

[RootSignature(XE_BASE_RS)]
[numthreads(8, 8, 1)]
void xe_scanout(uint2 gid : SV_DispatchThreadID)
{
    uint2 src = uint2(uint(r.x1), uint(r.y1)) * XE_SCALE;
    uint2 size = uint2(r.clear_depth & 0xffffu, r.clear_depth >> 16);
    if (gid.x >= size.x || gid.y >= size.y) {
        return;
    }
    if (size.x == src.x && size.y == src.y) {
        g_edram[gid.y * size.x + gid.x] = scan_pixel(gid);
        return;
    }
    float2 step = float2(src) / float2(size);
    float2 a = float2(gid) * step, b = a + step;
    uint2 i0 = uint2(a), i1 = min(uint2(ceil(b)), src);
    float3 sum = 0.0;
    float total = 0.0;
    for (uint y = i0.y; y < i1.y; y++) {
        float wy = min(b.y, float(y + 1u)) - max(a.y, float(y));
        for (uint x = i0.x; x < i1.x; x++) {
            float wt = wy * (min(b.x, float(x + 1u)) - max(a.x, float(x)));
            uint c = scan_pixel(uint2(x, y));
            sum += wt * float3(c & 0xffu, (c >> 8) & 0xffu, c >> 16);
            total += wt;
        }
    }
    uint3 c = uint3(sum / total + 0.5);
    g_edram[gid.y * size.x + gid.x] = c.x | (c.y << 8) | (c.z << 16);
}
#endif /* XE_SCALE > 1 */

#endif /* XE_BASE */
