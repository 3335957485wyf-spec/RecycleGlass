/* GPU blur — D3D11 separable box-blur pipeline for the drag fast path.
 *
 * The CPU blur (prefix sums) is radius-free but still costs ~1 ms on the UI
 * thread, and the 2x bilinear crop of the blurred plane costs another ~1 ms:
 * together they eat half the 240 Hz frame budget and the drag stutters as
 * soon as blur_radius > 0.  This module moves the whole
 * downsample -> blur -> upsample chain to the GPU:
 *
 *   upload card rect -> 2x2 box downsample -> 3x separable box blur
 *                    -> bilinear upsample -> one small readback
 *
 * Pixel semantics match glass.c's downsample2 + blur_bgra (sigma halved at
 * half resolution, three box passes, edge-clamped) to within UNORM rounding.
 * Any failure (no D3D11, device lost) returns FALSE and the caller keeps its
 * CPU path - the glass never depends on the GPU succeeding. */
#ifndef BLUR_GPU_H
#define BLUR_GPU_H

#include <windows.h>

/* Lazy device + shader setup.  Safe to call repeatedly; builds the device on
 * first use (the caller decides when that is worth it). */
BOOL gpu_blur_init(void);

/* Full-resolution in/out: src/dst are w*h BGRA (4 bytes/pixel, w,h >= 4).
 * sigma is the FULL-resolution blur sigma (glass_drag_backdrop's r); the chain
 * blurs at half resolution with sigma/2 exactly like the CPU path.
 *
 * allow_init = FALSE refuses to *create* the device: frames that are not on the
 * drag fast path then keep the caller's CPU blur instead of waking a 50 MB
 * D3D11 device for a widget that never gets dragged.  Once a drag has built the
 * device, later calls reuse it for the rest of the session. */
BOOL gpu_blur2x_ex(const BYTE *src, BYTE *dst, int w, int h, float sigma,
                   BOOL allow_init);

#endif
