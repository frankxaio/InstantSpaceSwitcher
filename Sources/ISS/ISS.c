#include "include/ISS.h"
#include "bridged_ops.h"
#include "event_serialize.h"
#include "window_drag.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGEventTypes.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <time.h>
#include <dlfcn.h>
#include <float.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const CGEventField kCGSEventTypeField = (CGEventField)55;
static const CGEventField kCGEventGestureHIDType = (CGEventField)110;
static const CGEventField kCGEventGestureSwipeMotion = (CGEventField)123;
static const CGEventField kCGEventGestureSwipeProgress = (CGEventField)124;
static const CGEventField kCGEventGestureSwipePositionX = (CGEventField)125;
static const CGEventField kCGEventGestureSwipeVelocityX = (CGEventField)129;
static const CGEventField kCGEventGestureSwipeVelocityY = (CGEventField)130;
static const CGEventField kCGEventGesturePhase = (CGEventField)132;
static const CGEventField kCGEventGesturePhaseAlias = (CGEventField)134;
static const CGEventField kCGEventGestureZoomDeltaY = (CGEventField)138;
static const CGEventField kCGEventSourceUnixProcessIDAlias = (CGEventField)169;

// See IOHIDEventType enum in IOHIDFamily
static const uint32_t kIOHIDEventTypeDockSwipe = 23;

typedef uint32_t CGSEventType;
enum {
    kCGSEventScrollWheel = 22,
    kCGSEventZoom = 28,
    kCGSEventGesture = 29,
    kCGSEventDockControl = 30,
    kCGSEventFluidTouchGesture = 31,
};

typedef CF_ENUM(uint8_t, CGSGesturePhase) {
    kCGSGesturePhaseNone = 0,
    kCGSGesturePhaseBegan = 1,
    kCGSGesturePhaseChanged = 2,
    kCGSGesturePhaseEnded = 4,
    kCGSGesturePhaseCancelled = 8,
    kCGSGesturePhaseMayBegin = 128,
};

// Limited subset of motion constants observed in synthetic Dock swipe traces.
typedef CF_ENUM(uint16_t, CGGestureMotion) {
    kCGGestureMotionHorizontal = 1,
};

typedef int32_t CGSConnectionID;
typedef uint64_t CGSSpaceID;

extern CFArrayRef CGSCopyManagedDisplaySpaces(CGSConnectionID connection) __attribute__((weak_import));
extern CFStringRef CGSCopyActiveMenuBarDisplayIdentifier(CGSConnectionID connection) __attribute__((weak_import));
extern CGSConnectionID CGSMainConnectionID(void) __attribute__((weak_import));
extern CGSSpaceID CGSManagedDisplayGetCurrentSpace(CGSConnectionID connection, CFStringRef display) __attribute__((weak_import));
extern CGSSpaceID CGSGetActiveSpace(CGSConnectionID connection) __attribute__((weak_import));
extern CFArrayRef CGSCopySpaces(CGSConnectionID connection, int mask) __attribute__((weak_import));
extern CFArrayRef CGSCopySpacesForWindows(CGSConnectionID connection, int mask, CFArrayRef windowIDs) __attribute__((weak_import));

static CFMachPortRef globalTap = NULL;
static CFRunLoopSourceRef globalSource = NULL;

// Overlay detection state
static bool overlayDetectionEnabled = false;
static uint64_t overlayCacheTime = 0;
static int cachedLayer18Count = 0;
static int cachedLayer20Count = 0;
static const uint64_t kOverlayCacheTTL = 50 * NSEC_PER_MSEC;

// Swipe override state
static bool swipeOverrideEnabled = false;
static bool swipeTracking = false;
static bool swipeFired = false;

// Our macOS 27 swipes re-enter the tap with sourcePid == 0, so count them out instead
static unsigned int syntheticEventsToPassThrough = 0;
static const int64_t kSyntheticEventMarker = 0x4953535357495045LL;

// Gesture speed state
static double gestureSpeed = 2000.0;

static ISSSwitchCallback switchCallback = NULL;
static bool lastSwitchWasSync = false;

// Each display expires independently, even while another display is switching.
typedef struct {
    uint64_t timestamp;
    unsigned int index;
} SpacePrediction;

static CFMutableDictionaryRef predictionsDict = NULL;

// While our own gestures are still being animated, CGS reports an
// intermediate space and the Dock fires space-change notifications for each
// hop. Trusting either during a burst makes us overshoot past the last space,
// which on macOS 27 wedges the Dock (black screen) until it times out. Keep
// predictions authoritative until the Dock has been quiet for this long.
static const uint64_t kPredictionTTL = NSEC_PER_SEC;
static uint64_t lastGestureTime = 0;

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

static bool gestures_in_flight(void) {
    return lastGestureTime && now_ns() - lastGestureTime < kPredictionTTL;
}

static bool get_prediction(const char *displayID, unsigned int *outIndex) {
    if (!displayID || !*displayID || !predictionsDict || !gestures_in_flight()) return false;

    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    CFDataRef data = CFDictionaryGetValue(predictionsDict, key);
    CFRelease(key);
    if (!data) return false;

    SpacePrediction prediction;
    memcpy(&prediction, CFDataGetBytePtr(data), sizeof(prediction));
    if (now_ns() - prediction.timestamp >= kPredictionTTL) return false;
    *outIndex = prediction.index;
    return true;
}

static unsigned int effective_index(const ISSSpaceInfo *info) {
    unsigned int index;
    return get_prediction(info->displayID, &index) && index < info->spaceCount
        ? index : info->currentIndex;
}

static void set_prediction(const char *displayID, unsigned int index) {
    if (!displayID || !*displayID || !predictionsDict) return;

    SpacePrediction prediction = {now_ns(), index};
    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    CFDataRef data = CFDataCreate(NULL, (const UInt8 *)&prediction, sizeof(prediction));
    CFDictionarySetValue(predictionsDict, key, data);
    CFRelease(key);
    CFRelease(data);
}

static void clear_prediction(const char *displayID) {
    if (!displayID || !*displayID || !predictionsDict) return;

    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    if (key) {
        CFDictionaryRemoveValue(predictionsDict, key);
        CFRelease(key);
    }
}

typedef struct {
    ISSSpaceInfo info;
    CGSSpaceID spaceIDs[64];
    int spaceTypes[64];
    unsigned int spaceIDCount;
    CGSSpaceID currentSpaceID;
    int currentSpaceType;
    unsigned int displayCount;
    CFStringRef displayIDRef;
} ISSSpaceSnapshot;

static void release_space_snapshot(ISSSpaceSnapshot *snap) {
    if (snap && snap->displayIDRef) {
        CFRelease(snap->displayIDRef);
        snap->displayIDRef = NULL;
    }
}

static bool extract_space_snapshot_from_display(CFDictionaryRef displayDict,
                                                CGSSpaceID activeSpace,
                                                bool hasActiveSpace,
                                                ISSSpaceSnapshot *outSnap);
static bool load_space_snapshot(ISSSpaceSnapshot *snap, bool useCursorDisplay, const char *explicitDisplayID);
static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay);
static bool iss_perform_switch_gesture(ISSDirection direction, double velocity);
static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction);
static bool move_window_to_space_index(uint32_t windowID, unsigned int targetIndex);
static bool perform_window_move(uint32_t windowID, unsigned int targetIndex, bool follow, bool focusNow);
static void schedule_focus_window(uint32_t windowID, unsigned int targetIndex, CGSSpaceID space);
static void cancel_pending_focus(void);
static void release_carry_elevation(void);
static void release_carry_elevation_unless(uint32_t windowID);
static void destroy_carry_space(void);
static void handle_edge_drag_switch(uint32_t windowID, ISSDirection direction);
static void handle_drag_release_focus(uint32_t windowID);
static bool get_window_layer_and_pid(uint32_t windowID, int *outLayer, pid_t *outPid, bool *outOnscreen);
static bool is_display_active_menubar(CGSConnectionID connection, CFStringRef displayID, unsigned int displayCount);
static void focus_topmost_window_on_space(CGSSpaceID targetSpaceID, CFStringRef displayID, unsigned int displayCount, uint32_t excludeWindowID);

static bool is_synthetic_gesture_event(CGEventRef event, CGSEventType eventType) {
    if (CGEventGetIntegerValueField(event, kCGEventSourceUserData) == kSyntheticEventMarker) {
        return true;
    }
    if (syntheticEventsToPassThrough == 0) {
        return false;
    }
    if (eventType == kCGSEventDockControl) {
        double progress = CGEventGetDoubleValueField(event, kCGEventGestureSwipeProgress);
        double posX = CGEventGetDoubleValueField(event, kCGEventGestureSwipePositionX);
        return fabs(progress) <= 0.00002 && posX == 0.1;
    }
    if (eventType == kCGSEventGesture) {
        return !swipeTracking || CGEventGetIntegerValueField(event, kCGEventGesturePhase) == 0;
    }
    return false;
}

static void dispatch_swipe_switch(void *context) {
    ISSDirection dir = (ISSDirection)(uintptr_t)context;
    iss_switch(dir);
}

static ISSDirection iss_direction_from_gesture_value(double value) {
    // Map the intercepted gesture value to the app's logical direction.
    return value > 0.0 ? ISSDirectionRight : ISSDirectionLeft;
}

static CGEventRef eventTapCallback(CGEventTapProxy proxy, CGEventType type,
                                   CGEventRef event, void *refcon) {
    (void)proxy;
    (void)refcon;

    // Re-enable if the system disabled our tap for being too slow
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (globalTap && swipeOverrideEnabled) CGEventTapEnable(globalTap, true);
        // Anything we posted while disabled never reaches us, so stop waiting for it
        syntheticEventsToPassThrough = 0;
        return event;
    }

    CGSEventType eventType =
        (CGSEventType)CGEventGetIntegerValueField(event, kCGSEventTypeField);

    // Our own events come back within milliseconds; a count left over after the
    // burst would let real trackpad swipes slip past the override
    if (syntheticEventsToPassThrough > 0 && !gestures_in_flight()) {
        syntheticEventsToPassThrough = 0;
    }

    if ((eventType == kCGSEventDockControl || eventType == kCGSEventGesture) &&
        is_synthetic_gesture_event(event, eventType)) {
        if (syntheticEventsToPassThrough > 0) {
            syntheticEventsToPassThrough--;
        }
        return event;
    }

    if (!swipeOverrideEnabled) return event;

    // Pass through synthetic events (non-HID source). Real gesture events
    // from the trackpad have sourcePid == 0 (HID kernel).
    if (eventType == kCGSEventDockControl || eventType == kCGSEventGesture) {
        pid_t sourcePid = (pid_t)CGEventGetIntegerValueField(event, kCGEventSourceUnixProcessID);
        if (sourcePid != 0) return event;
    }

    if (eventType == kCGSEventDockControl) {
        uint32_t hidType =
            (uint32_t)CGEventGetIntegerValueField(event, kCGEventGestureHIDType);
        if (hidType != kIOHIDEventTypeDockSwipe) return event;

        uint16_t motion =
            (uint16_t)CGEventGetIntegerValueField(event, kCGEventGestureSwipeMotion);
        if (motion != kCGGestureMotionHorizontal) return event;

        CGSGesturePhase phase =
            (CGSGesturePhase)CGEventGetIntegerValueField(event, kCGEventGesturePhase);

        switch (phase) {
        case kCGSGesturePhaseBegan:
            if (iss_is_expose_active()) return event;
            swipeTracking = true;
            swipeFired = false;
            return NULL;

        case kCGSGesturePhaseChanged: {
            if (!swipeTracking) return event;
            if (!swipeFired) {
                double progress =
                    CGEventGetDoubleValueField(event, kCGEventGestureSwipeProgress);
                if (progress != 0.0) {
                    ISSDirection dir = iss_direction_from_gesture_value(progress);
                    swipeFired = true;
                    dispatch_async_f(dispatch_get_main_queue(), (void *)(uintptr_t)dir, dispatch_swipe_switch);
                }
            }
            return NULL;
        }

        case kCGSGesturePhaseEnded: {
            if (!swipeTracking) return event;
            if (!swipeFired) {
                double velocity =
                    CGEventGetDoubleValueField(event, kCGEventGestureSwipeVelocityX);
                if (velocity != 0.0) {
                    ISSDirection dir = iss_direction_from_gesture_value(velocity);
                    swipeFired = true;
                    dispatch_async_f(dispatch_get_main_queue(), (void *)(uintptr_t)dir, dispatch_swipe_switch);
                }
            }
            swipeTracking = false;
            swipeFired = false;
            // End the real gesture without switching a second time.
            CGEventSetDoubleValueField(event, kCGEventGestureSwipeProgress, 0.0);
            CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityX, 0.0);
            CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityY, 0.0);
            return event;
        }

        case kCGSGesturePhaseCancelled:
            swipeTracking = false;
            swipeFired = false;
            return NULL;

        default:
            return swipeTracking ? NULL : event;
        }
    }

    // Suppress companion gesture events during active swipe tracking
    if (eventType == kCGSEventGesture && swipeTracking) {
        return NULL;
    }

    return event;
}

static bool cgs_symbols_available(void) {
    return (&CGSMainConnectionID != NULL) &&
           (&CGSGetActiveSpace != NULL) &&
           (&CGSCopyManagedDisplaySpaces != NULL);
}

