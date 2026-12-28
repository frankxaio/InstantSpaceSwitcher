// Standalone tests. From the project root:
// clang -ISources/ISS Tests/Native/SwitchTests.c Sources/ISS/{bridged_ops,event_serialize,window_drag}.c -framework AppKit -framework ApplicationServices -framework IOKit -o /tmp/iss-switch-tests
#include <ApplicationServices/ApplicationServices.h>
#include <assert.h>
#include "window_drag.h"
#include "bridged_ops.h"

static unsigned int posts, carryChecks, moves, removes, carryReleases, syncActivates;
static uint64_t activeSpace, visibleSpace, visibleSpace2;
static uint64_t lastRemovedSpace, lastCarrySpace, lastActivatedSpace;
static uint32_t lastCarryWin;
static bool lastCarryDestroy;
static unsigned int currentQueries;
static bool fakeBridgedSwitchAvailable = false;
static bool fakeRaiseTimeout = false;
static bool fake_bridged_space_switch_available(void) {
    return fakeBridgedSwitchAvailable;
}
static bool record_activate_space(uint64_t currentDisplaySpaceID,
                                  CFStringRef displayID,
                                  uint64_t spaceID,
                                  const uint64_t *displaySpaceIDs,
                                  size_t displaySpaceCount) {
    (void)currentDisplaySpaceID;
    (void)displayID;
    (void)displaySpaceIDs;
    (void)displaySpaceCount;
    lastActivatedSpace = spaceID;
    syncActivates++;
    return true;
}
static AXError fake_ax_set_timeout(AXUIElementRef element, float timeoutInSeconds) {
    if (fakeRaiseTimeout) {
        (void)element;
        (void)timeoutInSeconds;
        return kAXErrorSuccess;
    }
    return AXUIElementSetMessagingTimeout(element, timeoutInSeconds);
}
static AXError fake_ax_perform_action(AXUIElementRef element, CFStringRef action) {
    if (fakeRaiseTimeout) {
        (void)element;
        (void)action;
        return kAXErrorCannotComplete;
    }
    return AXUIElementPerformAction(element, action);
}
static AXError fake_ax_set_attr(AXUIElementRef element, CFStringRef attr, CFTypeRef value) {
    if (fakeRaiseTimeout) {
        (void)element;
        (void)attr;
        (void)value;
        return kAXErrorCannotComplete;
    }
    return AXUIElementSetAttributeValue(element, attr, value);
}
static bool record_move(uint32_t window, uint64_t space) {
    assert(window == 42 && space == 30 && (visibleSpace ? visibleSpace : activeSpace) == 30);
    moves++;
    return true;
}
static bool record_remove(uint32_t window, CFArrayRef spaces) {
    assert(window == 42 && spaces != NULL && CFArrayGetCount(spaces) == 1);
    CFNumberRef num = (CFNumberRef)CFArrayGetValueAtIndex(spaces, 0);
    uint64_t sid = 0;
    assert(num && CFNumberGetValue(num, kCFNumberSInt64Type, &sid));
    lastRemovedSpace = sid;
    removes++;
    return true;
}
static void record_carry_release(uint32_t window, uint64_t space, bool destroy) {
    lastCarryWin = window;
    lastCarrySpace = space;
    lastCarryDestroy = destroy;
    carryReleases++;
}
static void count_post(CGEventTapLocation tap, CGEventRef event);
static uint32_t no_carry(void) { carryChecks++; return 0; }

// Exercise the internal switching logic without posting events or moving windows.
#define CGEventPost count_post
#define CGSCopySpaces fake_visible_spaces
#define CGSManagedDisplayGetCurrentSpace fake_current
#define iss_bridged_move_window record_move
#define iss_bridged_remove_window_from_spaces record_remove
#define iss_bridged_carry_space_release record_carry_release
#define iss_bridged_space_switch_available fake_bridged_space_switch_available
#define iss_bridged_activate_space record_activate_space
#define AXUIElementSetMessagingTimeout fake_ax_set_timeout
#define AXUIElementPerformAction fake_ax_perform_action
#define AXUIElementSetAttributeValue fake_ax_set_attr
#define CGEventSourceSecondsSinceLastEventType(state, event) 10.0
#define iss_drag_get_carried_window no_carry
#include "ISS.c"

