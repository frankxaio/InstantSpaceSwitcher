#include "include/ISS.h"
#include "bridged_ops.h"
#include "event_serialize.h"
#include "window_drag.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGEventTypes.h>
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

extern CFArrayRef CGSCopyManagedDisplaySpaces(CGSConnectionID connection, CFStringRef display) __attribute__((weak_import));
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

// Swipe override state
static bool swipeOverrideEnabled = false;
static bool swipeTracking = false;
static bool swipeFired = false;

// Our macOS 27 swipes re-enter the tap with sourcePid == 0, so count them out instead
static unsigned int syntheticEventsToPassThrough = 0;

// Gesture speed state
static double gestureSpeed = 2000.0;

static ISSSwitchCallback switchCallback = NULL;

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

static bool extract_space_info_from_display(CFDictionaryRef displayDict,
                                            CGSSpaceID activeSpace,
                                            bool hasActiveSpace,
                                            ISSSpaceInfo *outInfo);
static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay);
static bool iss_perform_switch_gesture(ISSDirection direction, double velocity);
static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction);
static bool move_window_to_space_index(uint32_t windowID, unsigned int targetIndex);
static bool perform_window_move(uint32_t windowID, unsigned int targetIndex, bool follow, bool focusNow);
static void schedule_focus_window(uint32_t windowID, unsigned int targetIndex, CGSSpaceID space);
static void cancel_pending_focus(void);
static void handle_edge_drag_switch(uint32_t windowID, ISSDirection direction);
static void handle_drag_release_focus(uint32_t windowID);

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
        if (globalTap) CGEventTapEnable(globalTap, true);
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

    if (syntheticEventsToPassThrough > 0 &&
        (eventType == kCGSEventDockControl || eventType == kCGSEventGesture)) {
        syntheticEventsToPassThrough--;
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
                    iss_switch(dir);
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
                    iss_switch(dir);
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

static bool extract_space_info_from_display(CFDictionaryRef displayDict,
                                            CGSSpaceID activeSpace,
                                            bool hasActiveSpace,
                                            ISSSpaceInfo *outInfo) {
    if (!displayDict || !outInfo) {
        return false;
    }

    memset(outInfo->displayID, 0, sizeof(outInfo->displayID));
    CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
    if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID()) {
        CFStringGetCString(identifier, outInfo->displayID, sizeof(outInfo->displayID), kCFStringEncodingUTF8);
    }

    const void *spacesValue = CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
    if (!spacesValue || CFGetTypeID(spacesValue) != CFArrayGetTypeID()) {
        return false;
    }

    // Try to get current space from display dict (more accurate per-display)
    CGSSpaceID displayActiveSpace = 0;
    const void *currentSpaceValue = CFDictionaryGetValue(displayDict, CFSTR("Current Space"));
    if (currentSpaceValue && CFGetTypeID(currentSpaceValue) == CFDictionaryGetTypeID()) {
        CFDictionaryRef currentSpaceDict = (CFDictionaryRef)currentSpaceValue;
        CFNumberRef currentSpaceID = (CFNumberRef)CFDictionaryGetValue(currentSpaceDict, CFSTR("id64"));
        if (currentSpaceID && CFGetTypeID(currentSpaceID) == CFNumberGetTypeID()) {
            CFNumberGetValue(currentSpaceID, kCFNumberSInt64Type, &displayActiveSpace);
        }
    }
    
    // Use display-specific active space if available, otherwise use global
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
            if (!foundActive && hasTargetActiveSpace && candidate == targetActiveSpace) {
                activeIndex = totalSpaces;
                foundActive = true;
            }
            totalSpaces++;
        }
    }

    if (totalSpaces == 0 || (hasTargetActiveSpace && !foundActive)) {
        return false;
    }

    outInfo->spaceCount = totalSpaces;
    outInfo->currentIndex = foundActive ? activeIndex : 0;
    return true;
}

