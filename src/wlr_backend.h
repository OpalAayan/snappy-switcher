/* src/wlr_backend.h - wlr-foreign-toplevel-management backend */
#ifndef WLR_BACKEND_H
#define WLR_BACKEND_H

#include "backend.h"
#include "data.h"

/* Initialize wlr backend */
int wlr_backend_init(void);

/* Cleanup wlr backend */
void wlr_backend_cleanup(void);

/* Get windows via wlr protocol */
int wlr_get_windows(AppState *state, Config *config, bool is_linear);

/* Activate window via wlr protocol */
void wlr_activate_window(const char *identifier);

/* Get backend name */
const char *wlr_get_name(void);

/* Get the wlr display FD for polling (-1 if not initialized) */
int wlr_backend_get_fd(void);

/* Dispatch pending wlr events (call when the FD is readable).
 * Returns 0 on success, -1 on disconnect or error. */
int wlr_backend_dispatch(void);

#endif /* WLR_BACKEND_H */
