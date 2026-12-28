#include "window_drag.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

static const double kDragConfirmMinMove = 3.0;
static const double kDragFollowTolerance = 48.0;
static const double kDragAbandonMinMove = 24.0;
static const int kDragAbandonMaxMisses = 2;
static const double kTitlebarBandHeight = 80.0;
static const double kChromiumTitleBandHeight = 52.0;
static const double kEdgeTriggerInset = 3.0;
static const double kEdgeCancelInset = 14.0;
static const double kTopEdgeTriggerInset = 4.0;
static const double kTopEdgeCancelInset = 24.0;
static const CFTimeInterval kEdgeDwellDelay = 0.30;
static const CFTimeInterval kTopEdgeDwellDelay = 0.20;
static const CFTimeInterval kEdgeCooldown = 0.90;
static const CFTimeInterval kDragPollMinInterval = 0.03;

typedef AXError (*AXGetWindowFn)(AXUIElementRef element, uint32_t *outWindowID);
typedef void (*CoreDockSendNotificationFn)(CFStringRef notification, void *unknown);

static CFMachPortRef mouseTap = NULL;
static CFRunLoopSourceRef mouseSource = NULL;
static ISSEdgeDragCallback edgeSwitchCallback = NULL;
static ISSDragReleaseCallback dragReleaseCallback = NULL;

static bool edgeDragEnabled = false;
static bool topEdgeDragEnabled = true;
static bool carryHeldWindowEnabled = true;

// Active press/drag state
static bool candidateValid = false;
static bool needsWindowLookup = false;
static uint32_t candidateWindow = 0;
static uint32_t movedWindowPendingFocus = 0;
static CGRect candidateDownFrame = {{0, 0}, {0, 0}};
static CGPoint candidateDownCursor = {0, 0};
static bool isDraggingWindow = false;
static bool isTitlebarHoldConfirmed = false;
static CFAbsoluteTime lastDragPollTime = 0;
static int dragPollMisses = 0;

// Cached display geometry for the current drag
static bool hasCachedDisplay = false;
static CGRect cachedDisplayBounds = {{0, 0}, {0, 0}};
static bool cachedHasLeftNeighbor = false;
static bool cachedHasRightNeighbor = false;
static bool cachedHasTopNeighbor = false;

// Edge dwell timer state
static CFRunLoopTimerRef edgeTimer = NULL;
static bool edgeArmed = false;
static ISSDirection edgeArmedDirection = ISSDirectionLeft;
static CFAbsoluteTime lastEdgeSwitchTime = 0;

// Top-edge Mission Control timer state
static CFRunLoopTimerRef topEdgeTimer = NULL;
static bool topEdgeArmed = false;
static bool topEdgeTriggeredThisDrag = false;

static AXGetWindowFn resolve_ax_get_window_drag(void) {
    static AXGetWindowFn fn = NULL;
    static bool resolved = false;
    if (!resolved) {
        fn = (AXGetWindowFn)dlsym(RTLD_DEFAULT, "_AXUIElementGetWindow");
        resolved = true;
    }
    return fn;
}

static CoreDockSendNotificationFn resolve_core_dock_send_notification(void) {
    static CoreDockSendNotificationFn fn = NULL;
    static bool resolved = false;
    if (!resolved) {
        fn = (CoreDockSendNotificationFn)dlsym(RTLD_DEFAULT, "CoreDockSendNotification");
        resolved = true;
    }
    return fn;
}

static void cancel_edge_timer(void) {
    if (edgeTimer) {
        CFRunLoopTimerInvalidate(edgeTimer);
        CFRelease(edgeTimer);
        edgeTimer = NULL;
    }
    edgeArmed = false;
}

static void cancel_top_edge_timer(void) {
    if (topEdgeTimer) {
        CFRunLoopTimerInvalidate(topEdgeTimer);
        CFRelease(topEdgeTimer);
        topEdgeTimer = NULL;
    }
    topEdgeArmed = false;
}

