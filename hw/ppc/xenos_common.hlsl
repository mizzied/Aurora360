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
 * unpack, and the resolve / clear / memory-write kernels (XE_BASE).  Still
 * to port from xenos_common.metal: vertex and texture fetch, texture
 * untiling, primitive assembly, the guest VS / PS entry points with the
 * ROV output merger, and the host render target paths.
 *
 * Semantics follow Xenia (shader_interpreter.cc, the ROV output merger,
 * xenos.cc conversions) and the software renderer in xenos_gpu.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define XE_EDRAM_WORDS  2621440u            /* 10 MiB */
#define XE_RAM_MASK     0x1fffffffu

/* guest RAM as guest shaders see it: writable when they export to memory */
#if defined(XE_MEMEXPORT) || defined(XE_BASE)
#define XE_RAM RWStructuredBuffer<uint>
#else
#define XE_RAM StructuredBuffer<uint>
#endif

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
    uint dbg;           /* debugging (X360_HOSTRT_DBG bit 16: alpha view) */
};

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
/* base kernels: resolve, clear, command-processor memory writes       */

#ifdef XE_BASE

/*
 * One root signature for the base kernels, embedded in the compiled
 * library (xenos_d3d12.c creates it from the blob):
 *   b0  XeResolveArgs (root constants)    u0  guest RAM
 *   u1  EDRAM                             t0  register snapshot (st)
 *   t1  memory writes (uint2 pairs)       b1  memory write count
 */
#define XE_BASE_RS \
    "RootConstants(num32BitConstants=8, b0), UAV(u0), UAV(u1), SRV(t0), " \
    "SRV(t1), RootConstants(num32BitConstants=1, b1)"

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
                 uint sxn, uint syn, uint x, uint y, uint s, out uint raw)
{
    uint xs = x * sxn + (sxn == 2u ? (s & 1u) : 0u);
    uint ys = y * syn + (syn == 2u ? (sxn == 2u ? (s >> 1) : s) : 0u);
    uint a = depth ? edram_daddr(ci & 0xfffu, pitch * sxn, xs, ys)
                   : edram_addr(ci & 0xfffu, pitch * sxn, xs, ys, wide);
    raw = edram[a];
    if (depth) {
        bool dfloat = ((reg(st, 0x2002u) >> 16) & 1u) != 0u;
        float z = dfloat ? f20e4_to_f32(raw >> 8) : float(raw >> 8) / 16777215.0f;
        return float4(z, 0.0f, 0.0f, 1.0f);
    }
    return rt_unpack(fmt, raw, wide ? edram[(a + 1u) % XE_EDRAM_WORDS] : 0u);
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
                           syn, uint(x), uint(y), s, raw);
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
        if (lb >= 2u) {
            g_ram[(addr & XE_RAM_MASK) >> 2] = gswap(v.x, dendian);
            if (lb == 3u) {
                g_ram[((addr + 4u) & XE_RAM_MASK) >> 2] = gswap(v.y, dendian);
            }
            return;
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
        uint p = (word_addr & XE_RAM_MASK) >> 2;
        uint cur = gswap(g_ram[p], dendian);
        g_ram[p] = gswap((cur & ~wmask) | word, dendian);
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
                g_edram[a] = reg(g_st, 0x231fu);    /* RB_COLOR_CLEAR_LO */
                if (wide) {
                    g_edram[(a + 1u) % XE_EDRAM_WORDS] = reg(g_st, 0x231eu);
                }
            }
            if (r.clear_depth) {
                uint a = edram_daddr(reg(g_st, 0x2002u) & 0xfffu, pitch * sxn,
                                     xs, ys);
                g_edram[a] = reg(g_st, 0x231du);    /* RB_DEPTH_CLEAR */
            }
        }
    }
}

#endif /* XE_BASE */
