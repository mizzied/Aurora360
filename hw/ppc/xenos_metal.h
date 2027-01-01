/*
 * Xenos (Xbox 360 GPU) on Metal
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_PPC_XENOS_METAL_H
#define HW_PPC_XENOS_METAL_H

#include "xenos_gpu.h"

/*
 * Guest RAM write tracking for the texture cache (xbox360.c): epochs of
 * the last write to each page, from QEMU's dirty log (CPU and device
 * writes) and from x360_ram_gpu_wrote (GPU writes that bypass QEMU).
 */
uint32_t x360_ram_epoch_now(void);
uint32_t x360_ram_written_epoch(uint32_t addr, uint32_t len);
void x360_ram_gpu_wrote(uint32_t addr, uint32_t len);
bool x360_ram_tracks_cpu(void);
/* for a backend that keeps its resolves at a higher resolution as well */
void x360_ram_gpu_resolved(uint32_t addr, uint32_t len);
uint32_t x360_ram_changed_epoch(uint32_t addr);
bool x360_ram_cpu_dirty(uint32_t addr);
/* something the command processor may be waiting for has happened */
void x360_cp_wake(void);

/* what xenos_metal_scanout did */
typedef enum XenosScanout {
    XENOS_SCANOUT_NONE,         /* nothing: show what is in guest RAM */
    XENOS_SCANOUT_NEW,          /* wrote a new picture */
    XENOS_SCANOUT_SAME,         /* the last picture is still to be shown */
} XenosScanout;

/*
 * Host GPU backend tunables, set from X360_CTL by xbox360.c on every host.
 * Defined by the backend, or by xenos_host_stub.c where there is none.
 */
extern int xenos_metal_decode_all;
extern int xenos_metal_hostrt_live;
extern uint32_t xenos_metal_skip_ps;
/* runtime shader defines (X360_CTL defs=), bumped gen = new pipelines */
extern char xenos_metal_defs[128];
extern int xenos_metal_prof;     /* X360_CTL prof=1: per-draw GPU times */
/* set on the command processor thread (deferred completion callbacks) */
extern __thread bool xenos_metal_on_cp_thread;
extern unsigned xenos_metal_defs_gen;
extern unsigned xenos_metal_framelog;
extern unsigned xenos_metal_swlog;
extern int xenos_metal_vsconc;       /* X360_CTL vsconc=0|1 */

#ifdef CONFIG_XENOS_D3D12
/* internal resolution: host pixels per guest pixel and axis (1, 2 or 3) */
unsigned xenos_metal_scale(void);
/*
 * The front buffer at that scale: w x h guest pixels at (vx, vy) of the
 * tiled 32bpp surface at base (pitch in pixels), into dst, as out_w x out_h
 * pixels (w and h times the scale, or smaller).  Call it without the BQL;
 * only the display thread may.
 */
XenosScanout xenos_metal_scanout(uint32_t base, unsigned pitch, int vx, int vy,
                                 int w, int h, int out_w, int out_h,
                                 uint8_t *dst, int stride);
#else
static inline unsigned xenos_metal_scale(void) { return 1; }
static inline XenosScanout xenos_metal_scanout(uint32_t base, unsigned pitch,
                                               int vx, int vy, int w, int h,
                                               int out_w, int out_h,
                                               uint8_t *dst, int stride)
{
    return XENOS_SCANOUT_NONE;
}
#endif

#if defined(CONFIG_DARWIN) || defined(CONFIG_XENOS_D3D12)
/* a host GPU backend: xenos_metal.m (macOS) or xenos_d3d12.c (Windows) */
/* Take over rendering if a suitable GPU exists (X360_GPU=soft disables). */
bool xenos_metal_init(XenosGPU *g, void *ram, size_t ram_size);
bool xenos_metal_enabled(void);
/* Record a draw; false = not supported here (use the software renderer). */
bool xenos_metal_draw(XenosGPU *g, uint32_t initiator, const uint32_t *imm,
                      unsigned nimm, uint32_t index_base, uint32_t index_info);
void xenos_metal_resolve(XenosGPU *g, int x0, int y0, int x1, int y1);
/*
 * Wait until all recorded GPU work has reached memory.  g->edram is only
 * current after xenos_metal_sync_edram (the Direct3D 12 backend keeps the
 * EDRAM in VRAM) or when xenos_metal_draw has just returned false.
 */
void xenos_metal_sync(void);
#ifdef CONFIG_XENOS_D3D12
void xenos_metal_sync_edram(void);
#else
static inline void xenos_metal_sync_edram(void) { xenos_metal_sync(); }
#endif
void xenos_metal_mig_pre_save(void);
void xenos_metal_mig_post_load(void);
void xenos_metal_new_frame(void);
/*
 * Call fn(opaque) once all recorded work has completed (maybe now, maybe
 * from another thread).
 */
void xenos_metal_after(void (*fn)(void *), void *opaque);
/* Submit recorded work without waiting. */
void xenos_metal_flush(void);
/* A CP memory write (little-endian dword) after all recorded work. */
bool xenos_metal_mem_write(uint32_t addr, uint32_t le_value);
void xenos_metal_stats(char *buf, size_t len);
void xenos_metal_counters(uint64_t c[5]);
#else
static inline bool xenos_metal_init(XenosGPU *g, void *ram, size_t ram_size)
{
    return false;
}
static inline bool xenos_metal_enabled(void) { return false; }
static inline bool xenos_metal_draw(XenosGPU *g, uint32_t initiator,
                                    const uint32_t *imm, unsigned nimm,
                                    uint32_t index_base, uint32_t index_info)
{
    return false;
}
static inline void xenos_metal_resolve(XenosGPU *g, int x0, int y0, int x1,
                                       int y1) {}
static inline void xenos_metal_sync(void) {}
static inline void xenos_metal_sync_edram(void) {}
static inline void xenos_metal_mig_pre_save(void) {}
static inline void xenos_metal_mig_post_load(void) {}
static inline void xenos_metal_new_frame(void) {}
static inline void xenos_metal_flush(void) {}
static inline void xenos_metal_after(void (*fn)(void *), void *opaque)
{
    fn(opaque);
}
static inline bool xenos_metal_mem_write(uint32_t addr, uint32_t le_value)
{
    return false;
}
static inline void xenos_metal_stats(char *buf, size_t len)
{
    buf[0] = 0;
}
static inline void xenos_metal_counters(uint64_t c[5])
{
    memset(c, 0, 5 * sizeof(*c));
}
#endif

#endif