CFArrayRef fake_visible_spaces(int32_t connection, int mask) {
    assert(mask == 0x5);
    if (!visibleSpace) return NULL;
    uint64_t otherDisplay = 99;
    CFNumberRef ids[3];
    CFIndex count = 0;
    ids[count++] = CFNumberCreate(NULL, kCFNumberSInt64Type, &otherDisplay);
    ids[count++] = CFNumberCreate(NULL, kCFNumberSInt64Type, &visibleSpace);
    if (visibleSpace2) {
        ids[count++] = CFNumberCreate(NULL, kCFNumberSInt64Type, &visibleSpace2);
    }
    CFArrayRef spaces = CFArrayCreate(NULL, (const void **)ids, count, &kCFTypeArrayCallBacks);
    for (CFIndex i = 0; i < count; i++) {
        CFRelease(ids[i]);
    }
    return spaces;
}

uint64_t fake_current(int32_t connection, CFStringRef display) {
    assert(CFEqual(display, CFSTR("display")));
    currentQueries++;
    return activeSpace;
}

static void count_post(CGEventTapLocation tap, CGEventRef event) {
    assert(tap == kCGSessionEventTap);
    int64_t type = CGEventGetIntegerValueField(event, kCGSEventTypeField);
    if (posts % 2 == 0) {
        assert(type == kCGSEventDockControl);
        int64_t phase = CGEventGetIntegerValueField(event, kCGEventGesturePhase);
        assert(phase == (1 << ((posts / 2) % 3)));
        double progress = CGEventGetDoubleValueField(event, kCGEventGestureSwipeProgress);
        double velocity = CGEventGetDoubleValueField(event, kCGEventGestureSwipeVelocityX);
        assert(progress != 0);
        if (phase == kCGSGesturePhaseEnded) {
            assert(velocity * progress > 0);
        } else {
            assert(velocity == 0);
        }
    } else {
        assert(type == kCGSEventGesture);
    }
    posts++;
}

static CFArrayRef make_window_list(const char *const *owners, const int *layers, size_t count) {
    CFMutableArrayRef arr = CFArrayCreateMutable(NULL, (CFIndex)count, &kCFTypeArrayCallBacks);
    for (size_t i = 0; i < count; i++) {
        CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
            NULL, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFStringRef owner = CFStringCreateWithCString(NULL, owners[i], kCFStringEncodingUTF8);
        CFNumberRef layer = CFNumberCreate(NULL, kCFNumberIntType, &layers[i]);
        CFDictionarySetValue(dict, CFSTR("kCGWindowOwnerName"), owner);
        CFDictionarySetValue(dict, CFSTR("kCGWindowLayer"), layer);
        CFArrayAppendValue(arr, dict);
        CFRelease(owner);
        CFRelease(layer);
        CFRelease(dict);
    }
    return arr;
}

