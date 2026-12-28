#include "bridged_ops.h"

#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *className;
    const char *initSelector;
    const char *initSignature;
    Class cls;
    SEL initSel;
} ISSBridgedOperation;

static ISSBridgedOperation moveWindowsOp = {
    "SLSBridgedMoveWindowsToManagedSpaceOperation", "initWithWindows:spaceID:", "@@:@Q", Nil, NULL};
static ISSBridgedOperation spaceAddRemoveOp = {
    "SLSBridgedSpaceAddWindowsAndRemoveFromSpacesOperation", "initWithSpaceID:windows:options:", "@@:Q@I", Nil, NULL};
static ISSBridgedOperation removeWindowsOp = {
    "SLSBridgedRemoveWindowsFromSpacesOperation", "initWithWindows:spaces:", "@@:@@", Nil, NULL};
static ISSBridgedOperation showSpacesOp = {
    "SLSBridgedShowSpacesOperation", "initWithSpaces:", "@@:@", Nil, NULL};
static ISSBridgedOperation hideSpacesOp = {
    "SLSBridgedHideSpacesOperation", "initWithSpaces:", "@@:@", Nil, NULL};
static ISSBridgedOperation setCurrentSpaceOp = {
    "SLSBridgedManagedDisplaySetCurrentSpaceOperation", "initWithDisplayIdentifier:spaceID:", "@@:@Q", Nil, NULL};
static ISSBridgedOperation getCurrentSpaceOp = {
    "SLSBridgedManagedDisplayGetCurrentSpaceOperation", "initWithDisplayIdentifier:", "@@:@", Nil, NULL};
static ISSBridgedOperation spaceCreateOp = {
    "SLSBridgedSpaceCreateOperation", "initWithOptions:values:", "@@:I@", Nil, NULL};
static ISSBridgedOperation spaceDestroyOp = {
    "SLSBridgedSpaceDestroyOperation", "initWithSpaceID:", "@@:Q", Nil, NULL};
static ISSBridgedOperation spaceSetAbsoluteLevelOp = {
    "SLSBridgedSpaceSetAbsoluteLevelOperation", "initWithSpaceID:level:", "@@:Qi", Nil, NULL};
static ISSBridgedOperation spaceSetNameOp = {
    "SLSBridgedSpaceSetNameOperation", "initWithSpaceID:name:", "@@:Q@", Nil, NULL};
static ISSBridgedOperation spaceWithNameOp = {
    "SLSBridgedSpaceWithNameOperation", "initWithName:", "@@:@", Nil, NULL};

static const char *kPerformSelector = "performWithWMBridgeDelegate";
static const char *kPerformSignature = "v@:";
static const char *kSyncPerformSignature = "@@:";
static const uint32_t kSpaceAddOnlyOptions = 0x2;
static const int32_t kCarrySpaceLevel = 1;
static CFStringRef const kCarrySpaceName = CFSTR("com.interversehq.InstantSpaceSwitcher.carrySpace");
static SEL selAlloc = NULL, selRelease = NULL, selPerform = NULL;
static SEL selSpaceID = NULL, selRespondsToSelector = NULL;
static bool hasSpaceAddRemove = false;
static bool hasSyncFence = false;

extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);

static bool objc_encoding_matches(const char *encoding, const char *expected) {
    if (!encoding || !expected) {
        return false;
    }
    size_t matched = 0;
    for (const char *c = encoding; *c; c++) {
        if (*c >= '0' && *c <= '9') {
            continue;
        }
        if (expected[matched] != *c) {
            return false;
        }
        matched++;
    }
    return expected[matched] == '\0';
}

static bool method_matches(Class cls, const char *selector, const char *signature) {
    Method method = class_getInstanceMethod(cls, sel_registerName(selector));
    return method && objc_encoding_matches(method_getTypeEncoding(method), signature);
}