static bool extract_space_snapshot_from_display(CFDictionaryRef displayDict,
                                                CGSSpaceID activeSpace,
                                                bool hasActiveSpace,
                                                ISSSpaceSnapshot *outSnap) {
    if (!displayDict || !outSnap) {
        return false;
    }

    memset(outSnap->info.displayID, 0, sizeof(outSnap->info.displayID));
    outSnap->spaceIDCount = 0;
    outSnap->currentSpaceID = 0;
    outSnap->currentSpaceType = 0;
    outSnap->displayIDRef = NULL;

    CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
    if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID()) {
        CFStringGetCString(identifier, outSnap->info.displayID, sizeof(outSnap->info.displayID), kCFStringEncodingUTF8);
        outSnap->displayIDRef = (CFStringRef)CFRetain(identifier);
    }

    const void *spacesValue = CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
    if (!spacesValue || CFGetTypeID(spacesValue) != CFArrayGetTypeID()) {
        release_space_snapshot(outSnap);
        return false;
    }

    CGSSpaceID displayActiveSpace = 0;
    const void *currentSpaceValue = CFDictionaryGetValue(displayDict, CFSTR("Current Space"));
    if (currentSpaceValue && CFGetTypeID(currentSpaceValue) == CFDictionaryGetTypeID()) {
        CFDictionaryRef currentSpaceDict = (CFDictionaryRef)currentSpaceValue;
        CFNumberRef currentSpaceID = (CFNumberRef)CFDictionaryGetValue(currentSpaceDict, CFSTR("id64"));
        if (currentSpaceID && CFGetTypeID(currentSpaceID) == CFNumberGetTypeID()) {
            CFNumberGetValue(currentSpaceID, kCFNumberSInt64Type, &displayActiveSpace);
        }
    }

    CGSSpaceID targetActiveSpace = displayActiveSpace != 0 ? displayActiveSpace : activeSpace;
    bool hasTargetActiveSpace = displayActiveSpace != 0 || hasActiveSpace;

    CFArrayRef spaces = (CFArrayRef)spacesValue;
    const CFIndex spaceCount = CFArrayGetCount(spaces);

    unsigned int totalSpaces = 0;
    unsigned int activeIndex = 0;
    bool foundActive = false;

    for (CFIndex i = 0; i < spaceCount; i++) {
        const void *spaceValue = CFArrayGetValueAtIndex(spaces, i);
        if (!spaceValue || CFGetTypeID(spaceValue) != CFDictionaryGetTypeID()) {
            continue;
        }

        CFDictionaryRef spaceDict = (CFDictionaryRef)spaceValue;
        CFNumberRef idNumber = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
        if (!idNumber || CFGetTypeID(idNumber) != CFNumberGetTypeID()) {
            continue;
        }

        CGSSpaceID candidate = 0;
        if (CFNumberGetValue(idNumber, kCFNumberSInt64Type, &candidate)) {
            int spaceType = 0;
            CFNumberRef typeNum = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("type"));
            if (typeNum && CFGetTypeID(typeNum) == CFNumberGetTypeID()) {
                CFNumberGetValue(typeNum, kCFNumberIntType, &spaceType);
            }
            if (outSnap->spaceIDCount < 64) {
                outSnap->spaceIDs[outSnap->spaceIDCount] = candidate;
                outSnap->spaceTypes[outSnap->spaceIDCount] = spaceType;
                outSnap->spaceIDCount++;
            }
            if (!foundActive && hasTargetActiveSpace && candidate == targetActiveSpace) {
                activeIndex = totalSpaces;
                outSnap->currentSpaceID = candidate;
                outSnap->currentSpaceType = spaceType;
                foundActive = true;
            }
            totalSpaces++;
        }
    }

    if (totalSpaces == 0 || (hasTargetActiveSpace && !foundActive)) {
        release_space_snapshot(outSnap);
        return false;
    }

    outSnap->info.spaceCount = totalSpaces;
    outSnap->info.currentIndex = foundActive ? activeIndex : 0;
    return true;
}

static bool load_space_snapshot(ISSSpaceSnapshot *snap, bool useCursorDisplay, const char *explicitDisplayID) {
    if (!snap) {
        return false;
    }
    memset(snap, 0, sizeof(*snap));

    if (!cgs_symbols_available()) {
        fprintf(stderr, "ISS: required CGS symbols missing\n");
        return false;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        fprintf(stderr, "ISS: CGSMainConnectionID returned 0\n");
        return false;
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection);
    if (!displays) {
        return false;
    }

    const CFIndex displayCount = CFArrayGetCount(displays);
    snap->displayCount = (unsigned int)(displayCount > 0 ? displayCount : 0);
    CFDictionaryRef targetDisplay = NULL;
    CFDictionaryRef fallbackDisplay = NULL;
    CFStringRef activeDisplayIdentifier = NULL;

    if (displayCount == 1 && !explicitDisplayID) {
        const void *displayValue = CFArrayGetValueAtIndex(displays, 0);
        if (displayValue && CFGetTypeID(displayValue) == CFDictionaryGetTypeID()) {
            targetDisplay = (CFDictionaryRef)displayValue;
        }
    } else {
        if (explicitDisplayID && *explicitDisplayID) {
            activeDisplayIdentifier = CFStringCreateWithCString(NULL, explicitDisplayID, kCFStringEncodingUTF8);
        } else if (useCursorDisplay) {
            CGEventRef tempEvent = CGEventCreate(NULL);
            if (tempEvent) {
                CGPoint cursorLocation = CGEventGetLocation(tempEvent);
                CFRelease(tempEvent);

                CGDirectDisplayID cursorDisplay = 0;
                uint32_t cursorDisplayCount = 0;

                if (CGGetDisplaysWithPoint(cursorLocation, 1, &cursorDisplay, &cursorDisplayCount) == kCGErrorSuccess && cursorDisplayCount > 0) {
                    CFUUIDRef displayUUID = CGDisplayCreateUUIDFromDisplayID(cursorDisplay);
                    if (displayUUID) {
                        activeDisplayIdentifier = CFUUIDCreateString(NULL, displayUUID);
                        CFRelease(displayUUID);
                    }
                }
            }
        } else if (&CGSCopyActiveMenuBarDisplayIdentifier != NULL) {
            activeDisplayIdentifier = CGSCopyActiveMenuBarDisplayIdentifier(connection);
        }

        for (CFIndex i = 0; i < displayCount; i++) {
            const void *displayValue = CFArrayGetValueAtIndex(displays, i);
            if (!displayValue || CFGetTypeID(displayValue) != CFDictionaryGetTypeID()) {
                continue;
            }

            CFDictionaryRef displayDict = (CFDictionaryRef)displayValue;
            if (!fallbackDisplay) {
                fallbackDisplay = displayDict;
            }
            if (!activeDisplayIdentifier || targetDisplay) {
                continue;
            }

            CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
            if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID() && CFEqual(identifier, activeDisplayIdentifier)) {
                targetDisplay = displayDict;
            }
        }

        if (!targetDisplay) {
            targetDisplay = fallbackDisplay;
        }
    }

    bool success = false;
    if (targetDisplay) {
        CGSSpaceID activeSpace = 0;
        bool hasActiveSpace = false;
        const void *currentSpaceValue = CFDictionaryGetValue(targetDisplay, CFSTR("Current Space"));
        if (currentSpaceValue && CFGetTypeID(currentSpaceValue) == CFDictionaryGetTypeID()) {
            CFNumberRef currentSpaceID = (CFNumberRef)CFDictionaryGetValue((CFDictionaryRef)currentSpaceValue, CFSTR("id64"));
            if (currentSpaceID && CFGetTypeID(currentSpaceID) == CFNumberGetTypeID() &&
                CFNumberGetValue(currentSpaceID, kCFNumberSInt64Type, &activeSpace) && activeSpace != 0) {
                hasActiveSpace = true;
            }
        }
        if (!hasActiveSpace) {
            activeSpace = CGSGetActiveSpace(connection);
            if (activeSpace != 0) {
                hasActiveSpace = true;
            } else {
                fprintf(stderr, "ISS: CGSGetActiveSpace returned 0\n");
                if (activeDisplayIdentifier) CFRelease(activeDisplayIdentifier);
                CFRelease(displays);
                return false;
            }
        }
        success = extract_space_snapshot_from_display(targetDisplay, activeSpace, hasActiveSpace, snap);
    }

    if (activeDisplayIdentifier) {
        CFRelease(activeDisplayIdentifier);
    }
    CFRelease(displays);
    return success;
}

static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay) {
    ISSSpaceSnapshot snap;
    if (!load_space_snapshot(&snap, useCursorDisplay, NULL)) {
        return false;
    }
    if (info) {
        *info = snap.info;
    }
    release_space_snapshot(&snap);
    return true;
}

static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction) {
    if (!info) {
        return false;
    }
    if (info->spaceCount == 0) {
        return true;
    }

    unsigned int current = effective_index(info);

    if (direction == ISSDirectionLeft) {
        return current == 0;
    }

    return current + 1 >= info->spaceCount;
}

bool iss_can_move(ISSSpaceInfo info, ISSDirection direction) {
    return !iss_should_block_switch(&info, direction);
}

// The fling on the ended phase is what commits the switch on macOS 27. The payload
// field is 16.16 fixed point (max ~32767). The "Instant" setting (>= 2000) keeps the
// original 9999 fling; slower settings pass their velocity through so the Dock
// animates the slide at that speed.
static const double kInstantFlingVelocity = 9999.0;
static const double kInstantSpeedThreshold = 2000.0;

static double iss_fling_velocity(double velocity) {
    return velocity >= kInstantSpeedThreshold ? kInstantFlingVelocity : velocity;
}

// Cached natural scrolling preference; -1 means re-read it
static int naturalScrolling = -1;

// Posted by System Settings when the natural scrolling checkbox is toggled
static void natural_scrolling_changed(CFNotificationCenterRef center, void *observer,
                                      CFNotificationName name, const void *object,
                                      CFDictionaryRef userInfo) {
    (void)center;
    (void)observer;
    (void)name;
    (void)object;
    (void)userInfo;
    CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
    naturalScrolling = -1;
}

// On macOS 27 right is negative, and the Dock reads the posted sign through the
// natural scrolling preference, so it flips again with natural scrolling off.
double iss_swipe_progress(ISSDirection direction, bool natural) {
    const double progress = direction == ISSDirectionRight ? -0.000016 : 0.000016;
    return natural ? progress : -progress;
}

static bool uses_natural_scrolling(void) {
    if (naturalScrolling < 0) {
        Boolean valid = false;
        Boolean natural = CFPreferencesGetAppBooleanValue(CFSTR("com.apple.swipescrolldirection"),
                                                          kCFPreferencesAnyApplication, &valid);
        naturalScrolling = (!valid || natural) ? 1 : 0;
    }
    return naturalScrolling != 0;
}

static bool iss_post_dock_swipe(CGSGesturePhase phase, double progress, double velocity) {
    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) {
        return false;
    }
    uint64_t ts = mach_absolute_time();
    double velX = (phase == kCGSGesturePhaseEnded) ? velocity : 0.0;
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);
    // Near-zero progress (the smallest non-zero 16.16 value) leaves nothing to animate.
    // Full progress switches too, but the previous space flashes before it lands.
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, progress);
    // Fields a real trackpad swipe carries (from FasterSwiper's traces).
    CGEventSetIntegerValueField(ev, kCGEventGesturePhaseAlias, phase);
    CGEventSetDoubleValueField(ev, kCGEventGestureZoomDeltaY, 3.0);
    CGEventSetDoubleValueField(ev, kCGEventSourceUnixProcessIDAlias, (double)ts);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipePositionX, 0.1);
    // Match FasterSwiper: only the Ended event carries velocity.
    if (phase == kCGSGesturePhaseEnded) {
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, velocity);
    }

    ISSDockSwipeParams params = {
        .phase = phase,
        .motion = kCGGestureMotionHorizontal,
        .progress = progress,
        .pos_x = 0.1,
        .pos_y = 0.0,
        .vel_x = velX,
        .vel_y = 0.0,
        .swipe_mask = 0,
        .timestamp = ts,
    };
    CGEventRef augmented = iss_augment_dock_swipe_event_with_params(ev, &params);
    CFRelease(ev);
    if (!augmented) {
        return false;
    }

    // The Dock ignores a DockControl event without a companion gesture event
    CGEventRef companion = CGEventCreate(NULL);
    if (!companion) {
        CFRelease(augmented);
        return false;
    }
    CGEventSetIntegerValueField(companion, kCGSEventTypeField, kCGSEventGesture);

    if (globalTap && swipeOverrideEnabled) {
        syntheticEventsToPassThrough += 2;
    }
    CGEventSetIntegerValueField(augmented, kCGEventSourceUserData, kSyntheticEventMarker);
    CGEventSetIntegerValueField(companion, kCGEventSourceUserData, kSyntheticEventMarker);
    CGEventPost(kCGSessionEventTap, augmented);
    CGEventPost(kCGSessionEventTap, companion);
    CFRelease(augmented);
    CFRelease(companion);
    return true;
}

static bool iss_perform_switch_gesture(ISSDirection direction, double velocity) {
    // Send three gesture events--began, changed, and ended
    // If we only send two then mission control doesn't work.
    lastGestureTime = now_ns();
    double progress = iss_swipe_progress(direction, uses_natural_scrolling());
    double fling = iss_fling_velocity(velocity);
    return iss_post_dock_swipe(kCGSGesturePhaseBegan, progress, 0)
        && iss_post_dock_swipe(kCGSGesturePhaseChanged, progress, 0)
        && iss_post_dock_swipe(kCGSGesturePhaseEnded, progress, progress > 0 ? fling : -fling);
}

/** @brief Walks a CGWindowListCopyWindowInfo result
 *
 * Used for trying to determine if Exposé or Mission Control is active.
 *
 * @param windowList The window list to scan
 * @param outLayer18Count The count of layer-18 windows
 * @param outLayer20Count The count of layer-20 windows
 */
static void scan_dock_window_list(CFArrayRef windowList,
                                  int *outLayer18Count,
                                  int *outLayer20Count) {
    *outLayer18Count = 0;
    *outLayer20Count = 0;
    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(info, CFSTR("kCGWindowOwnerName"));
        if (!owner || !CFEqual(owner, CFSTR("Dock"))) continue;
        int layer = 0;
        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(info, CFSTR("kCGWindowLayer"));
        if (layerNum) {
            CFNumberGetValue(layerNum, kCFNumberIntType, &layer);
        }
        if (layer == 18) {
            (*outLayer18Count)++;
            continue;
        }
        if (layer == 20) {
            (*outLayer20Count)++;
        }
    }
}

// Testable helpers
bool iss_is_expose_detected_in_window_list(CFArrayRef windowList) {
    int layer18Count = 0;
    int layer20Count = 0;
    scan_dock_window_list(windowList, &layer18Count, &layer20Count);
    // App Exposé: layer-18 present, at least one layer-20, AND count(layer=20) <= count(layer=18)
    return layer18Count > 0 && layer20Count > 0 && layer20Count <= layer18Count;
}

bool iss_is_mission_control_detected_in_window_list(CFArrayRef windowList) {
    int layer18Count = 0;
    int layer20Count = 0;
    scan_dock_window_list(windowList, &layer18Count, &layer20Count);
    // Mission Control: layer-18 present AND count(layer=20) > count(layer=18)
    return layer18Count > 0 && layer20Count > layer18Count;
}

