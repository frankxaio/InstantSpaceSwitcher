#include "event_serialize.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <string.h>

#pragma pack(push, 1)

typedef struct {
    uint32_t size;
    uint32_t type;
    uint32_t options;
    uint8_t depth;
    uint8_t reserved[3];
} IOHIDEventBase;

typedef struct {
    IOHIDEventBase base;
    int32_t position_x;
    int32_t position_y;
    int32_t position_z;
    uint32_t swipe_mask;
    uint16_t gesture_motion;
    uint16_t gesture_flavor;
    int32_t swipe_progress;
} IOHIDFluidTouchGestureData;

typedef struct {
    IOHIDEventBase base;
    int32_t velocity_x;
    int32_t velocity_y;
    int32_t velocity_z;
} IOHIDVelocityEventData;

typedef struct {
    uint64_t timestamp;
    uint64_t sender_id;
    uint32_t options;
    uint32_t attribute_length;
    uint32_t event_count;
} IOHIDSystemQueueElementHeader;

#pragma pack(pop)

_Static_assert(sizeof(IOHIDEventBase) == 16, "unexpected IOHID event base layout");
_Static_assert(sizeof(IOHIDFluidTouchGestureData) == 40,
               "unexpected IOHID fluid gesture layout");
_Static_assert(sizeof(IOHIDVelocityEventData) == 28,
               "unexpected IOHID velocity layout");
_Static_assert(sizeof(IOHIDSystemQueueElementHeader) == 28,
               "unexpected IOHID queue header layout");

static const uint32_t kIOHIDEventTypeVelocity = 9;
static const uint32_t kIOHIDEventTypeFluidTouchGesture = 23;
static const uint16_t kIOHIDGestureFlavorDockPrimary = 3;

static int32_t iss_double_to_fixed1616(double val) {
    double scaled = val * 65536.0;
    if (scaled > (double)INT32_MAX) {
        scaled = (double)INT32_MAX;
    } else if (scaled < (double)INT32_MIN) {
        scaled = (double)INT32_MIN;
    }
    int32_t fixed = (int32_t)scaled;
    if (fixed == 0 && val != 0.0) {
        return val > 0.0 ? 1 : -1;
    }
    return fixed;
}

static size_t write_iohid_payload(const ISSDockSwipeParams *params, uint8_t *payload) {
    bool include_velocity = (params->vel_x != 0.0 || params->vel_y != 0.0 || params->phase == 4);
    uint32_t event_count = include_velocity ? 2 : 1;
    size_t payload_length = sizeof(IOHIDSystemQueueElementHeader) + sizeof(IOHIDFluidTouchGestureData);
    if (include_velocity) {
        payload_length += sizeof(IOHIDVelocityEventData);
    }

    memset(payload, 0, payload_length);

    IOHIDSystemQueueElementHeader *header = (IOHIDSystemQueueElementHeader *)payload;
    uint64_t timestamp = params->timestamp;
    if (timestamp == 0) {
        timestamp = mach_absolute_time();
    }
    header->timestamp = timestamp;
    header->sender_id = 0;
    header->options = 0;
    header->attribute_length = 0;
    header->event_count = event_count;

    IOHIDFluidTouchGestureData *fluid = (IOHIDFluidTouchGestureData *)(payload + sizeof(IOHIDSystemQueueElementHeader));
    fluid->base.size = sizeof(IOHIDFluidTouchGestureData);
    fluid->base.type = kIOHIDEventTypeFluidTouchGesture;
    fluid->base.options = (uint32_t)((params->phase & 0xFF) << 24);
    fluid->base.depth = 0;
    fluid->position_x = iss_double_to_fixed1616(params->pos_x);
    fluid->position_y = iss_double_to_fixed1616(params->pos_y);
    fluid->position_z = 0;
    fluid->swipe_mask = (uint32_t)params->swipe_mask;
    fluid->gesture_motion = (uint16_t)params->motion;
    fluid->gesture_flavor = kIOHIDGestureFlavorDockPrimary;
    fluid->swipe_progress = iss_double_to_fixed1616(params->progress);

    if (include_velocity) {
        IOHIDVelocityEventData *velocity = (IOHIDVelocityEventData *)(payload + sizeof(IOHIDSystemQueueElementHeader) + sizeof(IOHIDFluidTouchGestureData));
        velocity->base.size = sizeof(IOHIDVelocityEventData);
        velocity->base.type = kIOHIDEventTypeVelocity;
        velocity->base.options = 0;
        velocity->base.depth = 1;
        velocity->velocity_x = iss_double_to_fixed1616(params->vel_x);
        velocity->velocity_y = iss_double_to_fixed1616(params->vel_y);
        velocity->velocity_z = 0;
    }

    return payload_length;
}

CGEventRef iss_augment_dock_swipe_event_with_params(CGEventRef event,
                                                    const ISSDockSwipeParams *params) {
    if (!event || !params) {
        return NULL;
    }

    CFDataRef data = CGEventCreateData(kCFAllocatorDefault, event);
    if (!data) {
        return NULL;
    }

    const uint8_t *bytes = CFDataGetBytePtr(data);
    CFIndex length = CFDataGetLength(data);

    // Verify format version 2 (first 4 bytes: 00 00 00 02)
    if (length < 4 || bytes[0] != 0 || bytes[1] != 0 || bytes[2] != 0 || bytes[3] != 2) {
        CFRelease(data);
        return NULL;
    }

    // Reserve room for the largest record and write directly into the final
    // buffer. Only the ended phase normally needs the optional velocity data.
    const CFIndex capacity = length + 4 + sizeof(IOHIDSystemQueueElementHeader)
        + sizeof(IOHIDFluidTouchGestureData) + sizeof(IOHIDVelocityEventData);
    CFMutableDataRef encoded = CFDataCreateMutableCopy(NULL, capacity, data);
    CFRelease(data);
    if (!encoded) return NULL;

    CFDataSetLength(encoded, capacity);
    uint8_t *tag = CFDataGetMutableBytePtr(encoded) + length;
    size_t payloadLength = write_iohid_payload(params, tag + 4);
    // Big-endian record length and field ID.
    tag[0] = (uint8_t)(payloadLength >> 8);
    tag[1] = (uint8_t)payloadLength;
    tag[2] = (uint8_t)(4205 >> 8);
    tag[3] = (uint8_t)4205;
    CFDataSetLength(encoded, length + 4 + (CFIndex)payloadLength);
    CGEventRef result = CGEventCreateFromData(NULL, encoded);
    CFRelease(encoded);
    return result;
}

CGEventRef iss_augment_dock_swipe_event(CGEventRef event) {
    if (!event) {
        return NULL;
    }

    ISSDockSwipeParams params = {
        .phase = CGEventGetIntegerValueField(event, (CGEventField)132),
        .motion = CGEventGetIntegerValueField(event, (CGEventField)123),
        .progress = CGEventGetDoubleValueField(event, (CGEventField)124),
        .pos_x = CGEventGetDoubleValueField(event, (CGEventField)125),
        .pos_y = CGEventGetDoubleValueField(event, (CGEventField)126),
        .vel_x = CGEventGetDoubleValueField(event, (CGEventField)129),
        .vel_y = CGEventGetDoubleValueField(event, (CGEventField)130),
        .swipe_mask = CGEventGetIntegerValueField(event, (CGEventField)115),
        .timestamp = CGEventGetTimestamp(event),
    };
    return iss_augment_dock_swipe_event_with_params(event, &params);
}