static bool resolve_operation_with_signature(ISSBridgedOperation *op, const char *performSignature) {
    Class cls = objc_getClass(op->className);
    if (!cls || !method_matches(cls, op->initSelector, op->initSignature) ||
        !method_matches(cls, kPerformSelector, performSignature)) {
        return false;
    }
    op->cls = cls;
    op->initSel = sel_registerName(op->initSelector);
    if (!selAlloc) {
        selAlloc = sel_registerName("alloc");
    }
    if (!selRelease) {
        selRelease = sel_registerName("release");
    }
    if (!selPerform) {
        selPerform = sel_registerName(kPerformSelector);
    }
    return true;
}

static bool resolve_operation(ISSBridgedOperation *op) {
    return resolve_operation_with_signature(op, kPerformSignature);
}

static bool resolve_sync_operation(ISSBridgedOperation *op) {
    return resolve_operation_with_signature(op, kSyncPerformSignature);
}

bool iss_bridged_available(void) {
    static int cached = -1;
    if (cached != -1) {
        return cached == 1;
    }
    const char *disable = getenv("ISS_DISABLE_BRIDGED_OPS");
    if (disable && strcmp(disable, "1") == 0) {
        cached = 0;
        return false;
    }
    // Ensure SkyLight is loaded so its bridged operation classes are registered.
    dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    bool available = resolve_operation(&moveWindowsOp);
    cached = available ? 1 : 0;
    return available;
}

bool iss_bridged_pin_available(void) {
    static int cached = -1;
    if (cached != -1) {
        return cached == 1;
    }
    if (!iss_bridged_available()) {
        cached = 0;
        return false;
    }
    bool available = resolve_operation(&spaceAddRemoveOp) &&
                     resolve_operation(&removeWindowsOp);
    hasSpaceAddRemove = available;
    if (available && !hasSyncFence) {
        hasSyncFence = resolve_sync_operation(&getCurrentSpaceOp);
    }
    cached = available ? 1 : 0;
    return available;
}

bool iss_bridged_space_switch_available(void) {
    static int cached = -1;
    if (cached != -1) {
        return cached == 1;
    }
    if (!iss_bridged_available()) {
        cached = 0;
        return false;
    }
    bool available = resolve_operation(&showSpacesOp) &&
                     resolve_operation(&hideSpacesOp) &&
                     resolve_operation(&setCurrentSpaceOp);
    if (available) {
        (void)iss_bridged_pin_available();
        if (!hasSyncFence) {
            hasSyncFence = resolve_sync_operation(&getCurrentSpaceOp);
        }
    }
    cached = available ? 1 : 0;
    return available;
}

bool iss_bridged_carry_space_available(void) {
    static int cached = -1;
    if (cached != -1) {
        return cached == 1;
    }
    if (!iss_bridged_space_switch_available() || !iss_bridged_pin_available()) {
        cached = 0;
        return false;
    }
    bool available = resolve_sync_operation(&spaceCreateOp) &&
                     resolve_operation(&spaceDestroyOp) &&
                     resolve_operation(&spaceSetAbsoluteLevelOp) &&
                     resolve_operation(&spaceSetNameOp) &&
                     resolve_sync_operation(&spaceWithNameOp);
    if (available) {
        if (!selSpaceID) {
            selSpaceID = sel_registerName("spaceID");
        }
        if (!selRespondsToSelector) {
            selRespondsToSelector = sel_registerName("respondsToSelector:");
        }
    }
    cached = available ? 1 : 0;
    return available;
}

static id create_with_object(const ISSBridgedOperation *op, CFTypeRef obj) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, CFTypeRef))objc_msgSend)(allocated, op->initSel, obj);
}

static id create_with_array(const ISSBridgedOperation *op, CFArrayRef array) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, CFArrayRef))objc_msgSend)(allocated, op->initSel, array);
}

static id create_with_two_objects(const ISSBridgedOperation *op, CFTypeRef a, CFTypeRef b) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, CFTypeRef, CFTypeRef))objc_msgSend)(allocated, op->initSel, a, b);
}

static id create_with_object_and_space(const ISSBridgedOperation *op, CFTypeRef object, uint64_t spaceID) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, CFTypeRef, uint64_t))objc_msgSend)(
        allocated, op->initSel, object, spaceID);
}

