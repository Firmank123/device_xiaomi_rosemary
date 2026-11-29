// SPDX-License-Identifier: Apache-2.0
/*
 * libgp49.so - 3-symbol compatibility shim for Mali r49p1-03bet0 (gale A15)
 * running against rosemary (MT6785) stock libged.so and libgpu_aux.so.
 */
#define EXPORT __attribute__((visibility("default"), used))

EXPORT int GpuAuxBlitAHardwareBuffer(void *ctx, void *ahb)
{
    (void)ctx;
    (void)ahb;
    return -1; /* unsupported on A12 vendor; driver handles error cleanly */
}

EXPORT void ged_fr_swd_mark_frame(int a, int b, void *c, void *d)
{
    (void)a;
    (void)b;
    (void)c;
    (void)d;
}

EXPORT void ged_fr_swd_frame_destroy(void)
{
}