static bool get_dock_overlay_counts(int *outLayer18, int *outLayer20) {
    if (!overlayDetectionEnabled) return false;
    if (overlayCacheTime && now_ns() - overlayCacheTime < kOverlayCacheTTL) {
        *outLayer18 = cachedLayer18Count;
        *outLayer20 = cachedLayer20Count;
        return true;
    }
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    scan_dock_window_list(windowList, &cachedLayer18Count, &cachedLayer20Count);
    overlayCacheTime = now_ns();
    CFRelease(windowList);
    *outLayer18 = cachedLayer18Count;
    *outLayer20 = cachedLayer20Count;
    return true;
}

/// Returns true when App Exposé is active (1-2 layer-20 windows)
/// This heuristic is empirical and may not work in all cases.
bool iss_is_expose_active(void) {
    int layer18Count = 0;
    int layer20Count = 0;
    if (!get_dock_overlay_counts(&layer18Count, &layer20Count)) return false;
    return layer18Count > 0 && layer20Count > 0 && layer20Count <= layer18Count;
}

/// Returns true when Mission Control is active (3+ layer-20 windows)
/// This heuristic is empirical and may not work in all cases.
bool iss_is_mission_control_active(void) {
    int layer18Count = 0;
    int layer20Count = 0;
    if (!get_dock_overlay_counts(&layer18Count, &layer20Count)) return false;
    return layer18Count > 0 && layer20Count > layer18Count;
}

void iss_set_overlay_detection_enabled(bool enabled) {
    overlayDetectionEnabled = enabled;
    overlayCacheTime = 0;
}

bool iss_init(void) {
    if (globalTap) {
        return true;
    }

    if (!predictionsDict) {
        predictionsDict = CFDictionaryCreateMutable(NULL, 0, &kCFCopyStringDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }

    CGEventMask mask = (1ULL << kCGSEventGesture) | (1ULL << kCGSEventDockControl);
    globalTap = CGEventTapCreate(
        kCGSessionEventTap,
        kCGHeadInsertEventTap,
        kCGEventTapOptionDefault,
        mask,
        eventTapCallback,
        NULL
    );

    if (!globalTap) {
        return false;
    }

    globalSource = CFMachPortCreateRunLoopSource(NULL, globalTap, 0);
    if (!globalSource) {
        CFRelease(globalTap);
        globalTap = NULL;
        return false;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), globalSource, kCFRunLoopCommonModes);
    CGEventTapEnable(globalTap, swipeOverrideEnabled);

    if (iss_bridged_available()) {
        iss_drag_tracker_start(handle_edge_drag_switch, handle_drag_release_focus);
        if (iss_bridged_carry_space_available()) {
            iss_bridged_carry_space_cleanup_orphaned();
        }
    }

    naturalScrolling = -1;
    CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(),
                                    &naturalScrolling, natural_scrolling_changed,
                                    CFSTR("SwipeScrollDirectionDidChangeNotification"),
                                    NULL, CFNotificationSuspensionBehaviorDeliverImmediately);

    return true;
}

void iss_destroy(void) {
    iss_cancel_window_transfer();
    cancel_pending_focus();
    destroy_carry_space();
    iss_drag_tracker_stop();
    syntheticEventsToPassThrough = 0;
    overlayCacheTime = 0;
    if (predictionsDict) {
        CFRelease(predictionsDict);
        predictionsDict = NULL;
    }
    if (globalTap) {
        CFNotificationCenterRemoveObserver(CFNotificationCenterGetDistributedCenter(),
                                           &naturalScrolling,
                                           CFSTR("SwipeScrollDirectionDidChangeNotification"),
                                           NULL);
        CGEventTapEnable(globalTap, false);
        if (globalSource) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), globalSource, kCFRunLoopCommonModes);
            CFRelease(globalSource);
            globalSource = NULL;
        }
        CFRelease(globalTap);
        globalTap = NULL;
    }
}

bool iss_get_space_info(ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    return load_space_info_for_display(info, true);
}

bool iss_get_menubar_space_info(ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    return load_space_info_for_display(info, false);
}

bool iss_get_space_info_for_display(const char *displayID, ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }
    ISSSpaceSnapshot snap;
    if (!load_space_snapshot(&snap, true, displayID)) {
        return false;
    }
    *info = snap.info;
    release_space_snapshot(&snap);
    return true;
}

bool iss_last_switch_was_sync(void) {
    return lastSwitchWasSync;
}

static bool switch_to_target_with_snapshot(const ISSSpaceInfo *info,
                                           const ISSSpaceSnapshot *snap,
                                           unsigned int currentIndex,
                                           unsigned int targetIndex,
                                           bool allowCarry,
                                           bool restoreFocus) {
    lastSwitchWasSync = false;
    if (targetIndex >= info->spaceCount) return false;
    if (currentIndex == targetIndex) return true;
    iss_cancel_window_transfer();
    cancel_pending_focus();

    uint32_t carriedWindow = allowCarry ? iss_drag_get_carried_window() : 0;
    release_carry_elevation_unless(carriedWindow);
    if (carriedWindow != 0 &&
        ((gestureSpeed >= kInstantSpeedThreshold && iss_bridged_space_switch_available()) ||
         iss_bridged_pin_available()) &&
        perform_window_move(carriedWindow, targetIndex, true, false)) {
        iss_drag_mark_window_moved(carriedWindow);
        return true;
    }
    release_carry_elevation();

    if (carriedWindow == 0 &&
        snap != NULL &&
        snap->displayIDRef != NULL &&
        targetIndex < snap->spaceIDCount &&
        gestureSpeed >= kInstantSpeedThreshold &&
        iss_bridged_space_switch_available() &&
        !gestures_in_flight() &&
        !iss_is_mission_control_active() &&
        !iss_is_expose_active() &&
        snap->currentSpaceType == 0 &&
        snap->spaceTypes[targetIndex] == 0 &&
        snap->spaceIDs[targetIndex] != 0) {
        if (iss_bridged_activate_space(snap->currentSpaceID,
                                       snap->displayIDRef,
                                       snap->spaceIDs[targetIndex],
                                       snap->spaceIDs,
                                       snap->spaceIDCount)) {
            clear_prediction(info->displayID);
            lastSwitchWasSync = true;
            if (switchCallback) { switchCallback(targetIndex); }
            if (restoreFocus &&
                is_display_active_menubar(CGSMainConnectionID(), snap->displayIDRef, snap->displayCount)) {
                focus_topmost_window_on_space(snap->spaceIDs[targetIndex],
                                              snap->displayIDRef,
                                              snap->displayCount,
                                              0);
            }
            return true;
        }
    }

    bool didMoveCarried = false;
    if (carriedWindow != 0) {
        didMoveCarried = move_window_to_space_index(carriedWindow, targetIndex);
    }

    ISSDirection direction = currentIndex < targetIndex ? ISSDirectionRight : ISSDirectionLeft;
    unsigned int steps = direction == ISSDirectionRight ? (targetIndex - currentIndex) : (currentIndex - targetIndex);

    // Multiply velocity by number of steps for faster multi-space switching
    double velocity = gestureSpeed * steps;

    for (unsigned int i = 0; i < steps; i++) {
        if (!iss_perform_switch_gesture(direction, velocity)) {
            if (i > 0) {
                set_prediction(info->displayID, direction == ISSDirectionRight ? currentIndex + i : currentIndex - i);
            }
            return false;
        }
    }

    lastSwitchWasSync = false;
    set_prediction(info->displayID, targetIndex);
    if (didMoveCarried) {
        iss_drag_mark_window_moved(carriedWindow);
    }
    if (switchCallback) { switchCallback(targetIndex); }
    return true;
}

static bool switch_to_target(const ISSSpaceInfo *info, unsigned int currentIndex,
                             unsigned int targetIndex, bool allowCarry) {
    return switch_to_target_with_snapshot(info, NULL, currentIndex, targetIndex, allowCarry, true);
}

bool iss_switch(ISSDirection direction) {
    ISSSpaceSnapshot snap;
    if (!load_space_snapshot(&snap, true, NULL)) {
        lastSwitchWasSync = false;
        return iss_perform_switch_gesture(direction, gestureSpeed);
    }
    unsigned int current = effective_index(&snap.info);
    if (direction == ISSDirectionLeft && current == 0) {
        release_space_snapshot(&snap);
        return false;
    }
    unsigned int target = direction == ISSDirectionLeft ? current - 1 : current + 1;
    bool ok = switch_to_target_with_snapshot(&snap.info, &snap, current, target, true, true);
    release_space_snapshot(&snap);
    return ok;
}

bool iss_switch_to_index(unsigned int targetIndex) {
    ISSSpaceSnapshot snap;
    if (!load_space_snapshot(&snap, true, NULL)) return false;
    bool ok = switch_to_target_with_snapshot(&snap.info, &snap, effective_index(&snap.info), targetIndex, true, true);
    release_space_snapshot(&snap);
    return ok;
}

bool iss_switch_to_index_without_focus(unsigned int targetIndex) {
    ISSSpaceSnapshot snap;
    if (!load_space_snapshot(&snap, true, NULL)) return false;
    bool ok = switch_to_target_with_snapshot(&snap.info, &snap, effective_index(&snap.info), targetIndex, true, false);
    release_space_snapshot(&snap);
    return ok;
}

void iss_set_swipe_override(bool enabled) {
    swipeOverrideEnabled = enabled;
    if (!enabled) {
        swipeTracking = false;
        swipeFired = false;
        syntheticEventsToPassThrough = 0;
    }
    if (globalTap) {
        CGEventTapEnable(globalTap, enabled);
    }
}

void iss_set_gesture_speed(double speed) {
    gestureSpeed = speed;
}

void iss_reset_predictions(void) {
    // Space-change notifications fire for every intermediate hop of our own
    // gestures; ignore them until the burst has settled.
    if (gestures_in_flight()) return;
    if (predictionsDict) {
        CFDictionaryRemoveAllValues(predictionsDict);
    }
}

void iss_set_switch_callback(ISSSwitchCallback callback) {
    switchCallback = callback;
}

CFArrayRef iss_copy_app_windows(pid_t pid, bool visibleOnly) {
    if (pid <= 0) return NULL;
    CGWindowListOption scope = visibleOnly ? kCGWindowListOptionOnScreenOnly : kCGWindowListOptionAll;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        scope | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!windowList) {
        return NULL;
    }

    CFMutableArrayRef windowIDs = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    CFIndex winCount = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < winCount; i++) {
        CFDictionaryRef winDict = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        if (!winDict || CFGetTypeID(winDict) != CFDictionaryGetTypeID()) continue;

        CFNumberRef ownerPidNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowOwnerPID);
        int ownerPid = 0;
        if (!ownerPidNum || !CFNumberGetValue(ownerPidNum, kCFNumberIntType, &ownerPid) || ownerPid != (int)pid) {
            continue;
        }

        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowLayer);
        int layer = -1;
        if (!layerNum || !CFNumberGetValue(layerNum, kCFNumberIntType, &layer) || layer != 0) {
            continue;
        }

        CFNumberRef alphaNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowAlpha);
        if (alphaNum && CFGetTypeID(alphaNum) == CFNumberGetTypeID()) {
            double alpha = 1.0;
            if (CFNumberGetValue(alphaNum, kCFNumberDoubleType, &alpha) && alpha <= 0.0) {
                continue;
            }
        }

        CFDictionaryRef boundsDict = (CFDictionaryRef)CFDictionaryGetValue(winDict, kCGWindowBounds);
        if (boundsDict && CFGetTypeID(boundsDict) == CFDictionaryGetTypeID()) {
            CGRect bounds = CGRectZero;
            if (CGRectMakeWithDictionaryRepresentation(boundsDict, &bounds)) {
                if (bounds.size.width < 10.0 || bounds.size.height < 10.0) {
                    continue;
                }
            }
        }

        CFNumberRef winNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowNumber);
        if (winNum && CFGetTypeID(winNum) == CFNumberGetTypeID()) {
            CFArrayAppendValue(windowIDs, winNum);
        }
    }
    CFRelease(windowList);

    if (CFArrayGetCount(windowIDs) == 0) {
        CFRelease(windowIDs);
        return NULL;
    }

    return windowIDs;
}

static bool contains_space(CFArrayRef spaces, CGSSpaceID spaceID) {
    if (!spaces || !spaceID) return false;
    for (CFIndex i = 0; i < CFArrayGetCount(spaces); i++) {
        CFNumberRef number = CFArrayGetValueAtIndex(spaces, i);
        CGSSpaceID candidate;
        if (CFGetTypeID(number) == CFNumberGetTypeID() &&
            CFNumberGetValue(number, kCFNumberSInt64Type, &candidate) && candidate == spaceID) {
            return true;
        }
    }
    return false;
}