static void reset_drag_state(void) {
    cancel_edge_timer();
    cancel_top_edge_timer();
    topEdgeTriggeredThisDrag = false;
    candidateValid = false;
    needsWindowLookup = false;
    candidateWindow = 0;
    movedWindowPendingFocus = 0;
    isDraggingWindow = false;
    isTitlebarHoldConfirmed = false;
    lastDragPollTime = 0;
    dragPollMisses = 0;
    hasCachedDisplay = false;
    cachedDisplayBounds = CGRectZero;
    cachedHasLeftNeighbor = false;
    cachedHasRightNeighbor = false;
    cachedHasTopNeighbor = false;
}

static bool any_drag_feature_enabled(void) {
    return edgeDragEnabled || topEdgeDragEnabled || carryHeldWindowEnabled;
}

static void update_mouse_tap_enabled(void) {
    if (!mouseTap) return;
    bool enable = any_drag_feature_enabled();
    CGEventTapEnable(mouseTap, enable);
    if (!enable) {
        reset_drag_state();
    }
}

static bool get_window_bounds(uint32_t windowID, CGRect *outBounds) {
    if (windowID == 0 || !outBounds) return false;
    CFArrayRef info = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, windowID);
    if (!info) return false;
    bool ok = false;
    if (CFArrayGetCount(info) > 0) {
        CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(info, 0);
        CFDictionaryRef boundsDict = (CFDictionaryRef)CFDictionaryGetValue(dict, kCGWindowBounds);
        if (boundsDict && CFGetTypeID(boundsDict) == CFDictionaryGetTypeID()) {
            ok = CGRectMakeWithDictionaryRepresentation(boundsDict, outBounds);
        }
    }
    CFRelease(info);
    return ok;
}

static uint32_t topmost_window_at_point(CGPoint point, CGRect *outBounds) {
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!windowList) return 0;

    const pid_t ownPid = getpid();
    uint32_t result = 0;
    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        if (!dict || CFGetTypeID(dict) != CFDictionaryGetTypeID()) continue;

        CFDictionaryRef boundsDict = (CFDictionaryRef)CFDictionaryGetValue(dict, kCGWindowBounds);
        CGRect bounds = CGRectZero;
        if (!boundsDict || !CGRectMakeWithDictionaryRepresentation(boundsDict, &bounds)) {
            continue;
        }
        if (bounds.size.width < 10.0 || bounds.size.height < 10.0 || !CGRectContainsPoint(bounds, point)) {
            continue;
        }

        CFNumberRef alphaNum = (CFNumberRef)CFDictionaryGetValue(dict, kCGWindowAlpha);
        if (alphaNum && CFGetTypeID(alphaNum) == CFNumberGetTypeID()) {
            double alpha = 1.0;
            if (CFNumberGetValue(alphaNum, kCFNumberDoubleType, &alpha) && alpha <= 0.0) {
                continue;
            }
        }

        CFNumberRef ownerPidNum = (CFNumberRef)CFDictionaryGetValue(dict, kCGWindowOwnerPID);
        int ownerPid = 0;
        if (ownerPidNum && CFNumberGetValue(ownerPidNum, kCFNumberIntType, &ownerPid) &&
            (pid_t)ownerPid == ownPid) {
            continue;
        }

        // First visible non-self window under cursor: only accept normal layer-0 windows
        // (clicking a menu, Dock, or floating panel shouldn't grab a window behind it).
        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(dict, kCGWindowLayer);
        int layer = -1;
        if (layerNum && CFNumberGetValue(layerNum, kCFNumberIntType, &layer) && layer == 0) {
            CFNumberRef winNum = (CFNumberRef)CFDictionaryGetValue(dict, kCGWindowNumber);
            if (winNum && CFNumberGetValue(winNum, kCFNumberSInt32Type, &result) && result != 0) {
                if (outBounds) *outBounds = bounds;
            }
        }
        break;
    }
    CFRelease(windowList);
    return result;
}

// A normal click needs no WindowServer query. Resolve the pressed window
// once on the first drag event or a shortcut while the button is held.
static bool resolve_candidate(void) {
    if (needsWindowLookup) {
        needsWindowLookup = false;
        candidateWindow = topmost_window_at_point(candidateDownCursor, &candidateDownFrame);
        candidateValid = candidateWindow != 0;
    }
    return candidateValid;
}