static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay) {
    if (!cgs_symbols_available()) {
        fprintf(stderr, "ISS: required CGS symbols missing\n");
        return false;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        fprintf(stderr, "ISS: CGSMainConnectionID returned 0\n");
        return false;
    }

    CGSSpaceID activeSpace = 0;
    bool hasActiveSpace = false;
    if (&CGSGetActiveSpace != NULL) {
        activeSpace = CGSGetActiveSpace(connection);
        if (activeSpace != 0) {
            hasActiveSpace = true;
        } else {
            fprintf(stderr, "ISS: CGSGetActiveSpace returned 0\n");
            return false;
        }
    }

    // Get display identifier based on mode
    CFStringRef activeDisplayIdentifier = NULL;
    
    if (useCursorDisplay) {
        // Get display where cursor is located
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
    } else {
        // Get menubar display
        if (&CGSCopyActiveMenuBarDisplayIdentifier != NULL) {
            activeDisplayIdentifier = CGSCopyActiveMenuBarDisplayIdentifier(connection);
        }
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, activeDisplayIdentifier);
    if (!displays && activeDisplayIdentifier) {
        displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    }
    if (!displays) {
        if (activeDisplayIdentifier) {
            CFRelease(activeDisplayIdentifier);
        }
        return false;
    }

    const CFIndex displayCount = CFArrayGetCount(displays);
    CFDictionaryRef targetDisplay = NULL;
    CFDictionaryRef fallbackDisplay = NULL;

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

    bool success = false;
    if (targetDisplay) {
        success = extract_space_info_from_display(targetDisplay, activeSpace, hasActiveSpace, info);
    }

    if (activeDisplayIdentifier) {
        CFRelease(activeDisplayIdentifier);
    }
    CFRelease(displays);

    return success;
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
    CGEventSetDoubleValueField(ev, kCGEventSourceUnixProcessIDAlias, (double)mach_absolute_time());
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipePositionX, 0.1);
    // Match FasterSwiper: only the Ended event carries velocity.
    if (phase == kCGSGesturePhaseEnded) {
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, velocity);
    }

    CGEventRef augmented = iss_augment_dock_swipe_event(ev);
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

    if (globalTap) {
        syntheticEventsToPassThrough += 2;
    }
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

/// Returns true when App Exposé is active (1-2 layer-20 windows)
/// This heuristic is empirical and may not work in all cases.
bool iss_is_expose_active(void) {
    if (!overlayDetectionEnabled) return false;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = iss_is_expose_detected_in_window_list(windowList);
    CFRelease(windowList);
    return result;
}

/// Returns true when Mission Control is active (3+ layer-20 windows)
/// This heuristic is empirical and may not work in all cases.
bool iss_is_mission_control_active(void) {
    if (!overlayDetectionEnabled) return false;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = iss_is_mission_control_detected_in_window_list(windowList);
    CFRelease(windowList);
    return result;
}