bool iss_find_space_index_for_windows(CFArrayRef windows, unsigned int *outIndex) {
    if (!windows || !cgs_symbols_available() || &CGSCopySpacesForWindows == NULL) {
        return false;
    }
    CGSConnectionID connection = CGSMainConnectionID();
    if (!connection) return false;

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection);
    if (!displays) {
        return false;
    }

    CFStringRef activeDisplayIdentifier = NULL;
    CFDictionaryRef targetDisplay = NULL;
    CFDictionaryRef fallbackDisplay = NULL;
    CFIndex displayCount = CFArrayGetCount(displays);

    if (displayCount == 1) {
        const void *displayValue = CFArrayGetValueAtIndex(displays, 0);
        if (displayValue && CFGetTypeID(displayValue) == CFDictionaryGetTypeID()) {
            targetDisplay = (CFDictionaryRef)displayValue;
        }
    } else {
        // Resolve the display where the cursor currently is (matching iss_switch_to_index)
        CGEventRef tempEvent = CGEventCreate(NULL);
        if (tempEvent) {
            CGPoint cursorLocation = CGEventGetLocation(tempEvent);
            CFRelease(tempEvent);

            CGDirectDisplayID cursorDisplay = 0;
            uint32_t cursorDisplayCount = 0;
            if (CGGetDisplaysWithPoint(cursorLocation, 1, &cursorDisplay, &cursorDisplayCount) == kCGErrorSuccess && cursorDisplayCount > 0) {
                CFUUIDRef displayUUID = CGDisplayCreateUUIDFromDisplayID(cursorDisplay);
                if (displayUUID) {
                    activeDisplayIdentifier = CFUUIDCreateString(NULL, displayUUID);
                    CFRelease(displayUUID);
                }
            }
        }

        for (CFIndex i = 0; i < displayCount; i++) {
            CFDictionaryRef displayDict = (CFDictionaryRef)CFArrayGetValueAtIndex(displays, i);
            if (!displayDict || CFGetTypeID(displayDict) != CFDictionaryGetTypeID()) continue;
            if (!fallbackDisplay) fallbackDisplay = displayDict;
            if (!activeDisplayIdentifier || targetDisplay) continue;
            CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
            if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID() && CFEqual(identifier, activeDisplayIdentifier)) {
                targetDisplay = displayDict;
            }
        }
        if (!targetDisplay) targetDisplay = fallbackDisplay;
    }

    bool foundTarget = false;
    if (targetDisplay) {
        CGSSpaceID currentSpaceID = 0;
        const void *currentSpaceVal = CFDictionaryGetValue(targetDisplay, CFSTR("Current Space"));
        if (currentSpaceVal && CFGetTypeID(currentSpaceVal) == CFDictionaryGetTypeID()) {
            CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue((CFDictionaryRef)currentSpaceVal, CFSTR("id64"));
            if (idNum && CFGetTypeID(idNum) == CFNumberGetTypeID()) {
                CFNumberGetValue(idNum, kCFNumberSInt64Type, &currentSpaceID);
            }
        }
        if (currentSpaceID == 0) {
            currentSpaceID = CGSGetActiveSpace(connection);
        }

        // If a gesture is currently in flight, trust the predicted space on this display
        // rather than stale intermediate CGS state.
        char displayKey[128] = {0};
        CFStringRef displayIDStr = (CFStringRef)CFDictionaryGetValue(targetDisplay, CFSTR("Display Identifier"));
        if (displayIDStr && CFGetTypeID(displayIDStr) == CFStringGetTypeID()) {
            CFStringGetCString(displayIDStr, displayKey, sizeof(displayKey), kCFStringEncodingUTF8);
        }
        unsigned int predictedIndex = 0;
        if (displayKey[0] != '\0' && get_prediction(displayKey, &predictedIndex)) {
            const void *spacesValPred = CFDictionaryGetValue(targetDisplay, CFSTR("Spaces"));
            if (spacesValPred && CFGetTypeID(spacesValPred) == CFArrayGetTypeID()) {
                CFArrayRef predSpaces = (CFArrayRef)spacesValPred;
                CFIndex predCount = CFArrayGetCount(predSpaces);
                unsigned int idx = 0;
                for (CFIndex i = 0; i < predCount; i++) {
                    CFDictionaryRef spaceDict = (CFDictionaryRef)CFArrayGetValueAtIndex(predSpaces, i);
                    if (!spaceDict || CFGetTypeID(spaceDict) != CFDictionaryGetTypeID()) continue;
                    CFNumberRef idNumber = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
                    CGSSpaceID candidate = 0;
                    if (idNumber && CFGetTypeID(idNumber) == CFNumberGetTypeID() &&
                        CFNumberGetValue(idNumber, kCFNumberSInt64Type, &candidate)) {
                        if (idx == predictedIndex) {
                            currentSpaceID = candidate;
                            break;
                        }
                        idx++;
                    }
                }
            }
        }

        // Visible windows may be on another display. Verify membership in
        // this display's effective Space, even for the fast path.
        CFArrayRef winSpaces = CGSCopySpacesForWindows(connection, 0x7, windows);
        bool onCurrent = contains_space(winSpaces, currentSpaceID);
        if (!outIndex) {
            foundTarget = onCurrent;
        } else if (winSpaces && !onCurrent) {
            CFIndex winSpaceCount = CFArrayGetCount(winSpaces);
            const void *spacesVal = CFDictionaryGetValue(targetDisplay, CFSTR("Spaces"));
            if (spacesVal && CFGetTypeID(spacesVal) == CFArrayGetTypeID()) {
                CFArrayRef spaces = (CFArrayRef)spacesVal;
                CFIndex spaceCount = CFArrayGetCount(spaces);
                // Preserve window-space priority order from CGSCopySpacesForWindows
                for (CFIndex j = 0; j < winSpaceCount && !foundTarget; j++) {
                    CFNumberRef spNum = (CFNumberRef)CFArrayGetValueAtIndex(winSpaces, j);
                    CGSSpaceID wantedID = 0;
                    if (!spNum || CFGetTypeID(spNum) != CFNumberGetTypeID() ||
                        !CFNumberGetValue(spNum, kCFNumberSInt64Type, &wantedID)) {
                        continue;
                    }
                    unsigned int idx = 0;
                    for (CFIndex i = 0; i < spaceCount; i++) {
                        CFDictionaryRef spaceDict = (CFDictionaryRef)CFArrayGetValueAtIndex(spaces, i);
                        if (!spaceDict || CFGetTypeID(spaceDict) != CFDictionaryGetTypeID()) continue;
                        CFNumberRef idNumber = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
                        if (!idNumber || CFGetTypeID(idNumber) != CFNumberGetTypeID()) continue;
                        CGSSpaceID candidate = 0;
                        if (CFNumberGetValue(idNumber, kCFNumberSInt64Type, &candidate)) {
                            if (candidate == wantedID) {
                                *outIndex = idx;
                                foundTarget = true;
                                break;
                            }
                            idx++;
                        }
                    }
                }
            }
        }
        if (winSpaces) CFRelease(winSpaces);
    }

    if (activeDisplayIdentifier) CFRelease(activeDisplayIdentifier);
    CFRelease(displays);
    return foundTarget;
}

typedef AXError (*AXGetWindowFn)(AXUIElementRef element, uint32_t *outWindowID);

static AXGetWindowFn resolve_ax_get_window(void) {
    static AXGetWindowFn fn = NULL;
    static bool resolved = false;
    if (!resolved) {
        fn = (AXGetWindowFn)dlsym(RTLD_DEFAULT, "_AXUIElementGetWindow");
        resolved = true;
    }
    return fn;
}

uint32_t iss_focused_window_id(void) {
    AXGetWindowFn getWindow = resolve_ax_get_window();
    uint32_t windowID = 0;
    pid_t focusedPid = 0;

    AXUIElementRef systemWide = AXUIElementCreateSystemWide();
    if (systemWide) {
        AXUIElementSetMessagingTimeout(systemWide, 0.25f);
        AXUIElementRef focusedApp = NULL;
        if (AXUIElementCopyAttributeValue(systemWide, kAXFocusedApplicationAttribute,
                                          (CFTypeRef *)&focusedApp) == kAXErrorSuccess &&
            focusedApp) {
            AXUIElementSetMessagingTimeout(focusedApp, 0.25f);
            AXUIElementGetPid(focusedApp, &focusedPid);

            if (getWindow) {
                AXUIElementRef focusedWin = NULL;
                if (AXUIElementCopyAttributeValue(focusedApp, kAXFocusedWindowAttribute,
                                                  (CFTypeRef *)&focusedWin) != kAXErrorSuccess ||
                    !focusedWin) {
                    AXUIElementCopyAttributeValue(focusedApp, kAXMainWindowAttribute,
                                                  (CFTypeRef *)&focusedWin);
                }
                if (focusedWin) {
                    getWindow(focusedWin, &windowID);
                    CFRelease(focusedWin);
                }
            }
            CFRelease(focusedApp);
        }
        CFRelease(systemWide);
    }

    if (windowID != 0) {
        bool onscreen = false;
        if (!get_window_layer_and_pid(windowID, NULL, NULL, &onscreen) || !onscreen) {
            windowID = 0;
        }
    }

    if (windowID != 0 || focusedPid <= 0) {
        return windowID;
    }

    // Fallback: topmost normal on-screen window owned by the focused app
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (windowList) {
        CFIndex count = CFArrayGetCount(windowList);
        for (CFIndex i = 0; i < count; i++) {
            CFDictionaryRef winDict = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
            if (!winDict || CFGetTypeID(winDict) != CFDictionaryGetTypeID()) continue;

            CFNumberRef ownerPidNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowOwnerPID);
            int ownerPid = 0;
            if (!ownerPidNum || !CFNumberGetValue(ownerPidNum, kCFNumberIntType, &ownerPid) ||
                ownerPid != (int)focusedPid) {
                continue;
            }

            CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowLayer);
            int layer = -1;
            if (!layerNum || !CFNumberGetValue(layerNum, kCFNumberIntType, &layer) || layer != 0) {
                continue;
            }

            CFNumberRef winNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowNumber);
            if (winNum && CFNumberGetValue(winNum, kCFNumberSInt32Type, &windowID) && windowID != 0) {
                break;
            }
        }
        CFRelease(windowList);
    }

    return windowID;
}

static bool get_window_layer_and_pid(uint32_t windowID, int *outLayer, pid_t *outPid, bool *outOnscreen) {
    if (windowID == 0) {
        return false;
    }
    CFArrayRef info = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, windowID);
    if (!info) {
        return false;
    }
    bool found = false;
    if (CFArrayGetCount(info) > 0) {
        CFDictionaryRef win = (CFDictionaryRef)CFArrayGetValueAtIndex(info, 0);
        if (win && CFGetTypeID(win) == CFDictionaryGetTypeID()) {
            found = true;
            if (outLayer) {
                int layer = 0;
                CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(win, kCGWindowLayer);
                if (layerNum && CFGetTypeID(layerNum) == CFNumberGetTypeID()) {
                    CFNumberGetValue(layerNum, kCFNumberIntType, &layer);
                }
                *outLayer = layer;
            }
            if (outPid) {
                pid_t pid = 0;
                CFNumberRef owner = (CFNumberRef)CFDictionaryGetValue(win, kCGWindowOwnerPID);
                if (owner && CFGetTypeID(owner) == CFNumberGetTypeID()) {
                    CFNumberGetValue(owner, kCFNumberIntType, &pid);
                }
                *outPid = pid;
            }
            if (outOnscreen) {
                *outOnscreen = (CFDictionaryGetValue(win, kCGWindowIsOnscreen) == kCFBooleanTrue);
            }
        }
    }
    CFRelease(info);
    return found;
}

static bool is_display_active_menubar(CGSConnectionID connection, CFStringRef displayID, unsigned int displayCount) {
    if (displayCount <= 1) {
        return true;
    }
    if (&CGSCopyActiveMenuBarDisplayIdentifier == NULL || !displayID) {
        return false;
    }
    CFStringRef active = CGSCopyActiveMenuBarDisplayIdentifier(connection);
    if (!active) {
        return false;
    }
    bool match = CFEqual(active, displayID);
    CFRelease(active);
    return match;
}

static bool get_display_bounds_for_uuid(CFStringRef displayUUID, CGRect *outBounds) {
    if (!displayUUID || !outBounds) {
        return false;
    }
    CGDirectDisplayID activeDisplays[16];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(16, activeDisplays, &count) != kCGErrorSuccess) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(activeDisplays[i]);
        if (!uuid) continue;
        CFStringRef uuidStr = CFUUIDCreateString(NULL, uuid);
        CFRelease(uuid);
        if (!uuidStr) continue;
        bool matched = CFEqual(uuidStr, displayUUID);
        CFRelease(uuidStr);
        if (matched) {
            *outBounds = CGDisplayBounds(activeDisplays[i]);
            return true;
        }
    }
    return false;
}

typedef enum {
    ISSRaiseSuccess,
    ISSRaiseNotReady,
    ISSRaiseTimedOut
} ISSRaiseResult;

static ISSRaiseResult raise_window_by_id_fast(uint32_t windowID,
                                              pid_t knownPid,
                                              bool activateApp,
                                              float timeoutSec,
                                              AXUIElementRef *ioApp,
                                              AXUIElementRef *ioWin) {
    AXGetWindowFn getWindow = resolve_ax_get_window();
    if (!getWindow || windowID == 0) {
        return ISSRaiseNotReady;
    }

    if (ioApp && *ioApp && ioWin && *ioWin) {
        AXUIElementSetMessagingTimeout(*ioApp, timeoutSec);
        AXUIElementSetMessagingTimeout(*ioWin, timeoutSec);
        AXError raised = AXUIElementPerformAction(*ioWin, kAXRaiseAction);
        AXUIElementSetAttributeValue(*ioWin, kAXMainAttribute, kCFBooleanTrue);
        if (raised == kAXErrorSuccess) {
            if (!activateApp) {
                return ISSRaiseSuccess;
            }
            AXError activated = AXUIElementSetAttributeValue(*ioApp, kAXFrontmostAttribute, kCFBooleanTrue);
            if (activated == kAXErrorSuccess) {
                return ISSRaiseSuccess;
            }
            CFRelease(*ioWin);
            *ioWin = NULL;
            CFRelease(*ioApp);
            *ioApp = NULL;
            return activated == kAXErrorCannotComplete ? ISSRaiseTimedOut : ISSRaiseNotReady;
        }
        CFRelease(*ioWin);
        *ioWin = NULL;
        CFRelease(*ioApp);
        *ioApp = NULL;
        return raised == kAXErrorCannotComplete ? ISSRaiseTimedOut : ISSRaiseNotReady;
    }

    pid_t pid = knownPid;
    if (pid <= 0) {
        bool onscreen = false;
        if (!get_window_layer_and_pid(windowID, NULL, &pid, &onscreen) || !onscreen || pid <= 0) {
            return ISSRaiseNotReady;
        }
    }

    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) {
        return ISSRaiseNotReady;
    }
    AXUIElementSetMessagingTimeout(app, timeoutSec);

    AXUIElementRef matchedWin = NULL;
    bool timedOut = false;

    // Fast path: check the focused window before enumerating kAXWindowsAttribute.
    AXUIElementRef focusedWin = NULL;
    AXError focusErr = AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute, (CFTypeRef *)&focusedWin);
    if (focusErr == kAXErrorSuccess && focusedWin) {
        uint32_t candidate = 0;
        if (getWindow(focusedWin, &candidate) == kAXErrorSuccess && candidate == windowID) {
            matchedWin = focusedWin;
        } else {
            CFRelease(focusedWin);
        }
    } else if (focusErr == kAXErrorCannotComplete) {
        timedOut = true;
    }

    if (!matchedWin && !timedOut) {
        CFArrayRef windows = NULL;
        AXError listErr = AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, (CFTypeRef *)&windows);
        if (listErr == kAXErrorSuccess && windows && CFGetTypeID(windows) == CFArrayGetTypeID()) {
            CFIndex count = CFArrayGetCount(windows);
            for (CFIndex i = 0; i < count; i++) {
                AXUIElementRef win = (AXUIElementRef)CFArrayGetValueAtIndex(windows, i);
                uint32_t candidate = 0;
                if (getWindow(win, &candidate) == kAXErrorSuccess && candidate == windowID) {
                    matchedWin = (AXUIElementRef)CFRetain(win);
                    break;
                }
            }
        } else if (listErr == kAXErrorCannotComplete) {
            timedOut = true;
        }
        if (windows) {
            CFRelease(windows);
        }
    }

    ISSRaiseResult result = timedOut ? ISSRaiseTimedOut : ISSRaiseNotReady;
    if (matchedWin) {
        AXUIElementSetMessagingTimeout(matchedWin, timeoutSec);
        AXError raised = AXUIElementPerformAction(matchedWin, kAXRaiseAction);
        AXUIElementSetAttributeValue(matchedWin, kAXMainAttribute, kCFBooleanTrue);
        if (activateApp) {
            AXError activated = AXUIElementSetAttributeValue(app, kAXFrontmostAttribute, kCFBooleanTrue);
            if (raised == kAXErrorSuccess && activated == kAXErrorSuccess) {
                result = ISSRaiseSuccess;
            } else if (raised == kAXErrorCannotComplete || activated == kAXErrorCannotComplete) {
                result = ISSRaiseTimedOut;
            } else {
                result = ISSRaiseNotReady;
            }
        } else if (raised == kAXErrorSuccess) {
            result = ISSRaiseSuccess;
        } else if (raised == kAXErrorCannotComplete) {
            result = ISSRaiseTimedOut;
        } else {
            result = ISSRaiseNotReady;
        }

        if (result == ISSRaiseSuccess && ioApp && ioWin) {
            *ioApp = (AXUIElementRef)CFRetain(app);
            *ioWin = (AXUIElementRef)CFRetain(matchedWin);
        }
        CFRelease(matchedWin);
    } else if (activateApp && !timedOut) {
        (void)AXUIElementSetAttributeValue(app, kAXFrontmostAttribute, kCFBooleanTrue);
    }

    CFRelease(app);
    return result;
}