static bool has_adjacent_display(CGDirectDisplayID currentDisplay, CGPoint probePoint) {
    CGDirectDisplayID neighbor = 0;
    uint32_t count = 0;
    if (CGGetDisplaysWithPoint(probePoint, 1, &neighbor, &count) == kCGErrorSuccess && count > 0) {
        return neighbor != currentDisplay;
    }
    return false;
}

static bool update_cached_display(CGPoint cursor) {
    if (hasCachedDisplay && CGRectContainsPoint(cachedDisplayBounds, cursor)) {
        return true;
    }
    CGDirectDisplayID display = 0;
    uint32_t count = 0;
    if (CGGetDisplaysWithPoint(cursor, 1, &display, &count) != kCGErrorSuccess || count == 0) {
        hasCachedDisplay = false;
        return false;
    }
    CGRect bounds = CGDisplayBounds(display);
    double midY = bounds.origin.y + bounds.size.height * 0.5;
    double midX = bounds.origin.x + bounds.size.width * 0.5;
    cachedDisplayBounds = bounds;
    cachedHasLeftNeighbor = has_adjacent_display(display, CGPointMake(bounds.origin.x - 10.0, midY));
    cachedHasRightNeighbor = has_adjacent_display(display, CGPointMake(bounds.origin.x + bounds.size.width + 10.0, midY));
    cachedHasTopNeighbor = has_adjacent_display(display, CGPointMake(midX, bounds.origin.y - 10.0));
    hasCachedDisplay = true;
    return true;
}

static bool cursor_edge_direction(CGPoint cursor, double inset, ISSDirection *outDir) {
    if (!update_cached_display(cursor)) {
        return false;
    }

    if (cursor.x <= cachedDisplayBounds.origin.x + inset && !cachedHasLeftNeighbor) {
        *outDir = ISSDirectionLeft;
        return true;
    }
    if (cursor.x >= cachedDisplayBounds.origin.x + cachedDisplayBounds.size.width - inset && !cachedHasRightNeighbor) {
        *outDir = ISSDirectionRight;
        return true;
    }
    return false;
}

static bool cursor_at_top_edge(CGPoint cursor, double inset) {
    if (!update_cached_display(cursor)) {
        return false;
    }
    return cursor.y <= cachedDisplayBounds.origin.y + inset && !cachedHasTopNeighbor;
}

static void top_edge_timer_fired(CFRunLoopTimerRef timer, void *info) {
    (void)info;
    if (timer == topEdgeTimer) {
        CFRunLoopTimerInvalidate(topEdgeTimer);
        CFRelease(topEdgeTimer);
        topEdgeTimer = NULL;
    }

    bool wasArmed = topEdgeArmed;
    topEdgeArmed = false;

    if (!wasArmed || !topEdgeDragEnabled || topEdgeTriggeredThisDrag ||
        !candidateValid || !isDraggingWindow || candidateWindow == 0) {
        return;
    }

    if (!CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft)) {
        reset_drag_state();
        return;
    }

    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) return;
    CGPoint cursor = CGEventGetLocation(ev);
    CFRelease(ev);

    if (!cursor_at_top_edge(cursor, kTopEdgeCancelInset)) {
        return;
    }

    topEdgeTriggeredThisDrag = true;
    cancel_edge_timer();

    CoreDockSendNotificationFn sendNotification = resolve_core_dock_send_notification();
    if (sendNotification) {
        sendNotification(CFSTR("com.apple.expose.awake"), NULL);
    }
}

static void arm_top_edge_timer(void) {
    if (topEdgeArmed || topEdgeTriggeredThisDrag) {
        return;
    }
    cancel_edge_timer();
    topEdgeArmed = true;
    topEdgeTimer = CFRunLoopTimerCreate(
        NULL, CFAbsoluteTimeGetCurrent() + kTopEdgeDwellDelay, 0, 0, 0,
        top_edge_timer_fired, NULL);
    if (topEdgeTimer) {
        CFRunLoopAddTimer(CFRunLoopGetMain(), topEdgeTimer, kCFRunLoopCommonModes);
    }
}

