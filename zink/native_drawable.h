/* SPDX-License-Identifier: MIT */
#ifndef NVK_NATIVE_DRAWABLE_H
#define NVK_NATIVE_DRAWABLE_H
#include <OpenGL/OpenGL.h>
#include <IOSurface/IOSurface.h>
#include <stdint.h>
#include <stdbool.h>
/* AppKit calls bind on main. Rendering acquires only published layer state;
 * it never synchronously dispatches to main or changes a view's layer tree. */
void nvk_native_bind_view(CGLContextObj, void *view);
void nvk_native_remove(CGLContextObj);
/* A missing view can become usable after AppKit attaches it. Auto mode may
 * use its GPU fallback meanwhile, then retry native presentation. */
enum { NVK_NATIVE_NO_VIEW = 3, NVK_NATIVE_SKIPPED = 4, NVK_NATIVE_USE_CARRIER = 5 };
/* 1 = drawable, 2 = resize/hidden/setup pending, 3 = no view yet,
 * 4 = unsynchronized swap with no drawable ready, 5 = use carrier for this
 * view, 0 = unsupported/failed. */
int nvk_native_acquire(CGLContextObj, uint32_t vendor, uint32_t device,
                       unsigned width, unsigned height, int opaque, bool can_skip,
                       void **frame, IOSurfaceRef *surface);
bool nvk_native_device_is_turing(uint32_t vendor, uint32_t device);
int nvk_native_publish(void *frame);
void nvk_native_release(void *frame);
#endif