static void focus_topmost_window_on_space(CGSSpaceID targetSpaceID,
                                          CFStringRef displayID,
                                          unsigned int displayCount,
                                          uint32_t excludeWindowID) {
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!windowList) {
        return;
    }

    bool filterDisplay = false;
    CGRect displayBounds = CGRectZero;
    if (displayCount > 1 && displayID) {
        filterDisplay = get_display_bounds_for_uuid(displayID, &displayBounds);
    }

    CGSConnectionID connection = CGSMainConnectionID();
    const pid_t selfPid = getpid();
    uint32_t topWinID = 0;
    pid_t topPid = 0;

    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        if (!dict || CFGetTypeID(dict) != CFDictionaryGetTypeID()) continue;

        CFNumberRef ownerPidNum = (CFNumberRef)CFDictionaryGetValue(dict, kCGWindowOwnerPID);
        int ownerPid = 0;
        if (!ownerPidNum || !CFNumberGetValue(ownerPidNum, kCFNumberIntType, &ownerPid) ||
            ownerPid <= 0 || (pid_t)ownerPid == selfPid) {
            continue;
        }

        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(dict, kCGWindowLayer);
        int layer = -1;
        if (!layerNum || !CFNumberGetValue(layerNum, kCFNumberIntType, &layer) || layer != 0) {
            continue;
        }

        CFNumberRef alphaNum = (CFNumberRef)CFDictionaryGetValue(dict, kCGWindowAlpha);
        if (alphaNum && CFGetTypeID(alphaNum) == CFNumberGetTypeID()) {
            double alpha = 1.0;
            if (CFNumberGetValue(alphaNum, kCFNumberDoubleType, &alpha) && alpha <= 0.0) {
                continue;
            }
        }

        CFDictionaryRef boundsDict = (CFDictionaryRef)CFDictionaryGetValue(dict, kCGWindowBounds);
        CGRect bounds = CGRectZero;
        if (!boundsDict || !CGRectMakeWithDictionaryRepresentation(boundsDict, &bounds) ||
            bounds.size.width < 10.0 || bounds.size.height < 10.0) {
            continue;
        }
        if (filterDisplay && !CGRectIntersectsRect(bounds, displayBounds)) {
            continue;
        }

        CFNumberRef winNum = (CFNumberRef)CFDictionaryGetValue(dict, kCGWindowNumber);
        uint32_t wid = 0;
        if (!winNum || !CFNumberGetValue(winNum, kCFNumberSInt32Type, &wid) ||
            wid == 0 || wid == excludeWindowID) {
            continue;
        }

        if (filterDisplay && targetSpaceID != 0 && &CGSCopySpacesForWindows != NULL && connection != 0) {
            CFArrayRef singleArr = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
            if (singleArr) {
                CFArrayRef winSpaces = CGSCopySpacesForWindows(connection, 0x7, singleArr);
                CFRelease(singleArr);
                bool matches = contains_space(winSpaces, targetSpaceID);
                if (winSpaces) CFRelease(winSpaces);
                if (!matches) continue;
            }
        }

        topWinID = wid;
        topPid = (pid_t)ownerPid;
        break;
    }
    CFRelease(windowList);

    if (topWinID != 0 && topPid > 0) {
        (void)raise_window_by_id_fast(topWinID, topPid, true, 0.03f, NULL, NULL);
    }
}

static bool raise_window_by_id(uint32_t windowID, bool activateApp) {
    return raise_window_by_id_fast(windowID, 0, activateApp, 0.04f, NULL, NULL) == ISSRaiseSuccess;
}

static bool focus_window_by_id(uint32_t windowID) {
    return raise_window_by_id(windowID, true);
}

typedef struct {
    uint32_t windowID;
    uint64_t carrySpaceID;
    CGSSpaceID targetSpaceID;
    uint64_t started;
    uint64_t raisedAt;
    uint64_t reinforcedAt;
    bool focusNow;
    pid_t ownerPid;
    AXUIElementRef cachedApp;
    AXUIElementRef cachedWin;
    uint8_t consecutiveTimeouts;
} CarryElevation;

static CarryElevation carry;
static uint64_t reusableCarrySpaceID = 0;
static CFRunLoopTimerRef carryTimer = NULL;
static const uint64_t kCarryReinforceAfterNs = 55 * NSEC_PER_MSEC;
static const uint64_t kCarrySettleAfterReinforceNs = 35 * NSEC_PER_MSEC;
static const uint64_t kCarryHardTimeoutNs = 450 * NSEC_PER_MSEC;

static void stop_carry_timer(void) {
    if (!carryTimer) return;
    CFRunLoopTimerInvalidate(carryTimer);
    CFRelease(carryTimer);
    carryTimer = NULL;
}

static void release_carry_cached_ax(void) {
    if (carry.cachedWin) {
        CFRelease(carry.cachedWin);
        carry.cachedWin = NULL;
    }
    if (carry.cachedApp) {
        CFRelease(carry.cachedApp);
        carry.cachedApp = NULL;
    }
}

static void release_carry_elevation(void) {
    stop_carry_timer();
    release_carry_cached_ax();
    uint32_t wid = carry.windowID;
    uint64_t sid = carry.carrySpaceID;
    carry = (CarryElevation){0};
    if (sid != 0) {
        iss_bridged_carry_space_release(wid, sid, false);
    }
}

static void release_carry_elevation_unless(uint32_t windowID) {
    if (windowID == 0 || carry.windowID != windowID) {
        release_carry_elevation();
    }
}

static void destroy_carry_space(void) {
    stop_carry_timer();
    release_carry_cached_ax();
    uint32_t wid = carry.windowID;
    uint64_t sid = carry.carrySpaceID ? carry.carrySpaceID : reusableCarrySpaceID;
    carry = (CarryElevation){0};
    reusableCarrySpaceID = 0;
    if (sid != 0) {
        iss_bridged_carry_space_release(wid, sid, true);
    }
}

void iss_handle_display_or_wake_change(void) {
    release_carry_elevation();
    reusableCarrySpaceID = 0;
}

static void schedule_carry_timer_after(double delaySec);

static void update_carry_elevation(void) {
    if (carry.windowID == 0 || carry.carrySpaceID == 0) {
        stop_carry_timer();
        return;
    }
    uint64_t now = now_ns();
    uint64_t elapsed = now - carry.started;
    double elapsedSec = (double)elapsed / NSEC_PER_SEC;
    if (elapsed >= kCarryHardTimeoutNs ||
        CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGEventLeftMouseDown) < elapsedSec ||
        CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGEventRightMouseDown) < elapsedSec) {
        release_carry_elevation();
        return;
    }

    double remainingHard = (double)(kCarryHardTimeoutNs - elapsed) / NSEC_PER_SEC;
    double nextDelay = 0.015;

    if (carry.raisedAt == 0) {
        ISSRaiseResult res = raise_window_by_id_fast(
            carry.windowID, carry.ownerPid, carry.focusNow, 0.04f, &carry.cachedApp, &carry.cachedWin);
        if (res == ISSRaiseSuccess) {
            carry.consecutiveTimeouts = 0;
            carry.raisedAt = now_ns();
            nextDelay = (double)kCarryReinforceAfterNs / NSEC_PER_SEC;
        } else if (res == ISSRaiseTimedOut) {
            carry.consecutiveTimeouts++;
            if (carry.consecutiveTimeouts >= 2) {
                release_carry_elevation();
                return;
            }
        }
    } else if (carry.reinforcedAt == 0) {
        uint64_t sinceRaise = now - carry.raisedAt;
        if (sinceRaise >= kCarryReinforceAfterNs) {
            ISSRaiseResult res = raise_window_by_id_fast(
                carry.windowID, carry.ownerPid, carry.focusNow, 0.04f, &carry.cachedApp, &carry.cachedWin);
            if (res == ISSRaiseSuccess) {
                carry.consecutiveTimeouts = 0;
                carry.reinforcedAt = now_ns();
                nextDelay = (double)kCarrySettleAfterReinforceNs / NSEC_PER_SEC;
            } else if (res == ISSRaiseTimedOut) {
                carry.consecutiveTimeouts++;
                if (carry.consecutiveTimeouts >= 2) {
                    release_carry_elevation();
                    return;
                }
            }
        } else {
            nextDelay = (double)(kCarryReinforceAfterNs - sinceRaise) / NSEC_PER_SEC;
        }
    } else {
        uint64_t sinceReinforce = now - carry.reinforcedAt;
        if (sinceReinforce >= kCarrySettleAfterReinforceNs) {
            release_carry_elevation();
            return;
        }
        nextDelay = (double)(kCarrySettleAfterReinforceNs - sinceReinforce) / NSEC_PER_SEC;
    }

    if (nextDelay > remainingHard) {
        nextDelay = remainingHard;
    }
    if (nextDelay < 0.001) {
        nextDelay = 0.001;
    }
    schedule_carry_timer_after(nextDelay);
}

static void carry_timer_fired(CFRunLoopTimerRef timer, void *info) {
    (void)info;
    if (timer == carryTimer) {
        stop_carry_timer();
        update_carry_elevation();
    }
}

static void schedule_carry_timer_after(double delaySec) {
    stop_carry_timer();
    carryTimer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + delaySec,
                                      0, 0, 0, carry_timer_fired, NULL);
    if (carryTimer) {
        CFRunLoopAddTimer(CFRunLoopGetMain(), carryTimer, kCFRunLoopCommonModes);
    }
}

// The Dock can show the destination before reporting it as the current
// Space. The visible set contains Space IDs across all displays.
static bool read_space_visibility(CGSSpaceID space, bool *shown) {
    if (&CGSCopySpaces == NULL) return false;
    const int visibleSpaces = 0x5;
    CFArrayRef visible = CGSCopySpaces(CGSMainConnectionID(), visibleSpaces);
    if (!visible) return false;
    *shown = contains_space(visible, space);
    CFRelease(visible);
    return true;
}

// All switches and focus callbacks run on the main run loop. A newer move
// replaces the old request so it cannot raise a window on a previous Space.
static CFRunLoopTimerRef focusTimer;
static uint32_t focusWindowID;
static unsigned int focusTarget;
static CGSSpaceID focusSpace;
static uint64_t focusStart;

static void cancel_pending_focus(void) {
    if (!focusTimer) return;
    CFRunLoopTimerInvalidate(focusTimer);
    CFRelease(focusTimer);
    focusTimer = NULL;
}

bool iss_window_focus_pending(void) {
    if (focusTimer) {
        double elapsed = (double)(now_ns() - focusStart) / NSEC_PER_SEC;
        // Let a new click or keystroke (including Cmd+Tab) override the request.
        if (elapsed >= 0.35 ||
            CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGEventKeyDown) < elapsed ||
            CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGEventLeftMouseDown) < elapsed) {
            cancel_pending_focus();
            return false;
        }
        return true;
    }
    if (carry.windowID != 0 && carry.raisedAt == 0) {
        double elapsed = (double)(now_ns() - carry.started) / NSEC_PER_SEC;
        if (elapsed >= (double)kCarryHardTimeoutNs / NSEC_PER_SEC ||
            CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGEventLeftMouseDown) < elapsed ||
            CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGEventRightMouseDown) < elapsed) {
            release_carry_elevation();
            return false;
        }
        return true;
    }
    return false;
}

static bool focus_target_visible(void) {
    // Drag release has only an index. Followed moves have the exact Space ID.
    bool shown;
    if (focusSpace && read_space_visibility(focusSpace, &shown)) return shown;
    ISSSpaceInfo info;
    return iss_get_space_info(&info) && info.currentIndex == focusTarget;
}

void iss_try_pending_focus(void) {
    if (focusTimer && iss_window_focus_pending() && focus_target_visible() && focus_window_by_id(focusWindowID)) {
        cancel_pending_focus();
    } else if (carry.windowID != 0 && carry.raisedAt == 0) {
        update_carry_elevation();
    }
}

static void focus_window_timer_fired(CFRunLoopTimerRef timer, void *info) {
    (void)info;
    if (timer == focusTimer) iss_try_pending_focus();
}

