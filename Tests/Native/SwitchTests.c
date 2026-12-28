// Standalone tests. From the project root:
// clang -ISources/ISS Tests/Native/SwitchTests.c Sources/ISS/{bridged_ops,event_serialize,window_drag}.c -framework AppKit -framework ApplicationServices -framework IOKit -o /tmp/iss-switch-tests
#include <ApplicationServices/ApplicationServices.h>
#include <assert.h>
#include "window_drag.h"
#include "bridged_ops.h"

static unsigned int posts, carryChecks, moves, removes, carryReleases;
static uint64_t activeSpace, visibleSpace, visibleSpace2;
static uint64_t lastRemovedSpace, lastCarrySpace;
static uint32_t lastCarryWin;
static bool lastCarryDestroy;
static unsigned int currentQueries;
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

    CFRelease(predictionsDict);
    puts("Switch tests passed");
}
