#ifndef BRIDGED_OPS_H
#define BRIDGED_OPS_H

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Returns true when the private SkyLight window-management operations
 * exist with the expected method signatures.
 */
bool iss_bridged_available(void);

/**
 * @brief Moves a window to a managed space without activating it.
 * @return true if the operation was created and dispatched (it applies asynchronously).
 */
bool iss_bridged_move_window(uint32_t windowID, uint64_t spaceID);

#endif /* BRIDGED_OPS_H */