static void schedule_focus_window(uint32_t windowID, unsigned int targetIndex, CGSSpaceID space) {
    cancel_pending_focus();
    focusWindowID = windowID;
    focusTarget = targetIndex;
    focusSpace = space;
    focusStart = now_ns();
    // Give the bridge one turn to attach the window. focus_window_by_id
    // also checks that the window itself is on screen before raising it.
    double delay = space ? 0.002 : 0.008;
    focusTimer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + delay,
                                      space ? 0.012 : 0.03, 0, 0, focus_window_timer_fired, NULL);
    if (focusTimer) CFRunLoopAddTimer(CFRunLoopGetMain(), focusTimer, kCFRunLoopCommonModes);
}

// The window stays on the source Space while the Dock prepares the switch.
// Match the live destination ID, never a prediction or an intermediate hop.
static bool read_spaces_visibility(CGSSpaceID target, CGSSpaceID source,
                                   bool *targetShown, bool *sourceShown) {
    if (&CGSCopySpaces == NULL) return false;
    const int visibleSpaces = 0x5;
    CFArrayRef visible = CGSCopySpaces(CGSMainConnectionID(), visibleSpaces);
    if (!visible) return false;
    *targetShown = contains_space(visible, target);
    *sourceShown = source ? contains_space(visible, source) : false;
    CFRelease(visible);
    return true;
}

typedef struct {
    uint32_t windowID;
    unsigned int index;
    CGSSpaceID space;
    CFStringRef display;
    uint64_t started;
    CGSSpaceID sourceSpace;
    CFArrayRef removeSpaces;
    CFArrayRef addedSpaces;
    bool focusNow;
} WindowTransfer;

static WindowTransfer transfer;
static CFRunLoopTimerRef transferTimer = NULL;

static void stop_transfer_timer(void) {
    if (!transferTimer) return;
    CFRunLoopTimerInvalidate(transferTimer);
    CFRelease(transferTimer);
    transferTimer = NULL;
}

static void transfer_timer_fired(CFRunLoopTimerRef timer, void *info) {
    (void)info;
    if (timer == transferTimer) {
        (void)iss_update_window_transfer();
    }
}

static void start_transfer_timer(void) {
    stop_transfer_timer();
    transferTimer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 0.008,
                                         0.008, 0, 0, transfer_timer_fired, NULL);
    if (transferTimer) {
        CFRunLoopAddTimer(CFRunLoopGetMain(), transferTimer, kCFRunLoopCommonModes);
    }
}

void iss_cancel_window_transfer(void) {
    stop_transfer_timer();
    const uint32_t window = transfer.windowID;
    const CGSSpaceID target = transfer.space;
    CFStringRef display = transfer.display;
    CFArrayRef removeSpaces = transfer.removeSpaces;
    CFArrayRef addedSpaces = transfer.addedSpaces;
    transfer = (WindowTransfer){0};

    if (addedSpaces) {
        CGSSpaceID live = (&CGSManagedDisplayGetCurrentSpace != NULL && display)
            ? CGSManagedDisplayGetCurrentSpace(CGSMainConnectionID(), display)
            : 0;
        if (live == target && removeSpaces) {
            iss_bridged_remove_window_from_spaces(window, removeSpaces);
        } else {
            iss_bridged_remove_window_from_spaces(window, addedSpaces);
        }
    }
    if (display) CFRelease(display);
    if (removeSpaces) CFRelease(removeSpaces);
    if (addedSpaces) CFRelease(addedSpaces);
}

ISSWindowTransferStatus iss_update_window_transfer(void) {
    if (!transfer.display) return ISSTransferIdle;
    const uint64_t elapsed = now_ns() - transfer.started;
    if (elapsed >= 1200 * NSEC_PER_MSEC ||
        CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState,
                                                kCGEventLeftMouseDown) < (double)elapsed / NSEC_PER_SEC) {
        iss_cancel_window_transfer();
        return ISSTransferCancelled;
    }

    if (transfer.removeSpaces) {
        bool targetShown = false;
        bool sourceShown = false;
        bool landed;
        if (read_spaces_visibility(transfer.space, transfer.sourceSpace, &targetShown, &sourceShown)) {
            landed = targetShown && !sourceShown;
        } else {
            landed = (&CGSManagedDisplayGetCurrentSpace != NULL) &&
                     CGSManagedDisplayGetCurrentSpace(CGSMainConnectionID(), transfer.display) == transfer.space;
        }
        if (!landed) return ISSTransferWaiting;

        stop_transfer_timer();
        const uint32_t window = transfer.windowID;
        const unsigned int index = transfer.index;
        const CGSSpaceID target = transfer.space;
        const bool focusNow = transfer.focusNow;
        CFStringRef display = transfer.display;
        CFArrayRef removeSpaces = transfer.removeSpaces;
        CFArrayRef addedSpaces = transfer.addedSpaces;
        transfer = (WindowTransfer){0};

        iss_bridged_remove_window_from_spaces(window, removeSpaces);
        if (display) CFRelease(display);
        if (addedSpaces) CFRelease(addedSpaces);
        if (removeSpaces) CFRelease(removeSpaces);

        if (focusNow && !focus_window_by_id(window)) {
            schedule_focus_window(window, index, target);
        }
        return ISSTransferIdle;
    }

    bool shown;
    if (!read_space_visibility(transfer.space, &shown)) {
        shown = CGSManagedDisplayGetCurrentSpace(CGSMainConnectionID(), transfer.display) == transfer.space;
    }
    if (!shown) return ISSTransferWaiting;

    const uint32_t window = transfer.windowID;
    const unsigned int index = transfer.index;
    const CGSSpaceID target = transfer.space;
    iss_cancel_window_transfer();
    if (!iss_bridged_move_window(window, target)) return ISSTransferCancelled;
    schedule_focus_window(window, index, target);
    return ISSTransferIdle;
}

bool iss_get_space_info_for_window(uint32_t windowID, ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }
    if (windowID == 0 || !cgs_symbols_available() || &CGSCopySpacesForWindows == NULL) {
        return iss_get_space_info(info);
    }
    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        return iss_get_space_info(info);
    }

    CFNumberRef winNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
    CFArrayRef winArr = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
    CFRelease(winNum);
    CFArrayRef winSpaces = CGSCopySpacesForWindows(connection, 0x7, winArr);
    CFRelease(winArr);
    if (!winSpaces) {
        return iss_get_space_info(info);
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection);
    if (!displays) {
        CFRelease(winSpaces);
        return iss_get_space_info(info);
    }

    CFDictionaryRef targetDisplay = NULL;
    CFIndex displayCount = CFArrayGetCount(displays);
    for (CFIndex d = 0; d < displayCount && !targetDisplay; d++) {
        CFDictionaryRef displayDict = (CFDictionaryRef)CFArrayGetValueAtIndex(displays, d);
        if (!displayDict || CFGetTypeID(displayDict) != CFDictionaryGetTypeID()) continue;
        const void *currentSpaceVal = CFDictionaryGetValue(displayDict, CFSTR("Current Space"));
        if (currentSpaceVal && CFGetTypeID(currentSpaceVal) == CFDictionaryGetTypeID()) {
            CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue((CFDictionaryRef)currentSpaceVal, CFSTR("id64"));
            CGSSpaceID cid = 0;
            if (idNum && CFGetTypeID(idNum) == CFNumberGetTypeID() &&
                CFNumberGetValue(idNum, kCFNumberSInt64Type, &cid) &&
                cid != 0 && cid != carry.carrySpaceID && cid != reusableCarrySpaceID &&
                contains_space(winSpaces, cid)) {
                targetDisplay = displayDict;
                break;
            }
        }
    }
    if (!targetDisplay) {
        for (CFIndex d = 0; d < displayCount && !targetDisplay; d++) {
            CFDictionaryRef displayDict = (CFDictionaryRef)CFArrayGetValueAtIndex(displays, d);
            if (!displayDict || CFGetTypeID(displayDict) != CFDictionaryGetTypeID()) continue;
            CFArrayRef spaces = (CFArrayRef)CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
            if (!spaces || CFGetTypeID(spaces) != CFArrayGetTypeID()) continue;
            CFIndex sc = CFArrayGetCount(spaces);
            for (CFIndex s = 0; s < sc; s++) {
                CFDictionaryRef spaceDict = (CFDictionaryRef)CFArrayGetValueAtIndex(spaces, s);
                if (!spaceDict || CFGetTypeID(spaceDict) != CFDictionaryGetTypeID()) continue;
                CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
                CGSSpaceID cid = 0;
                if (idNum && CFGetTypeID(idNum) == CFNumberGetTypeID() &&
                    CFNumberGetValue(idNum, kCFNumberSInt64Type, &cid) &&
                    cid != 0 && cid != carry.carrySpaceID && cid != reusableCarrySpaceID &&
                    contains_space(winSpaces, cid)) {
                    targetDisplay = displayDict;
                    break;
                }
            }
        }
    }

    bool ok = false;
    if (targetDisplay) {
        ISSSpaceSnapshot snap;
        memset(&snap, 0, sizeof(snap));
        CGSSpaceID activeSpace = CGSGetActiveSpace(connection);
        ok = extract_space_snapshot_from_display(targetDisplay, activeSpace, activeSpace != 0, &snap);
        if (ok) {
            *info = snap.info;
            release_space_snapshot(&snap);
        }
    }
    CFRelease(winSpaces);
    CFRelease(displays);
    return ok ? true : iss_get_space_info(info);
}

bool iss_is_app_visible_on_cursor_display(pid_t pid) {
    if (pid <= 0) {
        return false;
    }
    if (gestures_in_flight()) {
        CFArrayRef visible = iss_copy_app_windows(pid, true);
        if (!visible) return false;
        bool onCurrent = iss_find_space_index_for_windows(visible, NULL);
        CFRelease(visible);
        return onCurrent;
    }

    CGDirectDisplayID displays[2];
    uint32_t displayCount = 0;
    bool multiDisplay = (CGGetActiveDisplayList(2, displays, &displayCount) == kCGErrorSuccess && displayCount > 1);
    CGRect cursorDisplayBounds = CGRectZero;
    bool filterDisplay = false;
    if (multiDisplay) {
        CGEventRef tempEvent = CGEventCreate(NULL);
        if (tempEvent) {
            CGPoint cursorLocation = CGEventGetLocation(tempEvent);
            CFRelease(tempEvent);
            CGDirectDisplayID cursorDisplay = 0;
            uint32_t cursorDisplayCount = 0;
            if (CGGetDisplaysWithPoint(cursorLocation, 1, &cursorDisplay, &cursorDisplayCount) == kCGErrorSuccess && cursorDisplayCount > 0) {
                cursorDisplayBounds = CGDisplayBounds(cursorDisplay);
                filterDisplay = true;
            }
        }
    }

    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!windowList) {
        return false;
    }

    bool visible = false;
    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef winDict = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        if (!winDict || CFGetTypeID(winDict) != CFDictionaryGetTypeID()) continue;

        CFNumberRef ownerPidNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowOwnerPID);
        int ownerPid = 0;
        if (!ownerPidNum || !CFNumberGetValue(ownerPidNum, kCFNumberIntType, &ownerPid) ||
            ownerPid != (int)pid) {
            continue;
        }

        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowLayer);
        int layer = -1;
        if (!layerNum || !CFNumberGetValue(layerNum, kCFNumberIntType, &layer) || layer != 0) {
            continue;
        }

        CFNumberRef alphaNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowAlpha);
        if (alphaNum && CFGetTypeID(alphaNum) == CFNumberGetTypeID()) {
            double alpha = 1.0;
            if (CFNumberGetValue(alphaNum, kCFNumberDoubleType, &alpha) && alpha <= 0.0) {
                continue;
            }
        }

        CFDictionaryRef boundsDict = (CFDictionaryRef)CFDictionaryGetValue(winDict, kCGWindowBounds);
        CGRect bounds = CGRectZero;
        if (boundsDict && CFGetTypeID(boundsDict) == CFDictionaryGetTypeID() &&
            CGRectMakeWithDictionaryRepresentation(boundsDict, &bounds)) {
            if (bounds.size.width < 10.0 || bounds.size.height < 10.0) {
                continue;
            }
            if (filterDisplay && !CGRectIntersectsRect(bounds, cursorDisplayBounds)) {
                continue;
            }
        }

        visible = true;
        break;
    }
    CFRelease(windowList);
    return visible;
}

