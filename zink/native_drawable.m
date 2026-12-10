/* SPDX-License-Identifier: MIT */
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include "native_drawable.h"
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

@interface NVKZinkTarget : NSObject
@property(weak) NSView *view;
@property(weak) NSWindow *firstWindow;
@property(strong) CAMetalLayer *layer;
@property(strong) NSMapTable<NSView *, CAMetalLayer *> *inactiveLayers;
@property uint32_t deviceID;
@property unsigned width, height;
@property BOOL pending, opaque, displaySync, secondaryWindow;
@property BOOL prefetchActive, prefetchPending;
@property uint64_t generation;
@property uint64_t nextAcquireNs;
@property uint64_t minIntervalNs;
@property(strong) id<CAMetalDrawable> readyDrawable;
@end
@implementation NVKZinkTarget
@end
@interface NVKZinkFrame : NSObject
@property(strong) id<CAMetalDrawable> drawable;
@property(strong) CAMetalLayer *layer;
@end
@implementation NVKZinkFrame
@end

static uint64_t mailbox_min_interval_ns(void)
{
   const char *value = getenv("NVKZINK_MAILBOX_MIN_US");
   if (!value || !*value) return 0;
   char *end = NULL;
   unsigned long long us = strtoull(value, &end, 10);
   return end != value && us <= UINT64_MAX / 1000ull ? us * 1000ull : 0;
}

// Called under the target lock. Any running acquisition discards its result.
static void reset_prefetch(NVKZinkTarget *target)
{
   ++target.generation;
   target.prefetchActive = NO;
   target.nextAcquireNs = 0;
   target.readyDrawable = nil;
}

// Called on main under the target lock. The views own the inactive layers.
static void remove_inactive_layers(NVKZinkTarget *target)
{
   for (CAMetalLayer *layer in target.inactiveLayers.objectEnumerator)
      [layer removeFromSuperlayer];
   target.inactiveLayers = nil;
}

// Called under the target lock. The worker never holds this lock across
// nextDrawable, so it cannot hold up the application's swap thread.
static void prefetch_drawable(NVKZinkTarget *target, CAMetalLayer *layer)
{
   if (target.prefetchPending) return;
   target.prefetchPending = YES;
   uint64_t generation = target.generation;
   dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
      @autoreleasepool {
         id<CAMetalDrawable> drawable = nil;
         @try { drawable = [layer nextDrawable]; }
         @catch (NSException *exception) {
            fprintf(stderr, "NVK Zink: asynchronous drawable acquisition failed: %s\n", exception.reason.UTF8String);
         }
         @synchronized(target) {
            target.prefetchPending = NO;
            if (target.generation == generation) {
               target.readyDrawable = drawable;
               if (!drawable) target.prefetchActive = NO;
            }
         }
      }
   });
}

static NSMutableDictionary<NSValue *, NVKZinkTarget *> *bindings(void)
{
   static NSMutableDictionary *table;
   static dispatch_once_t once;
   dispatch_once(&once, ^{ table = [NSMutableDictionary new]; });
   return table;
}

/* Match the actual NVK PCI device, not MTLCreateSystemDefaultDevice (which
 * can choose an Intel iGPU). Ambiguous identical NVIDIA cards are refused,
 * matching the native Minecraft runtime's current qualification limit. */
static id<MTLDevice> metal_device(uint32_t vendor, uint32_t deviceID)
{
   if (vendor != 0x10de) return nil;
   io_iterator_t iterator = 0;
   if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("NVAccel"), &iterator)) return nil;
   uint64_t selected = 0; unsigned matches = 0;
   for (io_service_t service; (service = IOIteratorNext(iterator)); IOObjectRelease(service)) {
      io_registry_entry_t parent = 0;
      if (IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent)) continue;
      CFTypeRef data = IORegistryEntryCreateCFProperty(parent, CFSTR("device-id"), NULL, 0);
      uint32_t candidate = 0;
      if (data && CFGetTypeID(data) == CFDataGetTypeID() && CFDataGetLength(data) >= 4)
         memcpy(&candidate, CFDataGetBytePtr(data), 4);
      if (data) CFRelease(data);
      IOObjectRelease(parent);
      if (candidate == deviceID) { IORegistryEntryGetRegistryEntryID(service, &selected); ++matches; }
   }
   IOObjectRelease(iterator);
   if (matches != 1) return nil;
   for (id<MTLDevice> device in MTLCopyAllDevices())
      if (device.registryID == selected) return device;
   return nil;
}