void iss_set_overlay_detection_enabled(bool enabled) {
    overlayDetectionEnabled = enabled;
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
    CGEventTapEnable(globalTap, true);

    if (iss_bridged_available()) {
        iss_drag_tracker_start(handle_edge_drag_switch, handle_drag_release_focus);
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
    iss_drag_tracker_stop();
    syntheticEventsToPassThrough = 0;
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

static bool switch_to_target(const ISSSpaceInfo *info, unsigned int currentIndex,
                             unsigned int targetIndex, bool allowCarry) {
    if (targetIndex >= info->spaceCount) return false;
    if (currentIndex == targetIndex) return true;
    iss_cancel_window_transfer();
    cancel_pending_focus();

    uint32_t carriedWindow = allowCarry ? iss_drag_get_carried_window() : 0;
    if (carriedWindow != 0 && gestureSpeed >= kInstantSpeedThreshold &&
        iss_bridged_space_switch_available() &&
        perform_window_move(carriedWindow, targetIndex, true, false)) {
        iss_drag_mark_window_moved(carriedWindow);
        return true;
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

    set_prediction(info->displayID, targetIndex);
    if (didMoveCarried) {
        iss_drag_mark_window_moved(carriedWindow);
    }
    if (switchCallback) { switchCallback(targetIndex); }
    return true;
}

bool iss_switch(ISSDirection direction) {
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        return iss_perform_switch_gesture(direction, gestureSpeed);
    }
    unsigned int current = effective_index(&info);
    if (direction == ISSDirectionLeft && current == 0) return false;
    unsigned int target = direction == ISSDirectionLeft ? current - 1 : current + 1;
    return switch_to_target(&info, current, target, true);
}

bool iss_switch_to_index(unsigned int targetIndex) {
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) return false;
    return switch_to_target(&info, effective_index(&info), targetIndex, true);
}

void iss_set_swipe_override(bool enabled) {
    swipeOverrideEnabled = enabled;
    if (!enabled) {
        swipeTracking = false;
        swipeFired = false;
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

    // Resolve the display where the cursor currently is (matching iss_switch_to_index)
    CFStringRef activeDisplayIdentifier = NULL;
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

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, activeDisplayIdentifier);
    if (!displays && activeDisplayIdentifier) {
        displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    }
    if (!displays) {
        if (activeDisplayIdentifier) CFRelease(activeDisplayIdentifier);
        return false;
    }

    CFDictionaryRef targetDisplay = NULL;
    CFDictionaryRef fallbackDisplay = NULL;
    CFIndex displayCount = CFArrayGetCount(displays);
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

static bool focus_window_by_id(uint32_t windowID) {
    AXGetWindowFn getWindow = resolve_ax_get_window();
    if (!getWindow || windowID == 0) {
        return false;
    }

    pid_t pid = 0;
    CFArrayRef info = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, windowID);
    if (info && CFArrayGetCount(info) > 0) {
        CFDictionaryRef win = (CFDictionaryRef)CFArrayGetValueAtIndex(info, 0);
        CFNumberRef owner = (CFNumberRef)CFDictionaryGetValue(win, kCGWindowOwnerPID);
        if (owner && CFDictionaryGetValue(win, kCGWindowIsOnscreen) == kCFBooleanTrue) {
            CFNumberGetValue(owner, kCFNumberIntType, &pid);
        }
    }
    if (info) {
        CFRelease(info);
    }
    if (pid <= 0) {
        return false;
    }

    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) {
        return false;
    }
    AXUIElementSetMessagingTimeout(app, 0.05f);
    bool focused = false;

    CFArrayRef windows = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, (CFTypeRef *)&windows) == kAXErrorSuccess &&
        windows && CFGetTypeID(windows) == CFArrayGetTypeID()) {
        for (CFIndex i = 0; i < CFArrayGetCount(windows); i++) {
            AXUIElementRef win = (AXUIElementRef)CFArrayGetValueAtIndex(windows, i);
            uint32_t candidate = 0;
            if (getWindow(win, &candidate) == kAXErrorSuccess && candidate == windowID) {
                AXUIElementSetMessagingTimeout(win, 0.05f);
                AXError raised = AXUIElementPerformAction(win, kAXRaiseAction);
                AXUIElementSetAttributeValue(win, kAXMainAttribute, kCFBooleanTrue);
                AXError activated = AXUIElementSetAttributeValue(app, kAXFrontmostAttribute, kCFBooleanTrue);
                focused = raised == kAXErrorSuccess && activated == kAXErrorSuccess;
                break;
            }
        }
    }
    if (windows) {
        CFRelease(windows);
    }
    CFRelease(app);
    return focused;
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
    if (!focusTimer) return false;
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

static bool focus_target_visible(void) {
    // Drag release has only an index. Followed moves have the exact Space ID.
    bool shown;
    if (focusSpace && read_space_visibility(focusSpace, &shown)) return shown;
    ISSSpaceInfo info;
    return iss_get_space_info(&info) && info.currentIndex == focusTarget;
}

