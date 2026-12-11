/* src/socket.c - Unix Domain Socket IPC Implementation */
#define _POSIX_C_SOURCE 200809L

#include "socket.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define LOG(fmt, ...) SNAPPY_LOG("Socket", fmt, ##__VA_ARGS__)
#define VLOG(fmt, ...) SNAPPY_VLOG("Socket", fmt, ##__VA_ARGS__)

static int server_fd = -1;
static int lock_fd = -1;
static dev_t bound_sock_dev = 0;
static ino_t bound_sock_ino = 0;
static bool has_bound_sock = false;

static void build_runtime_path(char *buf, size_t buf_size, const char *ext) {
  if (buf[0] != '\0')
    return;

  const char *xdg = getenv("XDG_RUNTIME_DIR");
  if (xdg && xdg[0] != '\0') {
    snprintf(buf, buf_size, "%s/snappy-switcher.%s", xdg, ext);
  } else {
    snprintf(buf, buf_size, "/tmp/snappy-switcher-%d.%s", (int)getuid(), ext);
  }
}

/* Build the socket path once, return the same buffer thereafter.
 * Prefers $XDG_RUNTIME_DIR (mode 0700, per-user tmpdir on systemd/elogind),
 * falls back to /tmp/snappy-switcher-<UID>.sock for non-systemd setups. */
const char *get_socket_path(void) {
  static char path[256] = {0};
  build_runtime_path(path, sizeof(path), "sock");
  return path;
}

/* Build the daemon lock path once, return the same buffer thereafter. */
const char *get_lock_path(void) {
  static char path[256] = {0};
  build_runtime_path(path, sizeof(path), "lock");
  return path;
}

/* Acquire exclusive non-blocking daemon lock.
 * Returns 0 on success, 1 if held by another process, -1 on OS error. */
int acquire_daemon_lock(void) {
  if (lock_fd >= 0)
    return 0;

  const char *lock_path = get_lock_path();
  int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) {
    LOG("Failed to open lockfile %s: %s", lock_path, strerror(errno));
    return -1;
  }

  if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
    lock_fd = fd;
    return 0;
  }

  int err = errno;
  close(fd);
  if (err == EWOULDBLOCK || err == EAGAIN)
    return 1;

  LOG("Failed to lock %s: %s", lock_path, strerror(err));
  return -1;
}

/* Release daemon lock (closes FD; does NOT unlink lockfile). */
void release_daemon_lock(void) {
  if (lock_fd >= 0) {
    flock(lock_fd, LOCK_UN);
    close(lock_fd);
    lock_fd = -1;
  }
}

/* Validate socket path length and initialize sockaddr_un */
static bool init_sockaddr(struct sockaddr_un *addr, const char *sock_path) {
  size_t len = strlen(sock_path);
  if (len >= sizeof(addr->sun_path))
    return false;

  memset(addr, 0, sizeof(*addr));
  addr->sun_family = AF_UNIX;
  memcpy(addr->sun_path, sock_path, len + 1);
  return true;
}

/* Create AF_UNIX stream socket with FD_CLOEXEC set */
static int create_unix_socket(void) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;

  if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
    LOG("Warning: Failed to set FD_CLOEXEC on socket: %s", strerror(errno));
  }
  return fd;
}

/* Unlink sock_path only if it matches our recorded (st_dev, st_ino) */
static void unlink_if_owned(const char *sock_path) {
  if (!has_bound_sock) {
    VLOG("Skipping unlink of %s (no bound socket recorded)", sock_path);
    return;
  }

  struct stat st;
  if (lstat(sock_path, &st) == 0 && st.st_dev == bound_sock_dev &&
      st.st_ino == bound_sock_ino) {
    if (unlink(sock_path) < 0 && errno != ENOENT) {
      LOG("Warning: Could not remove socket %s: %s", sock_path,
          strerror(errno));
    }
  } else {
    VLOG("Skipping unlink of %s (owned by another instance)", sock_path);
  }
}