static void edge_timer_fired(CFRunLoopTimerRef timer, void *info) {
    (void)info;
    if (timer == edgeTimer) {
        CFRunLoopTimerInvalidate(edgeTimer);
        CFRelease(edgeTimer);
        edgeTimer = NULL;
    }

    bool wasArmed = edgeArmed;
    ISSDirection dir = edgeArmedDirection;
    edgeArmed = false;

    if (!wasArmed || !edgeDragEnabled || !candidateValid || !isDraggingWindow || candidateWindow == 0) {
        return;
    }

    if (!CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft)) {
        reset_drag_state();
        return;
    }

    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) return;
    CGPoint cursor = CGEventGetLocation(ev);
    CFRelease(ev);

    ISSDirection currentDir = ISSDirectionLeft;
    if (!cursor_edge_direction(cursor, kEdgeCancelInset, &currentDir) || currentDir != dir) {
        return;
    }

    lastEdgeSwitchTime = CFAbsoluteTimeGetCurrent();
    if (edgeSwitchCallback) {
        edgeSwitchCallback(candidateWindow, dir);
    }
}

static void arm_edge_timer(ISSDirection direction) {
    if (edgeArmed && edgeArmedDirection == direction) {
        return;
    }
    cancel_edge_timer();

    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    CFTimeInterval remainingCooldown = kEdgeCooldown - (now - lastEdgeSwitchTime);
    CFTimeInterval delay = remainingCooldown > kEdgeDwellDelay ? remainingCooldown : kEdgeDwellDelay;

    edgeArmed = true;
    edgeArmedDirection = direction;
    edgeTimer = CFRunLoopTimerCreate(NULL, now + delay, 0, 0, 0, edge_timer_fired, NULL);
    if (edgeTimer) {
        CFRunLoopAddTimer(CFRunLoopGetMain(), edgeTimer, kCFRunLoopCommonModes);
    }
}

static bool confirm_window_is_dragging(CGPoint cursor, bool forcePoll) {
    if (isDraggingWindow) return true;
    if (!candidateValid || candidateWindow == 0) return false;

    double cursorMove = hypot(cursor.x - candidateDownCursor.x, cursor.y - candidateDownCursor.y);
    if (cursorMove < kDragConfirmMinMove) return false;

    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (!forcePoll && now - lastDragPollTime < kDragPollMinInterval) return false;
    lastDragPollTime = now;

    CGRect currentFrame = CGRectZero;
    if (!get_window_bounds(candidateWindow, &currentFrame)) return false;

    // Resizing changes dimensions; moving keeps width & height identical.
    if (fabs(currentFrame.size.width - candidateDownFrame.size.width) > 1.0 ||
        fabs(currentFrame.size.height - candidateDownFrame.size.height) > 1.0) {
        candidateValid = false;
        return false;
    }

    double winDX = currentFrame.origin.x - candidateDownFrame.origin.x;
    double winDY = currentFrame.origin.y - candidateDownFrame.origin.y;
    if (fabs(winDX) < 1.5 && fabs(winDY) < 1.5) {
        if (cursorMove >= kDragAbandonMinMove) {
            dragPollMisses++;
            if (dragPollMisses >= kDragAbandonMaxMisses) {
                candidateValid = false;
            }
        }
        return false;
    }

    double curDX = cursor.x - candidateDownCursor.x;
    double curDY = cursor.y - candidateDownCursor.y;
    if (fabs(winDX - curDX) <= kDragFollowTolerance &&
        fabs(winDY - curDY) <= kDragFollowTolerance) {
        isDraggingWindow = true;
        return true;
    }
    dragPollMisses++;
    if (dragPollMisses >= kDragAbandonMaxMisses) {
        candidateValid = false;
    }
    return false;
}

static bool copy_ax_role(AXUIElementRef element, char *buf, size_t size) {
    CFStringRef role = NULL;
    if (AXUIElementCopyAttributeValue(element, kAXRoleAttribute, (CFTypeRef *)&role) != kAXErrorSuccess || !role) {
        return false;
    }
    bool ok = CFGetTypeID(role) == CFStringGetTypeID() &&
              CFStringGetCString(role, buf, (CFIndex)size, kCFStringEncodingUTF8);
    CFRelease(role);
    return ok;
}