static id create_with_space_windows_options(const ISSBridgedOperation *op,
                                            uint64_t spaceID, CFArrayRef windows, uint32_t options) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, uint64_t, CFArrayRef, uint32_t))objc_msgSend)(
        allocated, op->initSel, spaceID, windows, options);
}

static id create_with_space(const ISSBridgedOperation *op, uint64_t spaceID) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, uint64_t))objc_msgSend)(allocated, op->initSel, spaceID);
}

static id create_with_space_and_int32(const ISSBridgedOperation *op, uint64_t spaceID, int32_t value) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, uint64_t, int32_t))objc_msgSend)(
        allocated, op->initSel, spaceID, value);
}

static id create_with_space_and_object(const ISSBridgedOperation *op, uint64_t spaceID, CFTypeRef object) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, uint64_t, CFTypeRef))objc_msgSend)(
        allocated, op->initSel, spaceID, object);
}

static id create_with_uint32_and_object(const ISSBridgedOperation *op, uint32_t value, CFTypeRef object) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, selAlloc);
    return ((id (*)(id, SEL, uint32_t, CFTypeRef))objc_msgSend)(
        allocated, op->initSel, value, object);
}

static uint64_t extract_space_id_from_result(id result) {
    if (!result || !selSpaceID || !selRespondsToSelector) {
        return 0;
    }
    if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(result, selRespondsToSelector, selSpaceID)) {
        return 0;
    }
    return ((uint64_t (*)(id, SEL))objc_msgSend)(result, selSpaceID);
}

static void perform_and_release(id operation) {
    ((void (*)(id, SEL))objc_msgSend)(operation, selPerform);
    ((void (*)(id, SEL))objc_msgSend)(operation, selRelease);
}

static void release_operation(id operation) {
    if (operation) {
        ((void (*)(id, SEL))objc_msgSend)(operation, selRelease);
    }
}

bool iss_bridged_move_window(uint32_t windowID, uint64_t spaceID) {
    if (!iss_bridged_available()) {
        return false;
    }
    void *pool = objc_autoreleasePoolPush();
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
    CFArrayRef windows = CFArrayCreate(NULL, (const void **)&number, 1, &kCFTypeArrayCallBacks);
    CFRelease(number);

    id operation = create_with_object_and_space(&moveWindowsOp, windows, spaceID);
    CFRelease(windows);
    if (operation) {
        perform_and_release(operation);
    }
    objc_autoreleasePoolPop(pool);
    return operation != nil;
}

bool iss_bridged_add_window_to_spaces(uint32_t windowID,
                                      CFArrayRef spaceIDs,
                                      CFStringRef syncDisplayID) {
    if (!iss_bridged_pin_available() || !spaceIDs) {
        return false;
    }
    CFIndex count = CFArrayGetCount(spaceIDs);
    if (count == 0) {
        return false;
    }

    void *pool = objc_autoreleasePoolPush();
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
    CFArrayRef windows = CFArrayCreate(NULL, (const void **)&number, 1, &kCFTypeArrayCallBacks);
    CFRelease(number);

    bool ok = true;
    CFIndex dispatched = 0;
    for (CFIndex i = 0; i < count; i++) {
        CFNumberRef spNum = (CFNumberRef)CFArrayGetValueAtIndex(spaceIDs, i);
        uint64_t sid = 0;
        if (!spNum || CFGetTypeID(spNum) != CFNumberGetTypeID() ||
            !CFNumberGetValue(spNum, kCFNumberSInt64Type, &sid) || sid == 0) {
            continue;
        }
        id op = create_with_space_windows_options(&spaceAddRemoveOp, sid, windows, kSpaceAddOnlyOptions);
        if (!op) {
            ok = false;
            break;
        }
        perform_and_release(op);
        dispatched++;
    }
    CFRelease(windows);

    if (ok && dispatched > 0 && hasSyncFence && syncDisplayID) {
        id fence = create_with_object(&getCurrentSpaceOp, syncDisplayID);
        if (fence) {
            (void)((id (*)(id, SEL))objc_msgSend)(fence, selPerform);
            release_operation(fence);
        }
    }

    objc_autoreleasePoolPop(pool);
    return ok && dispatched > 0;
}