int main(void) {
    ISSSpaceInfo display = {.spaceCount = 9, .currentIndex = 0, .displayID = "test"};
    predictionsDict = CFDictionaryCreateMutable(NULL, 0, &kCFCopyStringDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    assert(!switch_to_target(&display, 0, 9, true));
    assert(!switch_to_target(&display, 0, UINT_MAX, true));
    assert(switch_to_target(&display, 0, 0, true));
    assert(posts == 0 && carryChecks == 0);

    assert(switch_to_target(&display, 0, 8, true));
    const unsigned int eventsPerStep = 6;
    assert(posts == eventsPerStep * 8 && carryChecks == 1);
    assert(effective_index(&display) == 8);
    assert(!iss_can_move(display, ISSDirectionRight));
    assert(switch_to_target(&display, effective_index(&display), 8, true));
    assert(posts == eventsPerStep * 8 && carryChecks == 1);
    assert(switch_to_target(&display, effective_index(&display), 7, false));
    assert(posts == eventsPerStep * 9 && carryChecks == 1);

    display.spaceCount = 3;
    assert(effective_index(&display) == 0);
    display.spaceCount = 9;
    SpacePrediction old = {now_ns() - kPredictionTTL, 3};
    CFDataRef data = CFDataCreate(NULL, (const UInt8 *)&old, sizeof(old));
    CFDictionarySetValue(predictionsDict, CFSTR("other"), data);
    CFRelease(data);
    unsigned int index;
    assert(!get_prediction("other", &index));
    assert(effective_index(&display) == 7);

    // A prediction and intermediate Space must never detach the window.
    transfer = (WindowTransfer){42, 2, 30, CFRetain(CFSTR("display")), now_ns()};
    activeSpace = visibleSpace = 10;
    assert(iss_update_window_transfer() == ISSTransferWaiting && moves == 0);
    visibleSpace = 20;
    activeSpace = 30;
    assert(iss_update_window_transfer() == ISSTransferWaiting && moves == 0);
    activeSpace = 10;
    // The destination is already visible while current still reports the source.
    visibleSpace = 30;
    assert(iss_update_window_transfer() == ISSTransferIdle && moves == 1);
    assert(iss_update_window_transfer() == ISSTransferIdle && moves == 1);
    assert(focusWindowID == 42 && focusTarget == 2 && focus_target_visible());
    visibleSpace = 20;
    assert(!focus_target_visible() && currentQueries == 0);
    cancel_pending_focus();
    transfer = (WindowTransfer){42, 2, 30, CFRetain(CFSTR("display")), now_ns() - 2 * NSEC_PER_SEC};
    assert(iss_update_window_transfer() == ISSTransferCancelled && moves == 1);
    transfer = (WindowTransfer){42, 2, 30, CFRetain(CFSTR("display")), now_ns()};
    iss_cancel_window_transfer();
    assert(iss_update_window_transfer() == ISSTransferIdle && moves == 1);

    // If the visible list is unavailable, wait for the original display's current ID.
    visibleSpace = 0;
    transfer = (WindowTransfer){42, 2, 30, CFRetain(CFSTR("display")), now_ns()};
    assert(iss_update_window_transfer() == ISSTransferWaiting && moves == 1);
    activeSpace = 30;
    assert(iss_update_window_transfer() == ISSTransferIdle && moves == 2 && currentQueries == 2);

    schedule_focus_window(1, 2, 30);
    schedule_focus_window(2, 3, 0);
    assert(focusWindowID == 2 && focusTarget == 3 && !focusSpace);
    focusStart = now_ns() - NSEC_PER_SEC;
    assert(!iss_window_focus_pending() && !focusTimer);

    // Disabling swipe override clears pending synthetic pass-through count.
    syntheticEventsToPassThrough = 4;
    swipeOverrideEnabled = true;
    swipeTracking = true;
    swipeFired = true;
    iss_set_swipe_override(false);
    assert(!swipeOverrideEnabled && !swipeTracking && !swipeFired &&
           syntheticEventsToPassThrough == 0);

    // Overlay detection heuristics on synthetic window lists.
    const char *const normalOwners[] = {"Dock", "Finder"};
    const int normalLayers[] = {18, 20};
    CFArrayRef normalList = make_window_list(normalOwners, normalLayers, 2);
    assert(!iss_is_expose_detected_in_window_list(normalList));
    assert(!iss_is_mission_control_detected_in_window_list(normalList));
    CFRelease(normalList);

    const char *const exposeOwners[] = {"Dock", "Dock"};
    const int exposeLayers[] = {18, 20};
    CFArrayRef exposeList = make_window_list(exposeOwners, exposeLayers, 2);
    assert(iss_is_expose_detected_in_window_list(exposeList));
    assert(!iss_is_mission_control_detected_in_window_list(exposeList));
    CFRelease(exposeList);

    const char *const mcOwners[] = {"Dock", "Dock", "Dock"};
    const int mcLayers[] = {18, 20, 20};
    CFArrayRef mcList = make_window_list(mcOwners, mcLayers, 3);
    assert(!iss_is_expose_detected_in_window_list(mcList));
    assert(iss_is_mission_control_detected_in_window_list(mcList));
    CFRelease(mcList);

    // Fast dock-swipe serializer returns a retained event.
    CGEventRef baseEvent = CGEventCreate(NULL);
    assert(baseEvent != NULL);
    ISSDockSwipeParams params = {
        .phase = kCGSGesturePhaseEnded,
        .motion = kCGGestureMotionHorizontal,
        .progress = -0.000016,
        .pos_x = 0.1,
        .pos_y = 0.0,
        .vel_x = -9999.0,
        .vel_y = 0.0,
        .swipe_mask = 0,
        .timestamp = mach_absolute_time(),
    };
    CGEventRef augmented = iss_augment_dock_swipe_event_with_params(baseEvent, &params);
    CFRelease(baseEvent);
    assert(augmented != NULL);
    CFRelease(augmented);

    // Pinned window transfer waits until source is hidden and target is shown,
    // and cleans up the right set on both landing and cancellation.
    uint64_t srcSpace = 10, dstSpace = 30;
    CFNumberRef srcNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &srcSpace);
    CFNumberRef dstNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &dstSpace);
    CFArrayRef removeArr = CFArrayCreate(NULL, (const void **)&srcNum, 1, &kCFTypeArrayCallBacks);
    CFArrayRef addedArr = CFArrayCreate(NULL, (const void **)&dstNum, 1, &kCFTypeArrayCallBacks);
    CFRelease(srcNum);
    CFRelease(dstNum);

    // Both visible -> still waiting, no removal.
    transfer = (WindowTransfer){42, 2, dstSpace, CFRetain(CFSTR("display")), now_ns(),
                                srcSpace, CFRetain(removeArr), CFRetain(addedArr), false};
    visibleSpace = srcSpace;
    visibleSpace2 = dstSpace;
    removes = 0;
    lastRemovedSpace = 0;
    assert(iss_update_window_transfer() == ISSTransferWaiting && removes == 0);

    // Target visible and source hidden -> removes removeSpaces (srcSpace).
    visibleSpace = dstSpace;
    visibleSpace2 = 0;
    assert(iss_update_window_transfer() == ISSTransferIdle && removes == 1 && lastRemovedSpace == srcSpace);

    // Cancel before landing (activeSpace == srcSpace) -> rolls back addedSpaces (dstSpace).
    activeSpace = srcSpace;
    transfer = (WindowTransfer){42, 2, dstSpace, CFRetain(CFSTR("display")), now_ns(),
                                srcSpace, CFRetain(removeArr), CFRetain(addedArr), false};
    iss_cancel_window_transfer();
    assert(removes == 2 && lastRemovedSpace == dstSpace);

    // Cancel after landing (activeSpace == dstSpace) -> removes removeSpaces (srcSpace).
    activeSpace = dstSpace;
    transfer = (WindowTransfer){42, 2, dstSpace, CFRetain(CFSTR("display")), now_ns(),
                                srcSpace, CFRetain(removeArr), CFRetain(addedArr), false};
    iss_cancel_window_transfer();
    assert(removes == 3 && lastRemovedSpace == srcSpace);

    CFRelease(removeArr);
    CFRelease(addedArr);

    // Carry elevation lifecycle tests.
    carryReleases = 0;
    lastCarryWin = 0;
    lastCarrySpace = 0;
    lastCarryDestroy = false;
    reusableCarrySpaceID = 777;
    carry = (CarryElevation){42, 777, 30, now_ns(), 0, 0, true};

    // 1. iss_cancel_window_transfer() must NOT release an active CarryElevation.
    iss_cancel_window_transfer();
    assert(carryReleases == 0 && carry.carrySpaceID == 777 && carry.windowID == 42);

    // 2. iss_window_focus_pending() is true while raisedAt == 0, false once raisedAt != 0.
    assert(iss_window_focus_pending());
    carry.raisedAt = now_ns();
    assert(!iss_window_focus_pending());

    // 3. update_carry_elevation() keeps carry active through both raise and reinforce stages,
    //    then releases after kCarrySettleAfterReinforceNs.
    update_carry_elevation();
    assert(carryReleases == 0 && carry.carrySpaceID == 777);
    carry.raisedAt = now_ns() - kCarryReinforceAfterNs - NSEC_PER_MSEC;
    update_carry_elevation();
    assert(carryReleases == 0 && carry.carrySpaceID == 777 && carry.reinforcedAt == 0);
    carry.reinforcedAt = now_ns();
    update_carry_elevation();
    assert(carryReleases == 0 && carry.carrySpaceID == 777);
    carry.reinforcedAt = now_ns() - kCarrySettleAfterReinforceNs - NSEC_PER_MSEC;
    update_carry_elevation();
    assert(carryReleases == 1 && lastCarryWin == 42 && lastCarrySpace == 777 && !lastCarryDestroy);
    assert(carry.carrySpaceID == 0 && reusableCarrySpaceID == 777);

    // Hard timeout releases even if raisedAt == 0 or reinforcedAt == 0.
    carry = (CarryElevation){42, 777, 30, now_ns() - kCarryHardTimeoutNs - NSEC_PER_MSEC, 0, 0, true};
    update_carry_elevation();
    assert(carryReleases == 2 && lastCarryWin == 42 && lastCarrySpace == 777 && !lastCarryDestroy);
    assert(carry.carrySpaceID == 0 && reusableCarrySpaceID == 777);

    carry = (CarryElevation){42, 777, 30, now_ns() - kCarryHardTimeoutNs - NSEC_PER_MSEC, now_ns() - kCarryHardTimeoutNs, 0, true};
    update_carry_elevation();
    assert(carryReleases == 3 && lastCarryWin == 42 && lastCarrySpace == 777 && !lastCarryDestroy);
    assert(carry.carrySpaceID == 0 && reusableCarrySpaceID == 777);

    // 4. switch_to_target() releases any active CarryElevation.
    carry = (CarryElevation){42, 777, 30, now_ns(), 0, 0, true};
    assert(switch_to_target(&display, 7, 6, true));
    assert(carryReleases == 4 && lastCarryWin == 42 && lastCarrySpace == 777 && !lastCarryDestroy);
    assert(carry.carrySpaceID == 0 && reusableCarrySpaceID == 777);

    // 5. destroy_carry_space() releases with destroy == true and clears reusableCarrySpaceID.
    carry = (CarryElevation){42, 777, 30, now_ns(), 0, 0, true};
    destroy_carry_space();
    assert(carryReleases == 5 && lastCarryWin == 42 && lastCarrySpace == 777 && lastCarryDestroy);
    assert(carry.carrySpaceID == 0 && reusableCarrySpaceID == 0);

    // 6. Direct SkyLight switch_to_target_with_snapshot() tests.
    fakeBridgedSwitchAvailable = true;
    gestureSpeed = kInstantSpeedThreshold;
    lastGestureTime = 0;
    posts = 0;
    syncActivates = 0;
    lastActivatedSpace = 0;
    set_prediction("test", 5);

    ISSSpaceSnapshot snap;
    memset(&snap, 0, sizeof(snap));
    snap.info = (ISSSpaceInfo){.currentIndex = 0, .spaceCount = 3, .displayID = "test"};
    snap.spaceIDs[0] = 100; snap.spaceTypes[0] = 0;
    snap.spaceIDs[1] = 200; snap.spaceTypes[1] = 0;
    snap.spaceIDs[2] = 300; snap.spaceTypes[2] = 1; // fullscreen space
    snap.spaceIDCount = 3;
    snap.currentSpaceID = 100;
    snap.currentSpaceType = 0;
    snap.displayCount = 1;
    snap.displayIDRef = (CFStringRef)CFRetain(CFSTR("test"));

    assert(switch_to_target_with_snapshot(&snap.info, &snap, 0, 1, false, false));
    assert(syncActivates == 1 && lastActivatedSpace == 200 && posts == 0);
    assert(iss_last_switch_was_sync());
    assert(lastGestureTime == 0);
    assert(!get_prediction("test", &index));

    // Fullscreen target falls back to Dock swipe gesture.
    assert(switch_to_target_with_snapshot(&snap.info, &snap, 0, 2, false, false));
    assert(syncActivates == 1 && posts == eventsPerStep * 2);
    assert(!iss_last_switch_was_sync());

    // Non-instant velocity falls back to Dock swipe gesture.
    lastGestureTime = 0;
    posts = 0;
    gestureSpeed = 50.0;
    assert(switch_to_target_with_snapshot(&snap.info, &snap, 0, 1, false, false));
    assert(syncActivates == 1 && posts == eventsPerStep);
    assert(!iss_last_switch_was_sync());
    gestureSpeed = kInstantSpeedThreshold;
    lastGestureTime = 0;
    fakeBridgedSwitchAvailable = false;
    release_space_snapshot(&snap);

    // 7. Synthetic gesture marker matching and real trackpad event rejection.
    syntheticEventsToPassThrough = 2;
    swipeTracking = true;
    CGEventRef realSwipe = CGEventCreate(NULL);
    CGEventSetIntegerValueField(realSwipe, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetDoubleValueField(realSwipe, kCGEventGestureSwipeProgress, 0.05);
    CGEventSetDoubleValueField(realSwipe, kCGEventGestureSwipePositionX, 0.5);
    assert(!is_synthetic_gesture_event(realSwipe, kCGSEventDockControl));
    CFRelease(realSwipe);

    CGEventRef markedSwipe = CGEventCreate(NULL);
    CGEventSetIntegerValueField(markedSwipe, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(markedSwipe, kCGEventSourceUserData, kSyntheticEventMarker);
    CGEventSetDoubleValueField(markedSwipe, kCGEventGestureSwipeProgress, 0.05);
    assert(is_synthetic_gesture_event(markedSwipe, kCGSEventDockControl));
    CFRelease(markedSwipe);
    syntheticEventsToPassThrough = 0;
    swipeTracking = false;

    // 8. CarryElevation releases cleanly on 2 consecutive AX timeouts and frees cached AX elements.
    fakeRaiseTimeout = true;
    carryReleases = 0;
    carry = (CarryElevation){42, 888, 30, now_ns(), 0, 0, true, 1234,
                             AXUIElementCreateSystemWide(), AXUIElementCreateSystemWide(), 0};
    update_carry_elevation();
    assert(carryReleases == 0 && carry.consecutiveTimeouts == 1 &&
           carry.cachedApp == NULL && carry.cachedWin == NULL);
    carry.cachedApp = AXUIElementCreateSystemWide();
    carry.cachedWin = AXUIElementCreateSystemWide();
    update_carry_elevation();
    assert(carryReleases == 1 && lastCarryWin == 42 && lastCarrySpace == 888 && !lastCarryDestroy);
    assert(carry.carrySpaceID == 0 && carry.cachedApp == NULL && carry.cachedWin == NULL);
    fakeRaiseTimeout = false;

    // 9. Extreme velocities are clamped cleanly to fixed 16.16 INT32 bounds.
    for (int s = 0; s < 2; s++) {
        double extremeVel = s == 0 ? 1.0e9 : -1.0e9;
        int32_t expectedVel = s == 0 ? INT32_MAX : INT32_MIN;
        CGEventRef ev = CGEventCreate(NULL);
        assert(ev != NULL);
        CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
        ISSDockSwipeParams extremeParams = {
            .phase = kCGSGesturePhaseEnded,
            .motion = kCGGestureMotionHorizontal,
            .progress = s == 0 ? 0.000016 : -0.000016,
            .pos_x = 0.1,
            .pos_y = 0.0,
            .vel_x = extremeVel,
            .vel_y = 0.0,
            .swipe_mask = 0,
            .timestamp = mach_absolute_time(),
        };
        CGEventRef aug = iss_augment_dock_swipe_event_with_params(ev, &extremeParams);
        CFRelease(ev);
        assert(aug != NULL);
        CFDataRef encoded = CGEventCreateData(NULL, aug);
        CFRelease(aug);
        assert(encoded != NULL);
        const uint8_t *bytes = CFDataGetBytePtr(encoded);
        CFIndex len = CFDataGetLength(encoded);
        // Locate tag 4205 (0x10 0x6D) with payload size 28 + 40 + 28 = 96 (0x00 0x60)
        bool foundVel = false;
        for (CFIndex i = 0; i + 4 + 96 <= len; i++) {
            if (bytes[i] == 0x00 && bytes[i + 1] == 96 && bytes[i + 2] == 0x10 && bytes[i + 3] == 0x6D) {
                int32_t velX = 0;
                memcpy(&velX, bytes + i + 4 + 28 + 40 + 16, sizeof(velX));
                assert(velX == expectedVel);
                foundVel = true;
                break;
            }
        }
        assert(foundVel);
        CFRelease(encoded);
    }

    CFRelease(predictionsDict);
    puts("Switch tests passed");
}
