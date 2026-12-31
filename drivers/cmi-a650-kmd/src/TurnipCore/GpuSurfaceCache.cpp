/* SPDX-License-Identifier: MIT */
#include "GpuSurfaceCache.h"
#include <libkern/c++/OSObject.h>

/* CMI SweetSurface hooks (defined in iokit/Kernel/arm/SweetSurface.cpp). */
extern "C" {
void sweet_surface_set_gpu_watch(void *surface, void *watch);
void sweet_surface_mark_gpu_written(void *surface);
extern void (*sweet_surface_gpu_wait_hook)(void *watch);
}

namespace {
GpuDevice *gDevice;

void waitHook(void *watch)
{
    GpuDevice *dev = __atomic_load_n(&gDevice, __ATOMIC_ACQUIRE);
    if (!dev || !watch) return;
    GpuRun run{};
    dev->waitSurface(watch, UINT64_MAX, &run);
}

void *watchSurface(void *surface)
{
    /* Use surface pointer itself as the watch key (retained until done()). */
    sweet_surface_set_gpu_watch(surface, surface);
    return surface;
}

void writtenSurface(void *watch)
{
    if (watch) sweet_surface_mark_gpu_written(watch);
}

void doneSurface(void *surface, void *watch)
{
    if (watch) sweet_surface_set_gpu_watch(surface, nullptr);
    if (surface) static_cast<OSObject *>(surface)->release();
}
} // namespace

void GpuSurfaceCachesStart(GpuDevice *device, void *, GpuServices *services)
{
    __atomic_store_n(&gDevice, device, __ATOMIC_RELEASE);
    sweet_surface_gpu_wait_hook = waitHook;
    services->surface_watch = watchSurface;
    services->surface_written = writtenSurface;
    services->surface_done = doneSurface;
}