bool iss_bridged_remove_window_from_spaces(uint32_t windowID,
                                           CFArrayRef spaceIDs) {
    if (!iss_bridged_pin_available() || !spaceIDs || CFArrayGetCount(spaceIDs) == 0) {
        return false;
    }

    void *pool = objc_autoreleasePoolPush();
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
    CFArrayRef windows = CFArrayCreate(NULL, (const void **)&number, 1, &kCFTypeArrayCallBacks);
    CFRelease(number);

    id op = create_with_two_objects(&removeWindowsOp, windows, spaceIDs);
    CFRelease(windows);
    if (op) {
        perform_and_release(op);
    }
    objc_autoreleasePoolPop(pool);
    return op != nil;
}

static uint64_t lookup_named_carry_space(void) {
    id lookup = create_with_object(&spaceWithNameOp, kCarrySpaceName);
    if (!lookup) {
        return 0;
    }
    id result = ((id (*)(id, SEL))objc_msgSend)(lookup, selPerform);
    uint64_t sid = extract_space_id_from_result(result);
    release_operation(lookup);
    return sid;
}

void iss_bridged_carry_space_cleanup_orphaned(void) {
    if (!iss_bridged_carry_space_available()) {
        return;
    }
    void *pool = objc_autoreleasePoolPush();
    uint64_t sid = lookup_named_carry_space();
    if (sid != 0) {
        CFNumberRef spaceNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &sid);
        CFArrayRef spaces = CFArrayCreate(NULL, (const void **)&spaceNum, 1, &kCFTypeArrayCallBacks);
        CFRelease(spaceNum);
        id hide = create_with_array(&hideSpacesOp, spaces);
        CFRelease(spaces);
        id destroy = create_with_space(&spaceDestroyOp, sid);
        if (hide) {
            perform_and_release(hide);
        }
        if (destroy) {
            perform_and_release(destroy);
        }
    }
    objc_autoreleasePoolPop(pool);
}

uint64_t iss_bridged_carry_space_elevate(uint32_t windowID,
                                         uint64_t existingSpaceID,
                                         CFStringRef syncDisplayID) {
    if (windowID == 0 || !iss_bridged_carry_space_available()) {
        return 0;
    }
    void *pool = objc_autoreleasePoolPush();
    uint64_t sid = existingSpaceID;
    if (sid == 0) {
        sid = lookup_named_carry_space();
    }
    if (sid == 0) {
        CFDictionaryRef empty = CFDictionaryCreate(
            NULL, NULL, NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        id create = create_with_uint32_and_object(&spaceCreateOp, 1, empty);
        if (empty) {
            CFRelease(empty);
        }
        if (create) {
            id result = ((id (*)(id, SEL))objc_msgSend)(create, selPerform);
            sid = extract_space_id_from_result(result);
            release_operation(create);
        }
        if (sid == 0) {
            objc_autoreleasePoolPop(pool);
            return 0;
        }
        id setName = create_with_space_and_object(&spaceSetNameOp, sid, kCarrySpaceName);
        if (setName) {
            perform_and_release(setName);
        }
    }

    CFNumberRef winNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
    CFArrayRef windows = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
    CFRelease(winNum);

    CFNumberRef spaceNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &sid);
    CFArrayRef spaces = CFArrayCreate(NULL, (const void **)&spaceNum, 1, &kCFTypeArrayCallBacks);
    CFRelease(spaceNum);

    id setLevel = create_with_space_and_int32(&spaceSetAbsoluteLevelOp, sid, kCarrySpaceLevel);
    id show = create_with_array(&showSpacesOp, spaces);
    id add = create_with_space_windows_options(&spaceAddRemoveOp, sid, windows, kSpaceAddOnlyOptions);
    id fence = (hasSyncFence && syncDisplayID) ? create_with_object(&getCurrentSpaceOp, syncDisplayID) : nil;

    CFRelease(windows);
    CFRelease(spaces);

    if (!setLevel || !show || !add) {
        release_operation(setLevel);
        release_operation(show);
        release_operation(add);
        release_operation(fence);
        objc_autoreleasePoolPop(pool);
        return 0;
    }

    perform_and_release(setLevel);
    perform_and_release(show);
    perform_and_release(add);
    if (fence) {
        (void)((id (*)(id, SEL))objc_msgSend)(fence, selPerform);
        release_operation(fence);
    }

    objc_autoreleasePoolPop(pool);
    return sid;
}