static bool perform_window_move(uint32_t windowID, unsigned int targetIndex, bool follow, bool focusNow) {
    lastSwitchWasSync = false;
    if (windowID == 0 || !iss_bridged_available() || !cgs_symbols_available()) {
        return false;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        return false;
    }

    // Check which managed space(s) the window currently lives on, ignoring any carry overlay space.
    CFArrayRef winSpaces = NULL;
    if (&CGSCopySpacesForWindows != NULL) {
        CFNumberRef winNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
        CFArrayRef winArr = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
        CFRelease(winNum);
        winSpaces = CGSCopySpacesForWindows(connection, 0x7, winArr);
        CFRelease(winArr);
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection);
    if (!displays) {
        if (winSpaces) {
            CFRelease(winSpaces);
        }
        return false;
    }

    CGSSpaceID windowSpaceID = 0;
    CFDictionaryRef targetDisplay = NULL;
    CFIndex displayCount = CFArrayGetCount(displays);
    if (winSpaces) {
        for (CFIndex d = 0; d < displayCount && !targetDisplay; d++) {
            CFDictionaryRef displayDict = (CFDictionaryRef)CFArrayGetValueAtIndex(displays, d);
            if (!displayDict || CFGetTypeID(displayDict) != CFDictionaryGetTypeID()) continue;
            const void *currentSpaceVal = CFDictionaryGetValue(displayDict, CFSTR("Current Space"));
            if (!currentSpaceVal || CFGetTypeID(currentSpaceVal) != CFDictionaryGetTypeID()) continue;
            CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue((CFDictionaryRef)currentSpaceVal, CFSTR("id64"));
            CGSSpaceID cid = 0;
            if (idNum && CFGetTypeID(idNum) == CFNumberGetTypeID() &&
                CFNumberGetValue(idNum, kCFNumberSInt64Type, &cid) &&
                cid != 0 && cid != carry.carrySpaceID && cid != reusableCarrySpaceID &&
                contains_space(winSpaces, cid)) {
                targetDisplay = displayDict;
                windowSpaceID = cid;
                break;
            }
        }
        if (!targetDisplay) {
            for (CFIndex d = 0; d < displayCount && !targetDisplay; d++) {
                CFDictionaryRef displayDict = (CFDictionaryRef)CFArrayGetValueAtIndex(displays, d);
                if (!displayDict || CFGetTypeID(displayDict) != CFDictionaryGetTypeID()) continue;
                CFArrayRef spaces = (CFArrayRef)CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
                if (!spaces || CFGetTypeID(spaces) != CFArrayGetTypeID()) continue;
                CFIndex sc = CFArrayGetCount(spaces);
                for (CFIndex s = 0; s < sc; s++) {
                    CFDictionaryRef spaceDict = (CFDictionaryRef)CFArrayGetValueAtIndex(spaces, s);
                    if (!spaceDict || CFGetTypeID(spaceDict) != CFDictionaryGetTypeID()) continue;
                    CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
                    CGSSpaceID cid = 0;
                    if (idNum && CFGetTypeID(idNum) == CFNumberGetTypeID() &&
                        CFNumberGetValue(idNum, kCFNumberSInt64Type, &cid) &&
                        cid != 0 && cid != carry.carrySpaceID && cid != reusableCarrySpaceID &&
                        contains_space(winSpaces, cid)) {
                        targetDisplay = displayDict;
                        windowSpaceID = cid;
                        break;
                    }
                }
            }
        }
    }
    if (!targetDisplay && displayCount > 0) {
        targetDisplay = (CFDictionaryRef)CFArrayGetValueAtIndex(displays, 0);
    }

    CGSSpaceID targetSpaceID = 0;
    CGSSpaceID currentDisplaySpaceID = 0;
    int targetSpaceType = 0;
    bool foundTarget = false;
    CGSSpaceID spaceIDs[64];
    int spaceTypes[64];
    unsigned int spaceCount = 0;
    CGSSpaceID removeSpaceIDs[64];
    size_t removeSpaceCount = 0;
    unsigned int sourceIndex = 0;
    bool foundSource = false;

    if (targetDisplay) {
        const void *currentSpaceVal = CFDictionaryGetValue(targetDisplay, CFSTR("Current Space"));
        if (currentSpaceVal && CFGetTypeID(currentSpaceVal) == CFDictionaryGetTypeID()) {
            CFNumberRef curIdNum = (CFNumberRef)CFDictionaryGetValue((CFDictionaryRef)currentSpaceVal, CFSTR("id64"));
            if (curIdNum && CFGetTypeID(curIdNum) == CFNumberGetTypeID()) {
                CFNumberGetValue(curIdNum, kCFNumberSInt64Type, &currentDisplaySpaceID);
            }
        }
        if (currentDisplaySpaceID == 0) {
            currentDisplaySpaceID = windowSpaceID;
        }
        CFArrayRef spaces = (CFArrayRef)CFDictionaryGetValue(targetDisplay, CFSTR("Spaces"));
        if (spaces && CFGetTypeID(spaces) == CFArrayGetTypeID()) {
            CFIndex sc = CFArrayGetCount(spaces);
            unsigned int idx = 0;
            for (CFIndex s = 0; s < sc; s++) {
                CFDictionaryRef spaceDict = (CFDictionaryRef)CFArrayGetValueAtIndex(spaces, s);
                if (!spaceDict || CFGetTypeID(spaceDict) != CFDictionaryGetTypeID()) continue;
                CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
                CGSSpaceID cid = 0;
                if (!idNum || CFGetTypeID(idNum) != CFNumberGetTypeID() ||
                    !CFNumberGetValue(idNum, kCFNumberSInt64Type, &cid)) {
                    continue;
                }
                int spaceType = 0;
                CFNumberRef typeNum = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("type"));
                if (typeNum && CFGetTypeID(typeNum) == CFNumberGetTypeID()) {
                    CFNumberGetValue(typeNum, kCFNumberIntType, &spaceType);
                }
                if (spaceCount < 64) {
                    spaceIDs[spaceCount] = cid;
                    spaceTypes[spaceCount] = spaceType;
                    spaceCount++;
                }
                if (winSpaces && cid != 0 && cid != carry.carrySpaceID && cid != reusableCarrySpaceID &&
                    contains_space(winSpaces, cid) && removeSpaceCount < 64) {
                    removeSpaceIDs[removeSpaceCount++] = cid;
                }
                if (windowSpaceID != 0 && cid == windowSpaceID) {
                    sourceIndex = idx;
                    foundSource = true;
                }
                if (idx == targetIndex) {
                    targetSpaceID = cid;
                    targetSpaceType = spaceType;
                    foundTarget = true;
                }
                idx++;
            }
        }
    }
    if (winSpaces) {
        CFRelease(winSpaces);
    }

    // Validate before switching. Dragging and move-only shortcuts still
    // transfer immediately, without changing the active Space.
    bool success = false;
    if (foundTarget && targetSpaceID && targetSpaceType == 0) {
        release_carry_elevation_unless(windowID);
        CFStringRef display = (CFStringRef)CFDictionaryGetValue(targetDisplay, CFSTR("Display Identifier"));
        bool hasDisplay = display && CFGetTypeID(display) == CFStringGetTypeID();

        if (windowSpaceID == targetSpaceID && (!follow || currentDisplaySpaceID == targetSpaceID)) {
            success = true;
        } else if (!follow) {
            release_carry_elevation();
            success = iss_bridged_move_window(windowID, targetSpaceID);
            if (success && windowSpaceID == currentDisplaySpaceID && hasDisplay) {
                focus_topmost_window_on_space(currentDisplaySpaceID, display, (unsigned int)displayCount, windowID);
            }
        } else if (windowSpaceID == targetSpaceID && hasDisplay &&
                   gestureSpeed >= kInstantSpeedThreshold &&
                   iss_bridged_space_switch_available()) {
            iss_cancel_window_transfer();
            cancel_pending_focus();
            if (iss_bridged_activate_space(currentDisplaySpaceID, display, targetSpaceID, spaceIDs, spaceCount)) {
                char displayKey[128] = {0};
                CFStringGetCString(display, displayKey, sizeof(displayKey), kCFStringEncodingUTF8);
                clear_prediction(displayKey);
                lastSwitchWasSync = true;
                if (switchCallback) { switchCallback(targetIndex); }
                if (focusNow && raise_window_by_id_fast(windowID, 0, true, 0.03f, NULL, NULL) != ISSRaiseSuccess) {
                    schedule_focus_window(windowID, targetIndex, targetSpaceID);
                }
                success = true;
            }
        } else if (hasDisplay && gestureSpeed >= kInstantSpeedThreshold &&
                   iss_bridged_space_switch_available()) {
            iss_cancel_window_transfer();
            cancel_pending_focus();

            int winLayer = 0;
            pid_t ownerPid = 0;
            bool haveWinInfo = get_window_layer_and_pid(windowID, &winLayer, &ownerPid, NULL);
            bool isNormal = haveWinInfo ? (winLayer == 0) : true;

            bool alreadyElevated = (carry.windowID == windowID && carry.carrySpaceID != 0);
            if (!alreadyElevated && iss_bridged_carry_space_available() && isNormal) {
                uint64_t sid = iss_bridged_carry_space_elevate(windowID, reusableCarrySpaceID, NULL);
                if (sid != 0) {
                    reusableCarrySpaceID = sid;
                    carry = (CarryElevation){windowID, sid, targetSpaceID, now_ns(), 0, 0, focusNow, ownerPid, NULL, NULL, 0};
                    alreadyElevated = true;
                }
            } else if (alreadyElevated) {
                carry.targetSpaceID = targetSpaceID;
                carry.started = now_ns();
                carry.raisedAt = 0;
                carry.reinforcedAt = 0;
                carry.focusNow = focusNow;
                carry.consecutiveTimeouts = 0;
                if (ownerPid > 0) {
                    carry.ownerPid = ownerPid;
                }
            }
            if (iss_bridged_move_window_and_activate_space(windowID,
                                                           removeSpaceIDs,
                                                           removeSpaceCount,
                                                           currentDisplaySpaceID,
                                                           display,
                                                           targetSpaceID,
                                                           spaceIDs,
                                                           spaceCount)) {
                char displayKey[128] = {0};
                CFStringGetCString(display, displayKey, sizeof(displayKey), kCFStringEncodingUTF8);
                clear_prediction(displayKey);
                lastSwitchWasSync = true;
                if (switchCallback) { switchCallback(targetIndex); }
                if (alreadyElevated) {
                    if (focusNow) {
                        update_carry_elevation();
                    } else {
                        schedule_carry_timer_after(0.002);
                    }
                } else if (focusNow &&
                           raise_window_by_id_fast(windowID, ownerPid, true, 0.03f, NULL, NULL) != ISSRaiseSuccess) {
                    schedule_focus_window(windowID, targetIndex, targetSpaceID);
                }
                success = true;
            } else if (alreadyElevated) {
                release_carry_elevation();
            }
        } else {
            ISSSpaceInfo info;
            bool haveSpaceInfo = hasDisplay && iss_get_space_info(&info);
            CFStringRef cursorDisplay = haveSpaceInfo
                ? CFStringCreateWithCString(NULL, info.displayID, kCFStringEncodingUTF8)
                : NULL;
            bool onCursorDisplay = cursorDisplay && CFEqual(cursorDisplay, display);

            if (!onCursorDisplay && hasDisplay && iss_bridged_space_switch_available()) {
                iss_cancel_window_transfer();
                cancel_pending_focus();
                bool activated = (windowSpaceID == targetSpaceID)
                    ? iss_bridged_activate_space(currentDisplaySpaceID, display, targetSpaceID, spaceIDs, spaceCount)
                    : iss_bridged_move_window_and_activate_space(windowID,
                                                                 removeSpaceIDs,
                                                                 removeSpaceCount,
                                                                 currentDisplaySpaceID,
                                                                 display,
                                                                 targetSpaceID,
                                                                 spaceIDs,
                                                                 spaceCount);
                if (activated) {
                    char displayKey[128] = {0};
                    CFStringGetCString(display, displayKey, sizeof(displayKey), kCFStringEncodingUTF8);
                    clear_prediction(displayKey);
                    lastSwitchWasSync = true;
                    if (switchCallback) { switchCallback(targetIndex); }
                    if (focusNow &&
                        raise_window_by_id_fast(windowID, 0, true, 0.03f, NULL, NULL) != ISSRaiseSuccess) {
                        schedule_focus_window(windowID, targetIndex, targetSpaceID);
                    }
                    success = true;
                }
            } else if (onCursorDisplay && windowSpaceID == targetSpaceID) {
                release_carry_elevation();
                iss_cancel_window_transfer();
                cancel_pending_focus();
                if (switch_to_target(&info, effective_index(&info), targetIndex, false)) {
                    if (focusNow) {
                        schedule_focus_window(windowID, targetIndex, targetSpaceID);
                    }
                    success = true;
                }
            } else if (onCursorDisplay && iss_bridged_pin_available() && windowSpaceID != 0) {
                release_carry_elevation();
                iss_cancel_window_transfer();
                cancel_pending_focus();

                unsigned int current = effective_index(&info);
                unsigned int startIdx = foundSource ? sourceIndex : current;
                CFMutableArrayRef addedSpaces = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
                CFMutableArrayRef removeSpaces = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

                CFNumberRef srcNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &windowSpaceID);
                CFArrayAppendValue(removeSpaces, srcNum);
                CFRelease(srcNum);

                if (startIdx < targetIndex) {
                    for (unsigned int i = startIdx + 1; i < targetIndex && i < spaceCount; i++) {
                        if (spaceTypes[i] == 0 && spaceIDs[i] != windowSpaceID && spaceIDs[i] != targetSpaceID) {
                            CFNumberRef midNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &spaceIDs[i]);
                            CFArrayAppendValue(addedSpaces, midNum);
                            CFArrayAppendValue(removeSpaces, midNum);
                            CFRelease(midNum);
                        }
                    }
                } else if (startIdx > targetIndex) {
                    for (unsigned int i = targetIndex + 1; i < startIdx && i < spaceCount; i++) {
                        if (spaceTypes[i] == 0 && spaceIDs[i] != windowSpaceID && spaceIDs[i] != targetSpaceID) {
                            CFNumberRef midNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &spaceIDs[i]);
                            CFArrayAppendValue(addedSpaces, midNum);
                            CFArrayAppendValue(removeSpaces, midNum);
                            CFRelease(midNum);
                        }
                    }
                }

                CFNumberRef dstNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &targetSpaceID);
                CFArrayAppendValue(addedSpaces, dstNum);
                CFRelease(dstNum);

                // Pin the window onto the target (and intermediate) space(s) and wait on
                // the synchronous WMBridge barrier BEFORE Dock performs its switch.
                if (iss_bridged_add_window_to_spaces(windowID, addedSpaces, display)) {
                    if (switch_to_target(&info, current, targetIndex, false)) {
                        transfer = (WindowTransfer){
                            windowID,
                            targetIndex,
                            targetSpaceID,
                            CFRetain(display),
                            now_ns(),
                            windowSpaceID,
                            CFRetain(removeSpaces),
                            CFRetain(addedSpaces),
                            focusNow
                        };
                        start_transfer_timer();
                        (void)iss_update_window_transfer();
                        success = true;
                    } else {
                        iss_bridged_remove_window_from_spaces(windowID, addedSpaces);
                    }
                }
                CFRelease(addedSpaces);
                CFRelease(removeSpaces);
            } else if (onCursorDisplay &&
                       (release_carry_elevation(), iss_bridged_move_window(windowID, targetSpaceID)) &&
                       switch_to_target(&info, effective_index(&info), targetIndex, false)) {
                schedule_focus_window(windowID, targetIndex, targetSpaceID);
                success = true;
            }
            if (cursorDisplay) {
                CFRelease(cursorDisplay);
            }
        }
    }
    CFRelease(displays);
    return success;
}

static bool move_window_to_space_index(uint32_t windowID, unsigned int targetIndex) {
    return perform_window_move(windowID, targetIndex, false, false);
}

