// Standalone tests. From the project root:
// clang -ISources/ISS Tests/Native/SwitchTests.c Sources/ISS/{bridged_ops,event_serialize,window_drag}.c -framework AppKit -framework ApplicationServices -framework IOKit -o /tmp/iss-switch-tests
#include <ApplicationServices/ApplicationServices.h>
#include <assert.h>
#include "window_drag.h"

static unsigned int posts, carryChecks;
static void count_post(CGEventTapLocation tap, CGEventRef event) { posts++; }
static uint32_t no_carry(void) { carryChecks++; return 0; }

// Exercise the internal switching logic without posting events or moving windows.
#define CGEventPost count_post
#define iss_drag_get_carried_window no_carry
#include "ISS.c"

int main(void) {
    ISSSpaceInfo display = {.spaceCount = 9, .currentIndex = 0, .displayID = "test"};
    predictionsDict = CFDictionaryCreateMutable(NULL, 0, &kCFCopyStringDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    assert(!switch_to_target(&display, 0, 9, true));
    assert(!switch_to_target(&display, 0, UINT_MAX, true));
    assert(switch_to_target(&display, 0, 0, true));
    assert(posts == 0 && carryChecks == 0);

    assert(switch_to_target(&display, 0, 8, true));
    unsigned int eventsPerStep = iss_requires_event_augmentation() ? 6 : 3;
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

    schedule_focus_window(1, 2);
    schedule_focus_window(2, 3);
    assert(focusWindowID == 2 && focusTarget == 3);
    focusStart = now_ns() - NSEC_PER_SEC;
    assert(!iss_window_focus_pending() && !focusTimer);
    CFRelease(predictionsDict);
    puts("Switch tests passed");
}
