#ifndef BRIDGED_OPS_H
#define BRIDGED_OPS_H

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Returns true when the private SkyLight window-move operation exists
 * with the expected method signatures.
 */
bool iss_bridged_available(void);

/**
 * @brief Returns true when the private SkyLight space-activation operations
 * also exist with the expected method signatures.
 */
bool iss_bridged_space_switch_available(void);

/**
 * @brief Moves a window to a managed space without activating it.
 * @return true if the operation was created and dispatched (it applies asynchronously).
 */
bool iss_bridged_move_window(uint32_t windowID, uint64_t spaceID);

/**
 * @brief Atomically moves a window to a managed space and activates that space
 * on its display in a single SkyLight WMBridge burst (eliminates blink).
 * @param windowID The window to move.
 * @param displayID Display identifier from CGSCopyManagedDisplaySpaces.
 * @param spaceID Target space ID.
 * @param displaySpaceIDs Every space ID on that display (CFNumber, 64-bit).
 * @return true if all operations were created and dispatched.
 */
bool iss_bridged_move_window_and_activate_space(uint32_t windowID,
                                                CFStringRef displayID,
                                                uint64_t spaceID,
                                                CFArrayRef displaySpaceIDs);

#endif /* BRIDGED_OPS_H */
