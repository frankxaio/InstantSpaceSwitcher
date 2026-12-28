// Standalone tests. From the project root:
// clang -ISources/ISS Tests/Native/SwitchTests.c Sources/ISS/{bridged_ops,event_serialize,window_drag}.c -framework AppKit -framework ApplicationServices -framework IOKit -o /tmp/iss-switch-tests
#include <ApplicationServices/ApplicationServices.h>
#include <assert.h>
#include "window_drag.h"
#include "bridged_ops.h"

static unsigned int posts, carryChecks, moves;
static uint64_t activeSpace;
static bool record_move(uint32_t window, uint64_t space) {
    assert(window == 42 && space == 30 && activeSpace == 30);
    moves++;
    return true;
}
static void count_post(CGEventTapLocation tap, CGEventRef event);
static uint32_t no_carry(void) { carryChecks++; return 0; }

// Exercise the internal switching logic without posting events or moving windows.
#define CGEventPost count_post
#define CGSManagedDisplayGetCurrentSpace fake_current
#define iss_bridged_move_window record_move
#define CGEventSourceSecondsSinceLastEventType(state, event) 10.0
#define iss_drag_get_carried_window no_carry
#include "ISS.c"

uint64_t fake_current(int32_t connection, CFStringRef display) {
    assert(CFEqual(display, CFSTR("display")));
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
    activeSpace = 10;
    assert(iss_update_window_transfer() == ISSTransferWaiting && moves == 0);
    activeSpace = 20;
    assert(iss_update_window_transfer() == ISSTransferWaiting && moves == 0);
    activeSpace = 30;
    assert(iss_update_window_transfer() == ISSTransferIdle && moves == 1);
    assert(iss_update_window_transfer() == ISSTransferIdle && moves == 1);
    assert(focusWindowID == 42 && focusTarget == 2);
    transfer = (WindowTransfer){42, 2, 30, CFRetain(CFSTR("display")), now_ns() - 2 * NSEC_PER_SEC};
    assert(iss_update_window_transfer() == ISSTransferCancelled && moves == 1);
    transfer = (WindowTransfer){42, 2, 30, CFRetain(CFSTR("display")), now_ns()};
    iss_cancel_window_transfer();
    assert(iss_update_window_transfer() == ISSTransferIdle && moves == 1);

    schedule_focus_window(1, 2);
    schedule_focus_window(2, 3);
    assert(focusWindowID == 2 && focusTarget == 3);
    focusStart = now_ns() - NSEC_PER_SEC;
    assert(!iss_window_focus_pending() && !focusTimer);
    CFRelease(predictionsDict);
    puts("Switch tests passed");
}