void iss_try_pending_focus(void) {
    if (iss_window_focus_pending() && focus_target_visible() && focus_window_by_id(focusWindowID)) {
        cancel_pending_focus();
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
typedef struct {
    uint32_t windowID;
    unsigned int index;
    CGSSpaceID space;
    CFStringRef display;
    uint64_t started;
} WindowTransfer;

static WindowTransfer transfer;

void iss_cancel_window_transfer(void) {
    if (transfer.display) CFRelease(transfer.display);
    transfer = (WindowTransfer){0};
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

static bool perform_window_move(uint32_t windowID, unsigned int targetIndex, bool follow, bool focusNow) {
    if (windowID == 0 || !iss_bridged_available() || !cgs_symbols_available()) {
        return false;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        return false;
    }

    // Check which space the window currently lives on
    CGSSpaceID windowSpaceID = 0;
    if (&CGSCopySpacesForWindows != NULL) {
        CFNumberRef winNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
        CFArrayRef winArr = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
        CFRelease(winNum);
        CFArrayRef winSpaces = CGSCopySpacesForWindows(connection, 0x7, winArr);
        CFRelease(winArr);
        if (winSpaces) {
            if (CFArrayGetCount(winSpaces) > 0) {
                CFNumberRef spNum = (CFNumberRef)CFArrayGetValueAtIndex(winSpaces, 0);
                if (spNum && CFGetTypeID(spNum) == CFNumberGetTypeID()) {
                    CFNumberGetValue(spNum, kCFNumberSInt64Type, &windowSpaceID);
                }
            }
            CFRelease(winSpaces);
        }
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    if (!displays) {
        return false;
    }

    CFDictionaryRef targetDisplay = NULL;
    CFIndex displayCount = CFArrayGetCount(displays);
    if (windowSpaceID != 0) {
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
                    CFNumberGetValue(idNum, kCFNumberSInt64Type, &cid) && cid == windowSpaceID) {
                    targetDisplay = displayDict;
                    break;
                }
            }
        }
    }
    if (!targetDisplay && displayCount > 0) {
        targetDisplay = (CFDictionaryRef)CFArrayGetValueAtIndex(displays, 0);
    }

    CGSSpaceID targetSpaceID = 0;
    int targetSpaceType = 0;
    bool foundTarget = false;
    CFMutableArrayRef displaySpaceIDs = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

    if (targetDisplay) {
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
                CFNumberRef val = CFNumberCreate(NULL, kCFNumberSInt64Type, &cid);
                CFArrayAppendValue(displaySpaceIDs, val);
                CFRelease(val);
                if (idx == targetIndex) {
                    targetSpaceID = cid;
                    CFNumberRef typeNum = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("type"));
                    if (typeNum && CFGetTypeID(typeNum) == CFNumberGetTypeID()) {
                        CFNumberGetValue(typeNum, kCFNumberIntType, &targetSpaceType);
                    }
                    foundTarget = true;
                }
                idx++;
            }
        }
    }

    // Validate before switching. Dragging and move-only shortcuts still
    // transfer immediately, without changing the active Space.
    bool success = false;
    if (foundTarget && targetSpaceID && targetSpaceType == 0) {
        if (windowSpaceID == targetSpaceID) {
            success = true;
        } else if (!follow) {
            success = iss_bridged_move_window(windowID, targetSpaceID);
        } else {
            CFStringRef display = CFDictionaryGetValue(targetDisplay, CFSTR("Display Identifier"));
            if (display && CFGetTypeID(display) == CFStringGetTypeID() &&
                gestureSpeed >= kInstantSpeedThreshold &&
                iss_bridged_space_switch_available()) {
                cancel_pending_focus();
                if (iss_bridged_move_window_and_activate_space(windowID, display, targetSpaceID, displaySpaceIDs)) {
                    char displayKey[128] = {0};
                    CFStringGetCString(display, displayKey, sizeof(displayKey), kCFStringEncodingUTF8);
                    lastGestureTime = now_ns();
                    set_prediction(displayKey, targetIndex);
                    if (focusNow) {
                        schedule_focus_window(windowID, targetIndex, targetSpaceID);
                    }
                    if (switchCallback) { switchCallback(targetIndex); }
                    success = true;
                }
            } else {
                ISSSpaceInfo info;
                if (display && CFGetTypeID(display) == CFStringGetTypeID() &&
                    iss_get_space_info(&info)) {
                    CFStringRef cursorDisplay = CFStringCreateWithCString(NULL, info.displayID, kCFStringEncodingUTF8);
                    if (CFEqual(cursorDisplay, display) &&
                        iss_bridged_move_window(windowID, targetSpaceID) &&
                        switch_to_target(&info, effective_index(&info), targetIndex, false)) {
                        schedule_focus_window(windowID, targetIndex, targetSpaceID);
                        success = true;
                    }
                    CFRelease(cursorDisplay);
                }
            }
        }
    }
    CFRelease(displaySpaceIDs);
    CFRelease(displays);
    return success;
}