void iss_bridged_carry_space_release(uint32_t windowID,
                                     uint64_t carrySpaceID,
                                     bool destroySpace) {
    if (carrySpaceID == 0 || !iss_bridged_carry_space_available()) {
        return;
    }
    void *pool = objc_autoreleasePoolPush();
    CFNumberRef spaceNum = CFNumberCreate(NULL, kCFNumberSInt64Type, &carrySpaceID);
    CFArrayRef spaces = CFArrayCreate(NULL, (const void **)&spaceNum, 1, &kCFTypeArrayCallBacks);
    CFRelease(spaceNum);

    if (windowID != 0) {
        CFNumberRef winNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
        CFArrayRef windows = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
        CFRelease(winNum);
        id remove = create_with_two_objects(&removeWindowsOp, windows, spaces);
        CFRelease(windows);
        if (remove) {
            perform_and_release(remove);
        }
    }

    id hide = create_with_array(&hideSpacesOp, spaces);
    CFRelease(spaces);
    if (hide) {
        perform_and_release(hide);
    }

    if (destroySpace) {
        id destroy = create_with_space(&spaceDestroyOp, carrySpaceID);
        if (destroy) {
            perform_and_release(destroy);
        }
    }
    objc_autoreleasePoolPop(pool);
}

static void append_space_id(CFMutableArrayRef array, uint64_t spaceID) {
    CFNumberRef num = CFNumberCreate(NULL, kCFNumberSInt64Type, &spaceID);
    if (num) {
        CFArrayAppendValue(array, num);
        CFRelease(num);
    }
}

bool iss_bridged_activate_space(uint64_t currentDisplaySpaceID,
                                CFStringRef displayID,
                                uint64_t spaceID,
                                const uint64_t *displaySpaceIDs,
                                size_t displaySpaceCount) {
    if (!iss_bridged_space_switch_available() || !displayID || spaceID == 0) {
        return false;
    }
    void *pool = objc_autoreleasePoolPush();

    CFNumberRef target = CFNumberCreate(NULL, kCFNumberSInt64Type, &spaceID);
    CFArrayRef shown = CFArrayCreate(NULL, (const void **)&target, 1, &kCFTypeArrayCallBacks);
    CFRelease(target);

    CFMutableArrayRef toHide = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (currentDisplaySpaceID != 0 && currentDisplaySpaceID != spaceID) {
        append_space_id(toHide, currentDisplaySpaceID);
    } else if (displaySpaceIDs) {
        for (size_t i = 0; i < displaySpaceCount; i++) {
            uint64_t sid = displaySpaceIDs[i];
            if (sid != 0 && sid != spaceID) {
                append_space_id(toHide, sid);
            }
        }
    }

    bool hasHide = CFArrayGetCount(toHide) > 0;
    id show = create_with_array(&showSpacesOp, shown);
    id hide = hasHide ? create_with_array(&hideSpacesOp, toHide) : nil;
    id setCurrent = create_with_object_and_space(&setCurrentSpaceOp, displayID, spaceID);
    id fence = hasSyncFence ? create_with_object(&getCurrentSpaceOp, displayID) : nil;

    CFRelease(shown);
    CFRelease(toHide);

    bool requiredOK = show && setCurrent && (!hasHide || hide);
    if (requiredOK) {
        perform_and_release(show);
        if (hide) perform_and_release(hide);
        perform_and_release(setCurrent);
        if (fence) {
            (void)((id (*)(id, SEL))objc_msgSend)(fence, selPerform);
            release_operation(fence);
        }
    } else {
        release_operation(show);
        release_operation(hide);
        release_operation(setCurrent);
        release_operation(fence);
    }

    objc_autoreleasePoolPop(pool);
    return requiredOK;
}