static bool point_is_titlebar_drag_area(CGPoint point, uint32_t windowID, double windowTop) {
    double offsetFromTop = point.y - windowTop;
    if (offsetFromTop < 0.0 || offsetFromTop > kTitlebarBandHeight) {
        return false;
    }

    AXGetWindowFn getWindow = resolve_ax_get_window_drag();
    if (!getWindow) return false;

    AXUIElementRef systemWide = AXUIElementCreateSystemWide();
    if (!systemWide) return false;
    AXUIElementSetMessagingTimeout(systemWide, 0.1f);

    AXUIElementRef element = NULL;
    AXError err = AXUIElementCopyElementAtPosition(systemWide, (float)point.x, (float)point.y, &element);
    CFRelease(systemWide);
    if (err != kAXErrorSuccess || !element) return false;

    char role[64] = {0};
    char parentRole[64] = {0};
    copy_ax_role(element, role, sizeof(role));

    AXUIElementRef parent = NULL;
    if (AXUIElementCopyAttributeValue(element, kAXParentAttribute, (CFTypeRef *)&parent) == kAXErrorSuccess && parent) {
        copy_ax_role(parent, parentRole, sizeof(parentRole));
        CFRelease(parent);
    }

    uint32_t elementWindow = 0;
    if (strcmp(role, "AXWindow") == 0) {
        getWindow(element, &elementWindow);
    } else {
        AXUIElementRef win = NULL;
        if (AXUIElementCopyAttributeValue(element, kAXWindowAttribute, (CFTypeRef *)&win) == kAXErrorSuccess && win) {
            getWindow(win, &elementWindow);
            CFRelease(win);
        }
    }
    CFRelease(element);

    if (elementWindow != windowID) return false;
    if (strcmp(role, "AXWindow") == 0 || strcmp(role, "AXToolbar") == 0) return true;
    if (strcmp(role, "AXStaticText") == 0 && strcmp(parentRole, "AXWindow") == 0) return true;
    bool inPage = strcmp(parentRole, "AXScrollArea") == 0 || strcmp(parentRole, "AXWebArea") == 0;
    return strcmp(role, "AXGroup") == 0 && !inPage && offsetFromTop <= kChromiumTitleBandHeight;
}

static CGEventRef mouseTapCallback(CGEventTapProxy proxy, CGEventType type,
                                   CGEventRef event, void *refcon) {
    (void)proxy;
    (void)refcon;

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (mouseTap && any_drag_feature_enabled()) {
            CGEventTapEnable(mouseTap, true);
        }
        reset_drag_state();
        return event;
    }

    if (type == kCGEventLeftMouseDown) {
        reset_drag_state();
        if (!edgeDragEnabled && !topEdgeDragEnabled && !carryHeldWindowEnabled) {
            return event;
        }
        candidateDownCursor = CGEventGetLocation(event);
        needsWindowLookup = true;
    } else if (type == kCGEventLeftMouseDragged) {
        if ((!edgeDragEnabled && !topEdgeDragEnabled && !carryHeldWindowEnabled) ||
            topEdgeTriggeredThisDrag) return event;
        CGPoint loc = CGEventGetLocation(event);
        if (!isDraggingWindow &&
            hypot(loc.x - candidateDownCursor.x, loc.y - candidateDownCursor.y) < kDragConfirmMinMove) {
            return event;
        }
        if (!resolve_candidate() || !confirm_window_is_dragging(loc, false)) {
            return event;
        }
        if (topEdgeDragEnabled && !topEdgeTriggeredThisDrag) {
            if (cursor_at_top_edge(loc, kTopEdgeTriggerInset)) {
                arm_top_edge_timer();
                return event;
            } else if (topEdgeArmed && !cursor_at_top_edge(loc, kTopEdgeCancelInset)) {
                cancel_top_edge_timer();
            }
        }
        if (edgeDragEnabled && !topEdgeTriggeredThisDrag) {
            ISSDirection dir = ISSDirectionLeft;
            if (cursor_edge_direction(loc, kEdgeTriggerInset, &dir)) {
                arm_edge_timer(dir);
            } else if (edgeArmed) {
                ISSDirection cancelCheck = ISSDirectionLeft;
                if (!cursor_edge_direction(loc, kEdgeCancelInset, &cancelCheck) ||
                    cancelCheck != edgeArmedDirection) {
                    cancel_edge_timer();
                }
            }
        }
    } else if (type == kCGEventLeftMouseUp) {
        uint32_t windowToFocus = movedWindowPendingFocus;
        reset_drag_state();
        if (windowToFocus != 0 && dragReleaseCallback) {
            dragReleaseCallback(windowToFocus);
        }
    }

    return event;
}

