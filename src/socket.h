/* src/socket.h - Unix Domain Socket IPC */
#ifndef SOCKET_H
#define SOCKET_H

#include <stdbool.h>

/* Compute the runtime socket path.
 * Uses $XDG_RUNTIME_DIR/snappy-switcher.sock when available,
 * falls back to /tmp/snappy-switcher-<UID>.sock otherwise.
 * Returns a pointer to an internal static buffer (do NOT free). */
const char *get_socket_path(void);

/* Compute the runtime daemon lock path ($XDG_RUNTIME_DIR/snappy-switcher.lock
 * or /tmp/snappy-switcher-<UID>.lock). Internal static buffer (do NOT free). */
const char *get_lock_path(void);

/* Acquire exclusive non-blocking daemon lock.
 * Returns 0 on success, 1 if held by another process, -1 on OS error. */
int acquire_daemon_lock(void);

/* Release daemon lock (closes FD; does NOT unlink lockfile). */
void release_daemon_lock(void);

/* Commands */
#define CMD_NEXT "NEXT"
#define CMD_PREV "PREV"
#define CMD_SELECT "SELECT"
#define CMD_TOGGLE "TOGGLE"
#define CMD_HIDE "HIDE"
#define CMD_QUIT "QUIT"
#define CMD_RELOAD "RELOAD"

/* Server functions (daemon) */
int init_server(void);
void cleanup_server(int srv_fd);

/* Client functions */
int send_command(const char *cmd);

/* Check if daemon is running */
bool is_daemon_running(void);

#endif /* SOCKET_H */
