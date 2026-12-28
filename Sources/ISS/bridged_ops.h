#ifndef BRIDGED_OPS_H
#define BRIDGED_OPS_H

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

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
 * @brief Returns true when the private SkyLight space-pinning operations exist
 * (add window to multiple spaces without detaching + remove from spaces).
 */
bool iss_bridged_pin_available(void);

/**
 * @brief Attaches a window to every 64-bit space ID in spaceIDs without
 * removing its existing space membership, optionally waiting on a synchronous
 * WMBridge barrier on syncDisplayID so WindowManager commits before switching.
 */
bool iss_bridged_add_window_to_spaces(uint32_t windowID,
                                      CFArrayRef spaceIDs,
                                      CFStringRef syncDisplayID);

/**
 * @brief Removes a window from every 64-bit space ID in spaceIDs.
 */
bool iss_bridged_remove_window_from_spaces(uint32_t windowID,
                                           CFArrayRef spaceIDs);

/**
 * @brief Moves a window to a managed space without activating it.
 * @return true if the operation was created and dispatched (it applies asynchronously).
 */
bool iss_bridged_move_window(uint32_t windowID, uint64_t spaceID);

/**
 * @brief Returns true when named carry-overlay space operations exist with
 * the expected method signatures.
 */
bool iss_bridged_carry_space_available(void);

/**
 * @brief Elevates windowID onto an unmanaged named level-1 overlay space
 * (creating and naming one if existingSpaceID is 0 and none is found),
 * optionally waiting on a synchronous WMBridge barrier on syncDisplayID.
 * @return The carry space ID on success, or 0 on failure.
 */
uint64_t iss_bridged_carry_space_elevate(uint32_t windowID,
                                         uint64_t existingSpaceID,
                                         CFStringRef syncDisplayID);

/**
 * @brief Detaches windowID (when non-zero) from carrySpaceID and hides it,
 * optionally destroying the carry space.
 */
void iss_bridged_carry_space_release(uint32_t windowID,
                                     uint64_t carrySpaceID,
                                     bool destroySpace);

/**
 * @brief Looks up and destroys any orphaned named carry space left behind by
 * a previous unclean exit.
 */
void iss_bridged_carry_space_cleanup_orphaned(void);

/**
 * @brief Activates spaceID directly via SkyLight bridged ops without moving windows.
 */
bool iss_bridged_activate_space(uint64_t currentDisplaySpaceID,
                                CFStringRef displayID,
                                uint64_t spaceID,
                                const uint64_t *displaySpaceIDs,
                                size_t displaySpaceCount);

/**
 * @brief Switches instantaneously while keeping windowID attached to both
 * spaces so it does not disappear during the transition.
 */
bool iss_bridged_move_window_and_activate_space(uint32_t windowID,
                                                const uint64_t *removeSpaceIDs,
                                                size_t removeSpaceCount,
                                                uint64_t currentDisplaySpaceID,
                                                CFStringRef displayID,
                                                uint64_t spaceID,
                                                const uint64_t *displaySpaceIDs,
                                                size_t displaySpaceCount);

#endif /* BRIDGED_OPS_H */
