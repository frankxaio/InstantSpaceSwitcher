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
} ISSBridgedOperation;

static ISSBridgedOperation moveWindowsOp = {
    "SLSBridgedMoveWindowsToManagedSpaceOperation", "initWithWindows:spaceID:", "@@:@Q", Nil};

static const char *kPerformSelector = "performWithWMBridgeDelegate";
static const char *kPerformSignature = "v@:";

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

static bool resolve_operation(ISSBridgedOperation *op) {
    Class cls = objc_getClass(op->className);
    if (!cls || !method_matches(cls, op->initSelector, op->initSignature) ||
        !method_matches(cls, kPerformSelector, kPerformSignature)) {
        return false;
    }
    op->cls = cls;
    return true;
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

static id create_with_object_and_space(const ISSBridgedOperation *op, CFTypeRef object, uint64_t spaceID) {
    id allocated = ((id (*)(Class, SEL))objc_msgSend)(op->cls, sel_registerName("alloc"));
    return ((id (*)(id, SEL, CFTypeRef, uint64_t))objc_msgSend)(
        allocated, sel_registerName(op->initSelector), object, spaceID);
}

static void perform_and_release(id operation) {
    ((void (*)(id, SEL))objc_msgSend)(operation, sel_registerName(kPerformSelector));
    ((void (*)(id, SEL))objc_msgSend)(operation, sel_registerName("release"));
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
