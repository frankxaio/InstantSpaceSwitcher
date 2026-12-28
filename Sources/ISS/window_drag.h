#ifndef WINDOW_DRAG_H
#define WINDOW_DRAG_H

#include <stdbool.h>
#include <stdint.h>

#include "include/ISS.h"

typedef void (*ISSEdgeDragCallback)(uint32_t windowID, ISSDirection direction);
typedef void (*ISSDragReleaseCallback)(uint32_t windowID);

bool iss_drag_tracker_start(ISSEdgeDragCallback edgeCallback, ISSDragReleaseCallback releaseCallback);
void iss_drag_tracker_stop(void);

void iss_drag_set_edge_enabled(bool enabled);
void iss_drag_set_top_edge_enabled(bool enabled);
void iss_drag_set_carry_enabled(bool enabled);
void iss_drag_mark_window_moved(uint32_t windowID);

/**
 * @brief Returns the window ID currently being dragged or held on its titlebar,
 *        or 0 if no window is being held/dragged (or carry is disabled).
 */
uint32_t iss_drag_get_carried_window(void);

#endif /* WINDOW_DRAG_H */
