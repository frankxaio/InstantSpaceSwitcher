#ifndef EVENT_SERIALIZE_H
#define EVENT_SERIALIZE_H

#include <ApplicationServices/ApplicationServices.h>
#include <stdint.h>

typedef struct {
    int64_t phase;
    int64_t motion;
    double progress;
    double pos_x;
    double pos_y;
    double vel_x;
    double vel_y;
    int64_t swipe_mask;
    uint64_t timestamp;
} ISSDockSwipeParams;

/**
 * @brief Augments a synthetic dock-swipe CGEvent with the raw IOHID payload
 * that macOS 27 requires to recognize synthetic trackpad swipe gestures,
 * using caller-supplied gesture parameters.
 *
 * The returned event is retained and the caller is responsible for releasing it.
 *
 * @param event A synthetic dock-swipe CGEvent.
 * @param params Gesture parameters to encode into the raw IOHID payload.
 * @return A retained, augmented CGEventRef, or NULL on failure.
 */
CGEventRef iss_augment_dock_swipe_event_with_params(CGEventRef event,
                                                    const ISSDockSwipeParams *params);

/**
 * @brief Augments a synthetic dock-swipe CGEvent with the raw IOHID payload
 * that macOS 27 requires to recognize synthetic trackpad swipe gestures.
 *
 * The returned event is retained and the caller is responsible for releasing it.
 *
 * @param event A synthetic dock-swipe CGEvent with the public gesture fields set.
 * @return A retained, augmented CGEventRef, or NULL on failure.
 */
CGEventRef iss_augment_dock_swipe_event(CGEventRef event);

#endif /* EVENT_SERIALIZE_H */