static bool device_generation_is_turing(uint32_t deviceID)
{
   io_iterator_t iterator = 0;
   if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOPCIDevice"), &iterator)) return false;
   bool turing = false;
   for (io_service_t service; !turing && (service = IOIteratorNext(iterator)); IOObjectRelease(service)) {
      CFTypeRef profile = IORegistryEntryCreateCFProperty(service, CFSTR("nvrm-gpu-profile"), NULL, 0);
      if (!profile) continue;
      CFTypeRef data = IORegistryEntryCreateCFProperty(service, CFSTR("device-id"), NULL, 0);
      uint32_t candidate = 0;
      if (data && CFGetTypeID(data) == CFDataGetTypeID() && CFDataGetLength(data) >= 4)
         memcpy(&candidate, CFDataGetBytePtr(data), 4);
      if (data) CFRelease(data);
      if ((candidate & 0xffff) == deviceID && CFGetTypeID(profile) == CFDictionaryGetTypeID()) {
         CFTypeRef generation = CFDictionaryGetValue((CFDictionaryRef)profile, CFSTR("generation"));
         turing = generation && CFGetTypeID(generation) == CFStringGetTypeID() &&
                  CFStringHasPrefix((CFStringRef)generation, CFSTR("Turing"));
      }
      CFRelease(profile);
   }
   IOObjectRelease(iterator);
   return turing;
}

bool nvk_native_device_is_turing(uint32_t vendor, uint32_t deviceID)
{
   static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
   static bool known, turing;
   static uint32_t known_vendor, known_device;
   os_unfair_lock_lock(&lock);
   bool hit = known && known_vendor == vendor && known_device == deviceID;
   bool result = turing;
   os_unfair_lock_unlock(&lock);
   if (hit) return result;
   result = vendor == 0x10de && device_generation_is_turing(deviceID);
   os_unfair_lock_lock(&lock);
   known = true; known_vendor = vendor; known_device = deviceID; turing = result;
   os_unfair_lock_unlock(&lock);
   return result;
}

void nvk_native_bind_view(CGLContextObj context, void *pointer)
{
   const char *mode = getenv("NVKZINK_PRESENT");
   if (!context || ![NSThread isMainThread] ||
       (mode && strcmp(mode, "native") && strcmp(mode, "auto"))) return;
   NSView *view = (__bridge NSView *)pointer;
   NSMutableDictionary *table = bindings();
   @synchronized(table) {
      NSValue *key = [NSValue valueWithPointer:context];
      NVKZinkTarget *target = table[key];
      if (!target && view) { target = [NVKZinkTarget new]; table[key] = target; }
      @synchronized(target) {
         NSView *previous = target.view;
         NSWindow *window = view.window;
         if (previous != view) {
            reset_prefetch(target);
            NSWindow *previousWindow = previous.window;
            if (target.layer && previousWindow && window && previousWindow != window) {
               // A toolkit can switch windows before AppKit composites the last swap.
               if (!target.inactiveLayers)
                  target.inactiveLayers = [NSMapTable weakToWeakObjectsMapTable];
               [target.inactiveLayers setObject:target.layer forKey:previous];
            } else {
               [target.layer removeFromSuperlayer];
            }
            target.layer = nil;
            if (view) {
               CAMetalLayer *layer = [target.inactiveLayers objectForKey:view];
               [target.inactiveLayers removeObjectForKey:view];
               CALayer *parent = layer.superlayer;
               if (parent && parent == view.layer) target.layer = layer;
               else [layer removeFromSuperlayer];
            } else {
               remove_inactive_layers(target);
            }
            target.view = view; target.width = target.height = 0;
            target.pending = NO;
         }
         NSWindow *first = target.firstWindow;
         if (!first && window) target.firstWindow = window;
         target.secondaryWindow = (!mode || !strcmp(mode, "auto")) && first && window && window != first;
      }
   }
}