static bool move_window_to_space_index(uint32_t windowID, unsigned int targetIndex) {
    return perform_window_move(windowID, targetIndex, false, false);
}

static void handle_drag_release_focus(uint32_t windowID) {
    ISSSpaceInfo info;
    if (iss_get_space_info(&info)) {
        schedule_focus_window(windowID, effective_index(&info), 0);
    } else {
        focus_window_by_id(windowID);
    }
}

static void handle_edge_drag_switch(uint32_t windowID, ISSDirection direction) {
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        return;
    }
    if (iss_should_block_switch(&info, direction)) {
        return;
    }

    unsigned int current = effective_index(&info);
    unsigned int target = (direction == ISSDirectionLeft) ? (current - 1) : (current + 1);

    if (!move_window_to_space_index(windowID, target)) {
        return;
    }

    cancel_pending_focus();
    // Always play a visible slide animation for horizontal edge-drag even when
    // global Animation Speed is Instant, so you can see where you moved.
    double edgeVelocity = (gestureSpeed >= kInstantSpeedThreshold) ? 50.0 : gestureSpeed;
    if (iss_perform_switch_gesture(direction, edgeVelocity)) {
        set_prediction(info.displayID, target);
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
    bool hasCurrentSpaceWindow;
    bool hasOtherSpaceWindow;
    uint32_t currentSpaceWindows[64];
    size_t currentSpaceWindowCount;
} ISSHideAppEntry;

bool iss_hide_others_in_current_space(pid_t frontmostPid,
                                      ISSPidCheckCallback isRegularApp,
                                      ISSHideAppCallback hideApp) {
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
            if (isRegularApp && !isRegularApp(ownerPid)) continue;
            if (entryCount >= 128) continue;
            entry = &entries[entryCount++];
            memset(entry, 0, sizeof(*entry));
            entry->pid = ownerPid;
        }

        CFArrayRef winArr = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
        CFArrayRef winSpaces = CGSCopySpacesForWindows(connection, 0x7, winArr);
        CFRelease(winArr);
        if (!winSpaces) continue;

        bool onCurrent = false;
        bool onOther = false;
        CFIndex spCount = CFArrayGetCount(winSpaces);
        for (CFIndex s = 0; s < spCount; s++) {
            CFNumberRef spNum = (CFNumberRef)CFArrayGetValueAtIndex(winSpaces, s);
            CGSSpaceID sid = 0;
            if (spNum && CFGetTypeID(spNum) == CFNumberGetTypeID() &&
                CFNumberGetValue(spNum, kCFNumberSInt64Type, &sid)) {
                if (sid == currentSpaceID) {
                    onCurrent = true;
                } else {
                    onOther = true;
                }
            }
        }
        CFRelease(winSpaces);

        if (onOther) {
            entry->hasOtherSpaceWindow = true;
        }
        if (onCurrent && !onOther && isOnscreen) {
            entry->hasCurrentSpaceWindow = true;
            if (entry->currentSpaceWindowCount < 64) {
                entry->currentSpaceWindows[entry->currentSpaceWindowCount++] = wid;
            }
        }
    }
    CFRelease(windowList);

    for (size_t e = 0; e < entryCount; e++) {
        if (!entries[e].hasCurrentSpaceWindow) {
            continue;
        }
        if (!entries[e].hasOtherSpaceWindow) {
            hideApp(entries[e].pid);
        } else {
            minimize_windows_for_pid(entries[e].pid,
                                     entries[e].currentSpaceWindows,
                                     entries[e].currentSpaceWindowCount);
        }
    }

    return true;
}