/* Set socket to non-blocking */
static int set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags == -1)
    return -1;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* Initialize server socket */
int init_server(void) {
  const char *sock_path = get_socket_path();
  struct sockaddr_un addr;
  if (!init_sockaddr(&addr, sock_path)) {
    LOG("Socket path too long: %s", sock_path);
    return -1;
  }

  has_bound_sock = false;
  bound_sock_dev = 0;
  bound_sock_ino = 0;

  /* Remove old socket file - handles zombie instances from crashes */
  if (unlink(sock_path) == 0) {
    VLOG("Removed stale socket file from previous instance");
  } else if (errno != ENOENT) {
    LOG("Warning: Could not remove old socket: %s", strerror(errno));
  }

  server_fd = create_unix_socket();
  if (server_fd < 0) {
    LOG("Failed to create socket: %s", strerror(errno));
    return -1;
  }

  if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    LOG("Failed to bind socket: %s", strerror(errno));
    close(server_fd);
    server_fd = -1;
    return -1;
  }

  struct stat st;
  if (lstat(sock_path, &st) == 0) {
    bound_sock_dev = st.st_dev;
    bound_sock_ino = st.st_ino;
    has_bound_sock = true;
  } else {
    LOG("Warning: Could not stat bound socket %s: %s", sock_path,
        strerror(errno));
  }

  /* Secure socket: owner read/write only (prevents local user attacks) */
  if (chmod(sock_path, 0600) < 0) {
    LOG("Warning: Could not secure socket permissions: %s", strerror(errno));
  }

  if (listen(server_fd, 5) < 0) {
    LOG("Failed to listen: %s", strerror(errno));
    close(server_fd);
    server_fd = -1;
    unlink_if_owned(sock_path);
    has_bound_sock = false;
    bound_sock_dev = 0;
    bound_sock_ino = 0;
    return -1;
  }

  if (set_nonblocking(server_fd) < 0) {
    LOG("Failed to set non-blocking: %s", strerror(errno));
  }

  VLOG("Server listening on %s", sock_path);
  return server_fd;
}

/* Cleanup server */
void cleanup_server(int srv_fd) {
  if (srv_fd >= 0) {
    close(srv_fd);
  }
  unlink_if_owned(get_socket_path());
  server_fd = -1;
  has_bound_sock = false;
  bound_sock_dev = 0;
  bound_sock_ino = 0;
  VLOG("Server cleaned up");
}

/* Client: Send command to daemon */
int send_command(const char *cmd) {
  const char *sock_path = get_socket_path();
  struct sockaddr_un addr;
  if (!init_sockaddr(&addr, sock_path)) {
    LOG("Socket path too long: %s", sock_path);
    return -1;
  }

  int sock = create_unix_socket();
  if (sock < 0) {
    LOG("Failed to create client socket: %s", strerror(errno));
    return -1;
  }

  if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    LOG("Failed to connect to daemon: %s", strerror(errno));
    close(sock);
    return -1;
  }

  /* EINTR-safe write */
  size_t total = 0;
  size_t len = strlen(cmd);
  while (total < len) {
    ssize_t written = write(sock, cmd + total, len - total);
    if (written < 0) {
      if (errno == EINTR)
        continue;
      LOG("Failed to send command: %s", strerror(errno));
      close(sock);
      return -1;
    }
    total += (size_t)written;
  }

  close(sock);
  return 0;
}

/* Check if daemon is running */
bool is_daemon_running(void) {
  const char *sock_path = get_socket_path();
  struct sockaddr_un addr;
  if (!init_sockaddr(&addr, sock_path))
    return false;

  int sock = create_unix_socket();
  if (sock < 0)
    return false;

  int result = connect(sock, (struct sockaddr *)&addr, sizeof(addr));
  close(sock);

  return result == 0;
}