void nvk_native_remove(CGLContextObj context)
{
   NSMutableDictionary *table = bindings();
   NVKZinkTarget *target;
   @synchronized(table) {
      NSValue *key = [NSValue valueWithPointer:context];
      target = table[key]; [table removeObjectForKey:key];
   }
   if (!target) return;
   void (^remove)(void) = ^{
      @synchronized(target) {
         reset_prefetch(target);
         [target.layer removeFromSuperlayer]; target.layer = nil; target.view = nil;
         remove_inactive_layers(target);
      }
   };
   if ([NSThread isMainThread]) remove(); else dispatch_async(dispatch_get_main_queue(), remove);
}

static void configure(NVKZinkTarget *target, uint32_t vendor, uint32_t deviceID,
                      unsigned width, unsigned height, BOOL opaque, BOOL displaySync,
                      BOOL carrier, uint64_t generation)
{
   NSCAssert([NSThread isMainThread], @"Layer configuration belongs to main");
   id<MTLDevice> device = carrier ? nil : metal_device(vendor, deviceID);
   @synchronized(target) {
      if (target.generation != generation) return;
      NSView *view = target.view;
      target.pending = NO;
      if (carrier) {
         reset_prefetch(target);
         [target.layer removeFromSuperlayer]; target.layer = nil;
         return;
      }
      if (!view || !device) return;
      reset_prefetch(target);
      if (!target.layer) {
         view.wantsLayer = YES;
         CAMetalLayer *layer = [CAMetalLayer layer];
         layer.frame = view.bounds;
         layer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
         layer.framebufferOnly = NO;
         layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
         layer.maximumDrawableCount = 3;
         layer.allowsNextDrawableTimeout = YES;
         [view.layer addSublayer:layer];
         target.layer = layer;
      }
      target.layer.device = device;
      target.layer.opaque = opaque;
      target.opaque = opaque;
      /* CGLSetParameter updates the Apple context carrier, but our native
       * drawable bypasses Apple's swap. Mirror its requested interval here;
       * CAMetalLayer otherwise enables display synchronization by default. */
      target.layer.displaySyncEnabled = displaySync;
      target.displaySync = displaySync;
      target.layer.frame = view.bounds;
      target.layer.contentsScale = view.wantsBestResolutionOpenGLSurface ? view.window.backingScaleFactor : 1;
      target.layer.drawableSize = CGSizeMake(width, height);
      target.minIntervalNs = mailbox_min_interval_ns();
      target.deviceID = deviceID; target.width = width; target.height = height;
   }
}

