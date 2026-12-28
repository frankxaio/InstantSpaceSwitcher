#ifndef _ISS_H
#define _ISS_H

#include <stdbool.h>
#include <sys/types.h>
#include <CoreFoundation/CoreFoundation.h>

/** @brief Initialize resources
 * @return true on success, false on failure
 */
bool iss_init(void);

/** @brief Clean up resources */
void iss_destroy(void);

/** @brief The direction to switch spaces towards */
typedef enum {
    ISSDirectionLeft = 0,
    ISSDirectionRight = 1
} ISSDirection;

/**
 * @brief Describes the current space state for the active display.
 */
typedef struct {
    unsigned int currentIndex; /**< Zero-based index of the active space */
    unsigned int spaceCount;   /**< Total number of user-visible spaces */
    char displayID[128];       /**< UUID string of the display */
} ISSSpaceInfo;

/**
 * @brief Performs the space switch if the requested move is within bounds.
 * @param direction The direction to switch spaces towards
 * @return true if the switch was posted, false if blocked by bounds or errors
 */
bool iss_switch(ISSDirection direction);

/**
 * @brief Retrieves the current space info for the display where the cursor is located.
 * @param info Output pointer that receives the info struct.
 * @return true on success, false if unavailable (e.g. API failure)
 */
bool iss_get_space_info(ISSSpaceInfo *info);

/**
 * @brief Retrieves the current space info for the active menu-bar display.
 * @param info Output pointer that receives the info struct.
 * @return true on success, false if unavailable (e.g. API failure)
 */
bool iss_get_menubar_space_info(ISSSpaceInfo *info);

/**
 * @brief Retrieves the current space info for a specific display UUID.
 */
bool iss_get_space_info_for_display(const char *displayID, ISSSpaceInfo *info);

/**
 * @brief Retrieves the current space info for the display containing windowID,
 *        falling back to the cursor display if unavailable.
 */
bool iss_get_space_info_for_window(uint32_t windowID, ISSSpaceInfo *info);

/**
 * @brief Determines if a move in the given direction is allowed for the info.
 * @param info Space info snapshot.
 * @param direction Desired direction to move.
 * @return true if the move is permissible.
 */
bool iss_can_move(ISSSpaceInfo info, ISSDirection direction);

/**
 * @brief Attempts to switch directly to the provided space index.
 * @param targetIndex Zero-based index for the desired space.
 * @return true if the request succeeded (already on target or switches posted)
 */
bool iss_switch_to_index(unsigned int targetIndex);

/**
 * @brief Attempts to switch directly to the provided space index without
 *        restoring focus to the topmost window on the destination space.
 */
bool iss_switch_to_index_without_focus(unsigned int targetIndex);

/**
 * @brief Returns true if the most recent successful switch completed
 *        synchronously via direct SkyLight bridge operations.
 */
bool iss_last_switch_was_sync(void);

/**
 * @brief Fast check returning true if pid has a visible normal window on the
 *        cursor's display (zero CGS IPC when no Dock swipe is in flight).
 */
bool iss_is_app_visible_on_cursor_display(pid_t pid);

/**
 * @brief Clears cached carry-space state after display reconfiguration or wake.
 */
void iss_handle_display_or_wake_change(void);

/**
 * @brief Enables or disables interception of trackpad horizontal swipe gestures.
 *
 * When enabled, native horizontal dock-swipe gestures are suppressed and
 * replaced with instant space switches (no sliding animation).
 * @param enabled true to intercept, false to pass gestures through normally.
 */
void iss_set_swipe_override(bool enabled);

/**
 * @brief Callback invoked after any successful space switch.
 * @param newSpaceIndex Zero-based index of the space that was switched to.
 */
typedef void (*ISSSwitchCallback)(unsigned int newSpaceIndex);

/**
 * @brief Registers a callback invoked after each successful space switch.
 * @param callback Function pointer, or NULL to clear.
 */
void iss_set_switch_callback(ISSSwitchCallback callback);

/**
 * @brief Resets the predicted space indices so the next bounds check falls back
 * to live CGS data. Call this whenever the active space changes externally
 * (e.g. from activeSpaceDidChangeNotification).
 */
void iss_reset_predictions(void);

// MARK: - Public API

/**
 * @brief Returns true when App Exposé is currently active.
 * Detects a Dock layer-18 overlay combined with 1-2 layer-20 windows.
 */
bool iss_is_expose_active(void);

/**
 * @brief Returns true when Mission Control is currently active.
 * Detects a Dock layer-18 overlay combined with 3+ layer-20 windows.
 */
bool iss_is_mission_control_active(void);

/**
 * @brief Enables or disables experimental overlay detection.
 * When disabled, iss_is_expose_active() and iss_is_mission_control_active() always return false.
 * @param enabled true to enable detection, false to disable.
 */
void iss_set_overlay_detection_enabled(bool enabled);

/**
 * @brief Sets the gesture speed for swipe override
 * @param speed The velocity value for the gesture
 */
void iss_set_gesture_speed(double speed);

/** Collect window IDs without touching main-thread Space state. */
CFArrayRef iss_copy_app_windows(pid_t pid, bool visibleOnly) CF_RETURNS_RETAINED;

/** On the main thread, find another Space for the windows. Passing NULL for
 * outIndex instead tests whether any window is already on the current Space. */
bool iss_find_space_index_for_windows(CFArrayRef windows, unsigned int *outIndex);

/** Capture the focused window before the Dock starts changing focus. */
uint32_t iss_focused_window_id(void);

/**
 * @brief Moves the captured window to the specified zero-based space index.
 * @param targetIndex Zero-based index of the destination space.
 * @param followWindow If true, also switch to the destination space and focus the window.
 * @return true if accepted. Followed moves complete when the destination becomes visible.
 */
bool iss_move_window_to_index(uint32_t windowID, unsigned int targetIndex, bool followWindow);

typedef enum {
    ISSTransferIdle, ISSTransferWaiting, ISSTransferCancelled
} ISSWindowTransferStatus;

/** Complete a followed move on the main thread when the target Space is visible. */
ISSWindowTransferStatus iss_update_window_transfer(void);
void iss_cancel_window_transfer(void);

/** Pending focus expires on new input or timeout. Call on the main run loop. */
bool iss_window_focus_pending(void);
/** Try to focus the moved window after a Space change. */
void iss_try_pending_focus(void);

typedef bool (*ISSPidCheckCallback)(pid_t pid);
typedef void (*ISSHideAppCallback)(pid_t pid);

/**
 * @brief Hides other regular apps whose windows are only on the current space,
 *        and minimizes only the current-space windows of other regular apps
 *        that also have windows on other spaces.
 * @param frontmostPid The PID of the frontmost app to keep visible.
 * @param isRegularApp Predicate returning true if a PID is a regular GUI app.
 * @param hideApp Callback invoked to hide a single-space app.
 * @return true if the operation ran cleanly.
 */
bool iss_hide_others_in_current_space(pid_t frontmostPid,
                                      ISSPidCheckCallback isRegularApp,
                                      ISSHideAppCallback hideApp);

/**
 * @brief Enables or disables moving a dragged window to the next/previous space
 *        when held at the left or right screen edge.
 */
void iss_set_edge_drag_enabled(bool enabled);

/**
 * @brief Enables or disables opening Mission Control when dragging a window
 *        to the top edge of the screen.
 */
void iss_set_top_edge_mission_control_enabled(bool enabled);

/**
 * @brief Enables or disables carrying a held/dragged window across space switches.
 */
void iss_set_carry_held_window_enabled(bool enabled);

#endif /* _ISS_H */
