#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

extern int DisplayServicesGetBrightness(CGDirectDisplayID, float *);
extern int DisplayServicesSetBrightness(CGDirectDisplayID, float);
extern int DisplayServicesRegisterForBrightnessChangeNotifications(CGDirectDisplayID, uint32_t, CFNotificationCallback);
extern int DisplayServicesUnregisterForBrightnessChangeNotifications(CGDirectDisplayID, uint32_t);

static CFUUIDRef targetUUID;
static CGDirectDisplayID watchedDisplay;
static uint32_t registration;
static dispatch_source_t settleTimer;
static dispatch_time_t settleAt;
static float lastReported;
static bool pending;
static bool multipleValues;
static bool tracing;
static unsigned retryCount;

static CGDirectDisplayID onlineTarget(void)
{
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(0, NULL, &count) != kCGErrorSuccess || !count) return kCGNullDirectDisplay;
    CGDirectDisplayID display = CGDisplayGetDisplayIDFromUUID(targetUUID);
    if (!display || !CGDisplayIsOnline(display)) return kCGNullDirectDisplay;
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(display);
    bool matches = uuid && CFEqual(uuid, targetUUID);
    if (uuid) CFRelease(uuid);
    return matches ? display : kCGNullDirectDisplay;
}

static bool equalBrightness(float a, float b)
{
    return fabsf(a - b) < 0.0001f;
}

static void settleBrightness(void)
{
    if (!pending) return;
    if (dispatch_time(DISPATCH_TIME_NOW, 0) < settleAt) {
        dispatch_source_set_timer(settleTimer, settleAt, DISPATCH_TIME_FOREVER, 0);
        return;
    }
    pending = false;
    float current = 0;
    if (!watchedDisplay || onlineTarget() != watchedDisplay ||
        DisplayServicesGetBrightness(watchedDisplay, &current) != 0 ||
        !isfinite(current) || current < 0 || current > 1) return;
    if (!multipleValues && equalBrightness(current, lastReported)) return;
    int result = DisplayServicesSetBrightness(watchedDisplay, current);
    if (tracing) fprintf(stderr, "settle display=%x value=%.4f result=%d\n", watchedDisplay, current, result);
}

static void brightnessChanged(CFNotificationCenterRef center, void *observer, CFStringRef name,
                              const void *object, CFDictionaryRef info)
{
    if (!info) return;
    CFTypeRef raw = CFDictionaryGetValue(info, CFSTR("value"));
    float reported;
    if (!raw || CFGetTypeID(raw) != CFNumberGetTypeID() ||
        !CFNumberGetValue(raw, kCFNumberFloatType, &reported) ||
        !isfinite(reported) || reported < 0 || reported > 1) return;
    uint32_t token = (uint32_t)(uintptr_t)observer;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!watchedDisplay || registration != token) return;
        if (tracing) fprintf(stderr, "event display=%x value=%.4f\n", watchedDisplay, reported);
        multipleValues = pending && (multipleValues || !equalBrightness(lastReported, reported));
        lastReported = reported;
        pending = true;
        settleAt = dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_MSEC);
        dispatch_source_set_timer(settleTimer, settleAt, DISPATCH_TIME_FOREVER, 0);
    });
}

static void bindDisplay(bool renew)
{
    CGDirectDisplayID next = onlineTarget();
    if (!renew && watchedDisplay == next) return;
    pending = false;
    if (watchedDisplay) {
        DisplayServicesUnregisterForBrightnessChangeNotifications(watchedDisplay, registration);
        watchedDisplay = kCGNullDirectDisplay;
    }
    uint32_t token = ++registration;
    if (!next) return;
    int result = DisplayServicesRegisterForBrightnessChangeNotifications(next, token, brightnessChanged);
    if (tracing) fprintf(stderr, "bind display=%x result=%d\n", next, result);
    if (result == 0) {
        watchedDisplay = next;
        retryCount = 0;
    } else if (retryCount < 6) {
        int64_t delay = (int64_t)(1U << retryCount++) * 250 * NSEC_PER_MSEC;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), dispatch_get_main_queue(), ^{
            if (registration == token && !watchedDisplay) bindDisplay(true);
        });
    }
}

static void displayReconfigured(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *context)
{
    if (flags & kCGDisplayBeginConfigurationFlag) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        bool renew = display == watchedDisplay &&
            (flags & (kCGDisplayAddFlag | kCGDisplayRemoveFlag | kCGDisplayEnabledFlag | kCGDisplayDisabledFlag));
        retryCount = 0;
        bindDisplay(renew);
    });
}

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc < 2 || argc > 3 ||
            (argc == 3 && strcmp(argv[2], "--trace") && strcmp(argv[2], "--check"))) {
            fprintf(stderr, "usage: %s DISPLAY-UUID [--check|--trace]\n", argv[0]);
            return 2;
        }
        NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:[NSString stringWithUTF8String:argv[1]]];
        if (!uuid) {
            fprintf(stderr, "Invalid display UUID\n");
            return 2;
        }
        targetUUID = CFUUIDCreateFromString(NULL, (__bridge CFStringRef)uuid.UUIDString);
        if (argc == 3 && !strcmp(argv[2], "--check")) {
            printf("%s display=%x\n", uuid.UUIDString.UTF8String, onlineTarget());
            CFRelease(targetUUID);
            return 0;
        }
        tracing = argc == 3;
        settleTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, DISPATCH_TIMER_STRICT, dispatch_get_main_queue());
        dispatch_source_set_event_handler(settleTimer, ^{ settleBrightness(); });
        dispatch_resume(settleTimer);
        if (CGDisplayRegisterReconfigurationCallback(displayReconfigured, NULL) != kCGErrorSuccess) return 1;
        bindDisplay(false);
        CFRunLoopRun();
        return 0;
    }
}