int nvk_native_acquire(CGLContextObj context, uint32_t vendor, uint32_t deviceID,
                       unsigned width, unsigned height, int opaque, bool can_skip,
                       void **frame, IOSurfaceRef *surface)
{
   if (!context || !frame || !surface || !width || !height) return 0;
   *frame = NULL; *surface = NULL;
   GLint interval = 1;
   CGLGetParameter(context, kCGLCPSwapInterval, &interval);
   BOOL displaySync = interval != 0;
   const char *mailbox = getenv("NULLMOTH_PRESENT_MAILBOX");
   const BOOL prefetch = can_skip && !displaySync && (!mailbox || strcmp(mailbox, "0") != 0);
   @autoreleasepool {
      @try {
         NSMutableDictionary *table = bindings();
         NVKZinkTarget *target;
         @synchronized(table) { target = table[[NSValue valueWithPointer:context]]; }
         if (!target && [NSThread isMainThread]) {
            NSOpenGLContext *current = [NSOpenGLContext currentContext];
            if (current.CGLContextObj == context && current.view)
               nvk_native_bind_view(context, (__bridge void *)current.view);
            @synchronized(table) { target = table[[NSValue valueWithPointer:context]]; }
         }
         if (!target) return NVK_NATIVE_NO_VIEW;
         BOOL setup = NO, carrier;
         uint64_t generation;
         @synchronized(target) {
            if (!target.view) return NVK_NATIVE_NO_VIEW;
            /* A toolkit can rebind its context before the compositor shows a
             * secondary window. The carrier keeps its last swap across rebinds.
             * Unsynchronized swaps still need native drawable prefetch. */
            carrier = displaySync && target.secondaryWindow;
            if (carrier && !target.layer && !target.pending) return NVK_NATIVE_USE_CARRIER;
            BOOL needsSetup = carrier || !target.layer || target.deviceID != deviceID ||
                              target.width != width || target.height != height ||
                              target.opaque != (opaque != 0) || target.displaySync != displaySync;
            generation = target.generation;
            if (!target.pending && needsSetup) {
               target.pending = YES; setup = YES;
            }
         }
         if (setup) {
            void (^update)(void) = ^{
               configure(target, vendor, deviceID, width, height, opaque != 0, displaySync, carrier, generation);
            };
            if ([NSThread isMainThread]) update();
            else dispatch_async(dispatch_get_main_queue(), update);
         }
         CAMetalLayer *layer;
         id<CAMetalDrawable> drawable = nil;
         BOOL synchronous = YES;
         @synchronized(target) {
            if (target.pending) return 2;
            if (!target.view) return NVK_NATIVE_NO_VIEW;
            if (carrier != (displaySync && target.secondaryWindow)) return 2;
            layer = target.layer;
            if (carrier) return layer ? 2 : NVK_NATIVE_USE_CARRIER;
            if (!layer) return 0;
            if (target.width != width || target.height != height || target.deviceID != deviceID ||
                target.opaque != (opaque != 0) || target.displaySync != displaySync) return 2;
            if (prefetch && target.prefetchActive) {
               synchronous = NO;
               uint64_t minInterval = target.minIntervalNs;
               uint64_t now = minInterval ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
               if (minInterval && now < target.nextAcquireNs) {
                  if (!target.readyDrawable) prefetch_drawable(target, layer);
                  drawable = nil;
               } else {
                  drawable = target.readyDrawable;
                  target.readyDrawable = nil;
                  if (drawable && minInterval) {
                     uint64_t scheduled = target.nextAcquireNs + minInterval;
                     target.nextAcquireNs = scheduled > now ? scheduled : now + minInterval;
                  }
                  prefetch_drawable(target, layer);
               }
            } else if (prefetch) {
               // Qualify the first drawable synchronously after configuration.
               target.prefetchActive = YES;
               if (target.minIntervalNs)
                  target.nextAcquireNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + target.minIntervalNs;
            } else if (target.prefetchActive) {
               reset_prefetch(target);
            }
         }
         if (!drawable && !synchronous) return NVK_NATIVE_SKIPPED;
         if (synchronous) drawable = [layer nextDrawable];
         if (!drawable) return 2;
         id<MTLTexture> texture = drawable.texture;
         if (texture.width != width || texture.height != height) return 2;
         if (texture.device.registryID != layer.device.registryID || !texture.iosurface ||
             texture.iosurfacePlane != 0 || texture.pixelFormat != MTLPixelFormatBGRA8Unorm) return 0;
         NVKZinkFrame *item = [NVKZinkFrame new];
         item.drawable = drawable; item.layer = layer;
         *surface = texture.iosurface;
         *frame = (__bridge_retained void *)item;
         return 1;
      } @catch (NSException *exception) {
         fprintf(stderr, "NVK Zink: acquiring native drawable failed: %s\n", exception.reason.UTF8String);
         return 0;
      }
   }
}

int nvk_native_publish(void *frame)
{
   if (!frame) return 0;
   @autoreleasepool {
      @try { [((__bridge NVKZinkFrame *)frame).drawable present]; return 1; }
      @catch (NSException *exception) {
         fprintf(stderr, "NVK Zink: native drawable publication failed: %s\n", exception.reason.UTF8String);
         return 0;
      }
   }
}

void nvk_native_release(void *frame)
{
   if (frame) { @autoreleasepool { id item = CFBridgingRelease(frame); (void)item; } }
}