static void handle_drag_release_focus(uint32_t windowID) {
    if (carry.windowID == windowID && carry.carrySpaceID != 0) {
        carry.focusNow = true;
        carry.raisedAt = 0;
        carry.reinforcedAt = 0;
        carry.consecutiveTimeouts = 0;
        update_carry_elevation();
        return;
    }
    ISSSpaceInfo info;
    if (iss_get_space_info(&info)) {
        schedule_focus_window(windowID, effective_index(&info), 0);
    } else {
        focus_window_by_id(windowID);
    }
}

static void handle_edge_drag_switch(uint32_t windowID, ISSDirection direction) {
    release_carry_elevation();
    ISSSpaceSnapshot snap;
    if (!load_space_snapshot(&snap, true, NULL)) {
        return;
    }
    if (iss_should_block_switch(&snap.info, direction)) {
        release_space_snapshot(&snap);
        return;
    }

    unsigned int current = effective_index(&snap.info);
    unsigned int target = (direction == ISSDirectionLeft) ? (current - 1) : (current + 1);
    if (target >= snap.spaceIDCount || snap.spaceTypes[target] != 0 || snap.spaceIDs[target] == 0) {
        release_space_snapshot(&snap);
        return;
    }

    // Always play a visible slide animation for horizontal edge-drag even when
    // global Animation Speed is Instant, so you can see where you moved.
    double edgeVelocity = (gestureSpeed >= kInstantSpeedThreshold) ? 50.0 : gestureSpeed;
    CGSSpaceID sourceSpace = snap.currentSpaceID;
    CGSSpaceID targetSpace = snap.spaceIDs[target];

    if (iss_bridged_pin_available() && snap.displayIDRef != NULL &&
        sourceSpace != 0 && sourceSpace != targetSpace) {
        CFNumberRef srcNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &sourceSpace);
        CFNumberRef dstNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &targetSpace);
        CFArrayRef removeSpaces = CFArrayCreate(NULL, (const void **)&srcNum, 1, &kCFTypeArrayCallBacks);
        CFArrayRef addedSpaces = CFArrayCreate(NULL, (const void **)&dstNum, 1, &kCFTypeArrayCallBacks);
        CFRelease(srcNum);
        CFRelease(dstNum);

        bool pinned = iss_bridged_add_window_to_spaces(windowID, addedSpaces, snap.displayIDRef);
        if (pinned) {
            cancel_pending_focus();
            iss_cancel_window_transfer();
            if (iss_perform_switch_gesture(direction, edgeVelocity)) {
                lastSwitchWasSync = false;
                transfer = (WindowTransfer){
                    windowID,
                    target,
                    targetSpace,
                    CFRetain(snap.displayIDRef),
                    now_ns(),
                    sourceSpace,
                    CFRetain(removeSpaces),
                    CFRetain(addedSpaces),
                    false
                };
                start_transfer_timer();
                set_prediction(snap.info.displayID, target);
                iss_drag_mark_window_moved(windowID);
                if (switchCallback) { switchCallback(target); }
            } else {
                iss_bridged_remove_window_from_spaces(windowID, addedSpaces);
            }
            CFRelease(removeSpaces);
            CFRelease(addedSpaces);
            release_space_snapshot(&snap);
            return;
        }
        CFRelease(removeSpaces);
        CFRelease(addedSpaces);
    }

    char displayKey[128];
    memcpy(displayKey, snap.info.displayID, sizeof(displayKey));
    release_space_snapshot(&snap);

    if (!move_window_to_space_index(windowID, target)) {
        return;
    }

    cancel_pending_focus();
    if (iss_perform_switch_gesture(direction, edgeVelocity)) {
        lastSwitchWasSync = false;
        set_prediction(displayKey, target);
        iss_drag_mark_window_moved(windowID);
        if (switchCallback) { switchCallback(target); }
    }
}

bool iss_move_window_to_index(uint32_t windowID, unsigned int targetIndex, bool followWindow) {
    iss_cancel_window_transfer();
    cancel_pending_focus();
    return perform_window_move(windowID, targetIndex, followWindow, followWindow);
}

void iss_set_edge_drag_enabled(bool enabled) {
    iss_drag_set_edge_enabled(enabled);
}

void iss_set_top_edge_mission_control_enabled(bool enabled) {
    iss_drag_set_top_edge_enabled(enabled);
}

void iss_set_carry_held_window_enabled(bool enabled) {
    iss_drag_set_carry_enabled(enabled);
}

static void minimize_windows_for_pid(pid_t pid, const uint32_t *windowIDs, size_t count) {
    AXGetWindowFn getWindow = resolve_ax_get_window();
    if (!getWindow || pid <= 0 || !windowIDs || count == 0) {
        return;
    }

    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) {
        return;
    }
    AXUIElementSetMessagingTimeout(app, 0.25f);

    CFArrayRef windows = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, (CFTypeRef *)&windows) == kAXErrorSuccess &&
        windows && CFGetTypeID(windows) == CFArrayGetTypeID()) {
        CFIndex axCount = CFArrayGetCount(windows);
        for (CFIndex i = 0; i < axCount; i++) {
            AXUIElementRef win = (AXUIElementRef)CFArrayGetValueAtIndex(windows, i);
            uint32_t wid = 0;
            if (getWindow(win, &wid) != kAXErrorSuccess || wid == 0) {
                continue;
            }
            for (size_t j = 0; j < count; j++) {
                if (windowIDs[j] == wid) {
                    AXUIElementSetAttributeValue(win, kAXMinimizedAttribute, kCFBooleanTrue);
                    break;
                }
            }
        }
    }
    if (windows) {
        CFRelease(windows);
    }
    CFRelease(app);
}

typedef struct {
    pid_t pid;
    CFMutableArrayRef allWindowNums;
    CFMutableArrayRef onscreenWindowNums;
} ISSHideAppEntry;

bool iss_hide_others_in_current_space(pid_t frontmostPid,
                                      ISSPidCheckCallback isRegularApp,
                                      ISSHideAppCallback hideApp) {
    release_carry_elevation();
    if (!cgs_symbols_available() || &CGSCopySpacesForWindows == NULL || !hideApp) {
        return false;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        return false;
    }

    // Prefer the space containing the currently focused window (handles multi-monitor accurately),
    // falling back to the global active space.
    CGSSpaceID currentSpaceID = 0;
    uint32_t focusedWinID = iss_focused_window_id();
    if (focusedWinID != 0) {
        CFNumberRef winNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &focusedWinID);
        CFArrayRef winArr = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
        CFRelease(winNum);
        CFArrayRef winSpaces = CGSCopySpacesForWindows(connection, 0x7, winArr);
        CFRelease(winArr);
        if (winSpaces) {
            if (CFArrayGetCount(winSpaces) == 1) {
                CFNumberRef spNum = (CFNumberRef)CFArrayGetValueAtIndex(winSpaces, 0);
                if (spNum && CFGetTypeID(spNum) == CFNumberGetTypeID()) {
                    CFNumberGetValue(spNum, kCFNumberSInt64Type, &currentSpaceID);
                }
            }
            CFRelease(winSpaces);
        }
    }
    if (currentSpaceID == 0) {
        currentSpaceID = CGSGetActiveSpace(connection);
    }
    if (currentSpaceID == 0) {
        return false;
    }

    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!windowList) {
        return false;
    }

    const pid_t selfPid = getpid();
    ISSHideAppEntry entries[128];
    size_t entryCount = 0;
    pid_t rejectedPids[256];
    size_t rejectedCount = 0;

    // Pass 1: group valid windows per regular app with zero CGSCopySpacesForWindows IPC.
    CFIndex totalWins = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < totalWins; i++) {
        CFDictionaryRef winDict = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        if (!winDict || CFGetTypeID(winDict) != CFDictionaryGetTypeID()) continue;

        CFNumberRef ownerPidNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowOwnerPID);
        int ownerPidInt = 0;
        if (!ownerPidNum || !CFNumberGetValue(ownerPidNum, kCFNumberIntType, &ownerPidInt)) continue;
        pid_t ownerPid = (pid_t)ownerPidInt;
        if (ownerPid <= 0 || ownerPid == frontmostPid || ownerPid == selfPid) continue;

        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowLayer);
        int layer = -1;
        if (!layerNum || !CFNumberGetValue(layerNum, kCFNumberIntType, &layer) || layer != 0) continue;

        CFNumberRef alphaNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowAlpha);
        if (alphaNum && CFGetTypeID(alphaNum) == CFNumberGetTypeID()) {
            double alpha = 1.0;
            if (CFNumberGetValue(alphaNum, kCFNumberDoubleType, &alpha) && alpha <= 0.0) continue;
        }

        CFDictionaryRef boundsDict = (CFDictionaryRef)CFDictionaryGetValue(winDict, kCGWindowBounds);
        if (boundsDict && CFGetTypeID(boundsDict) == CFDictionaryGetTypeID()) {
            CGRect bounds = CGRectZero;
            if (CGRectMakeWithDictionaryRepresentation(boundsDict, &bounds)) {
                if (bounds.size.width < 10.0 || bounds.size.height < 10.0) continue;
            }
        }

        CFNumberRef winNum = (CFNumberRef)CFDictionaryGetValue(winDict, kCGWindowNumber);
        uint32_t wid = 0;
        if (!winNum || !CFNumberGetValue(winNum, kCFNumberSInt32Type, &wid) || wid == 0) continue;

        // Skip PIDs already known to be non-regular apps.
        bool rejected = false;
        for (size_t r = 0; r < rejectedCount; r++) {
            if (rejectedPids[r] == ownerPid) {
                rejected = true;
                break;
            }
        }
        if (rejected) continue;

        // Check if this window is onscreen (visible, un-minimized, un-hidden)
        bool isOnscreen = false;
        CFBooleanRef onscreenVal = (CFBooleanRef)CFDictionaryGetValue(winDict, kCGWindowIsOnscreen);
        if (onscreenVal && CFGetTypeID(onscreenVal) == CFBooleanGetTypeID()) {
            isOnscreen = CFBooleanGetValue(onscreenVal);
        }

        // Find or allocate entry for ownerPid
        ISSHideAppEntry *entry = NULL;
        for (size_t e = 0; e < entryCount; e++) {
            if (entries[e].pid == ownerPid) {
                entry = &entries[e];
                break;
            }
        }
        if (!entry) {
            if (isRegularApp && !isRegularApp(ownerPid)) {
                if (rejectedCount < 256) {
                    rejectedPids[rejectedCount++] = ownerPid;
                }
                continue;
            }
            if (entryCount >= 128) continue;
            CFMutableArrayRef allWindowNums = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
            CFMutableArrayRef onscreenWindowNums = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
            if (!allWindowNums || !onscreenWindowNums) {
                if (allWindowNums) CFRelease(allWindowNums);
                if (onscreenWindowNums) CFRelease(onscreenWindowNums);
                continue;
            }
            entry = &entries[entryCount++];
            entry->pid = ownerPid;
            entry->allWindowNums = allWindowNums;
            entry->onscreenWindowNums = onscreenWindowNums;
        }

        CFArrayAppendValue(entry->allWindowNums, winNum);
        if (isOnscreen) {
            CFArrayAppendValue(entry->onscreenWindowNums, winNum);
        }
    }
    CFRelease(windowList);

    // Pass 2: batch-query each app's window spaces once, and only drill into
    // individual onscreen windows when the app spans multiple spaces.
    for (size_t e = 0; e < entryCount; e++) {
        ISSHideAppEntry *entry = &entries[e];
        CFIndex onscreenCount = CFArrayGetCount(entry->onscreenWindowNums);
        if (onscreenCount == 0) {
            continue;
        }

        CFArrayRef winSpaces = CGSCopySpacesForWindows(connection, 0x7, entry->allWindowNums);
        if (!winSpaces) {
            continue;
        }

        bool hasCurrent = false;
        bool hasOther = false;
        CFIndex spCount = CFArrayGetCount(winSpaces);
        for (CFIndex s = 0; s < spCount; s++) {
            CFNumberRef spNum = (CFNumberRef)CFArrayGetValueAtIndex(winSpaces, s);
            CGSSpaceID sid = 0;
            if (spNum && CFGetTypeID(spNum) == CFNumberGetTypeID() &&
                CFNumberGetValue(spNum, kCFNumberSInt64Type, &sid)) {
                if (sid == currentSpaceID) {
                    hasCurrent = true;
                } else {
                    hasOther = true;
                }
                if (hasCurrent && hasOther) {
                    break;
                }
            }
        }
        CFRelease(winSpaces);

        if (!hasCurrent) {
            continue;
        }
        if (!hasOther) {
            hideApp(entry->pid);
            continue;
        }

        uint32_t toMinimize[64];
        size_t toMinimizeCount = 0;
        for (CFIndex w = 0; w < onscreenCount && toMinimizeCount < 64; w++) {
            CFNumberRef winNum = (CFNumberRef)CFArrayGetValueAtIndex(entry->onscreenWindowNums, w);
            CFArrayRef singleArr = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
            if (!singleArr) continue;
            CFArrayRef singleSpaces = CGSCopySpacesForWindows(connection, 0x7, singleArr);
            CFRelease(singleArr);
            if (!singleSpaces) continue;

            bool onCurrent = false;
            bool onOther = false;
            CFIndex singleSpCount = CFArrayGetCount(singleSpaces);
            for (CFIndex s = 0; s < singleSpCount; s++) {
                CFNumberRef spNum = (CFNumberRef)CFArrayGetValueAtIndex(singleSpaces, s);
                CGSSpaceID sid = 0;
                if (spNum && CFGetTypeID(spNum) == CFNumberGetTypeID() &&
                    CFNumberGetValue(spNum, kCFNumberSInt64Type, &sid)) {
                    if (sid == currentSpaceID) {
                        onCurrent = true;
                    } else {
                        onOther = true;
                    }
                    if (onCurrent && onOther) {
                        break;
                    }
                }
            }
            CFRelease(singleSpaces);

            if (onCurrent && !onOther) {
                uint32_t wid = 0;
                if (CFNumberGetValue(winNum, kCFNumberSInt32Type, &wid) && wid != 0) {
                    toMinimize[toMinimizeCount++] = wid;
                }
            }
        }
        if (toMinimizeCount > 0) {
            minimize_windows_for_pid(entry->pid, toMinimize, toMinimizeCount);
        }
    }

    for (size_t e = 0; e < entryCount; e++) {
        CFRelease(entries[e].allWindowNums);
        CFRelease(entries[e].onscreenWindowNums);
    }

    return true;
}