bool iss_bridged_move_window_and_activate_space(uint32_t windowID,
                                                const uint64_t *removeSpaceIDs,
                                                size_t removeSpaceCount,
                                                uint64_t currentDisplaySpaceID,
                                                CFStringRef displayID,
                                                uint64_t spaceID,
                                                const uint64_t *displaySpaceIDs,
                                                size_t displaySpaceCount) {
    if (!iss_bridged_space_switch_available() || !displayID || spaceID == 0) {
        return false;
    }
    void *pool = objc_autoreleasePoolPush();

    CFNumberRef winNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
    CFArrayRef windows = CFArrayCreate(NULL, (const void **)&winNum, 1, &kCFTypeArrayCallBacks);
    CFRelease(winNum);

    CFNumberRef target = CFNumberCreate(NULL, kCFNumberSInt64Type, &spaceID);
    CFArrayRef shown = CFArrayCreate(NULL, (const void **)&target, 1, &kCFTypeArrayCallBacks);
    CFRelease(target);

    CFMutableArrayRef toHide = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (currentDisplaySpaceID != 0 && currentDisplaySpaceID != spaceID) {
        append_space_id(toHide, currentDisplaySpaceID);
    } else if (displaySpaceIDs) {
        for (size_t i = 0; i < displaySpaceCount; i++) {
            uint64_t sid = displaySpaceIDs[i];
            if (sid != 0 && sid != spaceID) {
                append_space_id(toHide, sid);
            }
        }
    }

    CFMutableArrayRef toRemove = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (removeSpaceIDs && removeSpaceCount > 0) {
        for (size_t i = 0; i < removeSpaceCount; i++) {
            uint64_t sid = removeSpaceIDs[i];
            if (sid != 0 && sid != spaceID) {
                append_space_id(toRemove, sid);
            }
        }
    } else if (displaySpaceIDs) {
        for (size_t i = 0; i < displaySpaceCount; i++) {
            uint64_t sid = displaySpaceIDs[i];
            if (sid != 0 && sid != spaceID) {
                append_space_id(toRemove, sid);
            }
        }
    }

    bool hasHide = CFArrayGetCount(toHide) > 0;
    bool hasRemove = CFArrayGetCount(toRemove) > 0;

    // Allocate all required operations before dispatching any so nothing is half-applied on failure.
    id add = nil;
    id remove = nil;
    id move = nil;
    if (hasSpaceAddRemove) {
        add = create_with_space_windows_options(&spaceAddRemoveOp, spaceID, windows, kSpaceAddOnlyOptions);
        if (hasRemove) {
            remove = create_with_two_objects(&removeWindowsOp, windows, toRemove);
        }
    } else {
        move = create_with_object_and_space(&moveWindowsOp, windows, spaceID);
    }
    id show = create_with_array(&showSpacesOp, shown);
    id hide = hasHide ? create_with_array(&hideSpacesOp, toHide) : nil;
    id setCurrent = create_with_object_and_space(&setCurrentSpaceOp, displayID, spaceID);
    id fence = hasSyncFence ? create_with_object(&getCurrentSpaceOp, displayID) : nil;

    CFRelease(windows);
    CFRelease(shown);
    CFRelease(toHide);
    CFRelease(toRemove);

    bool requiredOK = show && setCurrent && (!hasHide || hide) &&
                      (hasSpaceAddRemove ? (add && (!hasRemove || remove)) : (move != nil));
    if (requiredOK) {
        if (hasSpaceAddRemove) {
            perform_and_release(add);
            perform_and_release(show);
            if (hide) perform_and_release(hide);
            perform_and_release(setCurrent);
            if (remove) perform_and_release(remove);
        } else {
            perform_and_release(show);
            perform_and_release(move);
            if (hide) perform_and_release(hide);
            perform_and_release(setCurrent);
        }
        if (fence) {
            (void)((id (*)(id, SEL))objc_msgSend)(fence, selPerform);
            release_operation(fence);
        }
    } else {
        release_operation(add);
        release_operation(remove);
        release_operation(move);
        release_operation(show);
        release_operation(hide);
        release_operation(setCurrent);
        release_operation(fence);
    }

    objc_autoreleasePoolPop(pool);
    return requiredOK;
}