bool iss_drag_tracker_start(ISSEdgeDragCallback edgeCallback, ISSDragReleaseCallback releaseCallback) {
    edgeSwitchCallback = edgeCallback;
    dragReleaseCallback = releaseCallback;
    if (mouseTap) {
        return true;
    }

    CGEventMask mask = CGEventMaskBit(kCGEventLeftMouseDown) |
                       CGEventMaskBit(kCGEventLeftMouseDragged) |
                       CGEventMaskBit(kCGEventLeftMouseUp);
    mouseTap = CGEventTapCreate(
        kCGSessionEventTap,
        kCGTailAppendEventTap,
        kCGEventTapOptionListenOnly,
        mask,
        mouseTapCallback,
        NULL);
    if (!mouseTap) {
        return false;
    }

    mouseSource = CFMachPortCreateRunLoopSource(NULL, mouseTap, 0);
    if (!mouseSource) {
        CFRelease(mouseTap);
        mouseTap = NULL;
        return false;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), mouseSource, kCFRunLoopCommonModes);
    update_mouse_tap_enabled();
    return true;
}

void iss_drag_tracker_stop(void) {
    reset_drag_state();
    edgeSwitchCallback = NULL;
    dragReleaseCallback = NULL;
    if (mouseTap) {
        CGEventTapEnable(mouseTap, false);
        if (mouseSource) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), mouseSource, kCFRunLoopCommonModes);
            CFRelease(mouseSource);
            mouseSource = NULL;
        }
        CFRelease(mouseTap);
        mouseTap = NULL;
    }
}

void iss_drag_set_edge_enabled(bool enabled) {
    edgeDragEnabled = enabled;
    if (!enabled) {
        cancel_edge_timer();
    }
    update_mouse_tap_enabled();
}

void iss_drag_set_top_edge_enabled(bool enabled) {
    topEdgeDragEnabled = enabled;
    if (!enabled) {
        cancel_top_edge_timer();
    }
    update_mouse_tap_enabled();
}

void iss_drag_set_carry_enabled(bool enabled) {
    carryHeldWindowEnabled = enabled;
    update_mouse_tap_enabled();
}

void iss_drag_mark_window_moved(uint32_t windowID) {
    if (candidateValid && candidateWindow == windowID) {
        movedWindowPendingFocus = windowID;
    }
}

uint32_t iss_drag_get_carried_window(void) {
    if (!carryHeldWindowEnabled || !resolve_candidate()) {
        return 0;
    }
    if (!CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft)) {
        reset_drag_state();
        return 0;
    }
    if (isDraggingWindow || isTitlebarHoldConfirmed) {
        return candidateWindow;
    }

    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) return 0;
    CGPoint cursor = CGEventGetLocation(ev);
    CFRelease(ev);

    if (confirm_window_is_dragging(cursor, true)) {
        return candidateWindow;
    }

    // Held still on the title bar? Check if cursor hasn't wandered and sits on a titlebar drag area.
    if (fabs(cursor.x - candidateDownCursor.x) <= 4.0 &&
        fabs(cursor.y - candidateDownCursor.y) <= 4.0 &&
        point_is_titlebar_drag_area(candidateDownCursor, candidateWindow, candidateDownFrame.origin.y)) {
        isTitlebarHoldConfirmed = true;
        return candidateWindow;
    }

    return 0;
}
