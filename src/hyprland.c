/* src/hyprland.c - Hyprland IPC and Data Management */
#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>

#include "hyprland.h"
#include "config.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>

#define LOG(fmt, ...) SNAPPY_LOG("Hyprland", fmt, ##__VA_ARGS__)
#define VLOG(fmt, ...) SNAPPY_VLOG("Hyprland", fmt, ##__VA_ARGS__)
#define BUFFER_SIZE 65536
#define INITIAL_CAPACITY 32

/* Cached dispatch syntax flag: true = Lua (v0.55+ with hyprland.lua),
 * false = legacy hyprlang (pre-0.55 or 0.55 with hyprland.conf). */
static bool use_lua_dispatch = false;

static const volatile sig_atomic_t *abort_flag = NULL;

void hyprland_set_abort_flag(const volatile sig_atomic_t *flag) {
  abort_flag = flag;
}

static bool is_aborted(void) { return abort_flag && *abort_flag != 0; }

static char *get_socket_path(void);
static char *hyprland_request(const char *cmd);

/*
 * Probe Hyprland IPC to determine the correct dispatch syntax.
 *
 * Strategy:
 *   1. Request "j/status" (Hyprland 0.57+) — returns JSON with "configProvider".
 *   2. Fallback (Hyprland <= 0.56): request "j/version" — parse major.minor to
 *      check for >= 0.55, then request "systeminfo" and check "configProvider: lua".
 *
 * This runs once during backend init; the result is cached in
 * `use_lua_dispatch`.
 */
static void detect_dispatch_syntax(void) {
  use_lua_dispatch = false;

  /* Fast path (Hyprland 0.57+): j/status returns configProvider directly */
  char *status_resp = hyprland_request("j/status");
  if (status_resp && !strstr(status_resp, "unknown request")) {
    struct json_object *root = json_tokener_parse(status_resp);
    if (root && json_object_is_type(root, json_type_object)) {
      struct json_object *prov_obj = NULL;
      const char *provider = NULL;
      if (json_object_object_get_ex(root, "configProvider", &prov_obj) && prov_obj)
        provider = json_object_get_string(prov_obj);
      use_lua_dispatch = (provider && strcmp(provider, "lua") == 0);
      VLOG("Detected configProvider '%s' via j/status (%s dispatch)",
           provider ? provider : "unknown", use_lua_dispatch ? "Lua" : "legacy");
      json_object_put(root);
    } else {
      if (root)
        json_object_put(root);
      LOG("Failed to parse j/status JSON, defaulting to legacy dispatch");
    }
    free(status_resp);
    return;
  }
  free(status_resp);

  /* Fallback (Hyprland <= 0.56): Check Hyprland version via j/version */
  char *ver_resp = hyprland_request("j/version");
  if (!ver_resp) {
    LOG("Failed to query Hyprland j/version, defaulting to legacy dispatch");
    return;
  }

  struct json_object *ver_root = json_tokener_parse(ver_resp);
  free(ver_resp);
  if (!ver_root || !json_object_is_type(ver_root, json_type_object)) {
    if (ver_root)
      json_object_put(ver_root);
    LOG("Could not parse Hyprland j/version JSON, defaulting to legacy dispatch");
    return;
  }

  struct json_object *ver_obj = NULL;
  const char *ver_str = NULL;
  if (json_object_object_get_ex(ver_root, "version", &ver_obj) && ver_obj)
    ver_str = json_object_get_string(ver_obj);
  if ((!ver_str || !*ver_str) &&
      json_object_object_get_ex(ver_root, "tag", &ver_obj) && ver_obj)
    ver_str = json_object_get_string(ver_obj);

  int major = -1, minor = -1;
  bool parsed = false;
  if (ver_str) {
    const char *s = ver_str;
    if (*s == 'v' || *s == 'V')
      s++;
    if (sscanf(s, "%d.%d", &major, &minor) == 2 && major >= 0 && minor >= 0)
      parsed = true;
  }

  json_object_put(ver_root);

  if (!parsed) {
    LOG("Could not parse Hyprland version, defaulting to legacy dispatch");
    return;
  }

  VLOG("Detected Hyprland version: v%d.%d", major, minor);

  /* Pre-0.55 — always legacy */
  if (major == 0 && minor < 55) {
    VLOG("Version < 0.55, using legacy dispatch syntax");
    return;
  }

  /* Step 2: Version >= 0.55 — check config provider */
  char *info_resp = hyprland_request("systeminfo");
  if (!info_resp) {
    LOG("Failed to query systeminfo, defaulting to legacy dispatch");
    return;
  }

  if (strstr(info_resp, "configProvider: lua") != NULL) {
    use_lua_dispatch = true;
    VLOG("Config provider is Lua, using Lua dispatch syntax");
  } else {
    VLOG("Config provider is not Lua (likely hyprlang), using legacy dispatch");
  }

  free(info_resp);
}

int hyprland_backend_init(void) {
  char *socket_path = get_socket_path();
  if (!socket_path) {
    LOG("HYPRLAND_INSTANCE_SIGNATURE or XDG_RUNTIME_DIR not set");
    return -1;
  }

  /* Test if socket exists */
  if (access(socket_path, F_OK) != 0) {
    free(socket_path);
    LOG("Hyprland socket not found");
    return -1;
  }

  free(socket_path);

  /* Probe IPC once to determine dispatch syntax */
  detect_dispatch_syntax();

  return 0;
}

void hyprland_backend_cleanup(void) {
  /* Nothing to cleanup for Hyprland backend */
}

const char *hyprland_get_name(void) { return "hyprland"; }

/* --- Memory Management --- */
void app_state_init(AppState *state) {
  if (!state)
    return;
  memset(state, 0, sizeof(*state));
  state->width = 200; /* Default safe size */
  state->height = 100;
}

void window_info_free(WindowInfo *info) {
  if (info) {
    free(info->address);
    free(info->title);
    free(info->class_name);
    free(info->workspace_name);
    memset(info, 0, sizeof(WindowInfo));
  }
}

void app_state_free(AppState *state) {
  if (state) {
    if (state->windows) {
      for (int i = 0; i < state->count; i++) {
        window_info_free(&state->windows[i]);
      }
      free(state->windows);
    }
    state->windows = NULL;
    state->count = 0;
    state->capacity = 0;
    free(state->error_message);
    state->error_message = NULL;
  }
}

static char *safe_strdup(const char *str) { return strdup(str ? str : ""); }

int app_state_add(AppState *state, WindowInfo *info) {
  if (state->count >= state->capacity) {
    int new_cap = state->capacity == 0 ? INITIAL_CAPACITY : state->capacity * 2;
    WindowInfo *new_ptr = realloc(state->windows, new_cap * sizeof(WindowInfo));
    if (!new_ptr)
      return -1;
    state->windows = new_ptr;
    state->capacity = new_cap;
  }
  state->windows[state->count++] = *info;
  return 0;
}

/* --- Sorting (Stable MRU) --- */
static int compare_mru(const void *a, const void *b) {
  const WindowInfo *wa = (const WindowInfo *)a;
  const WindowInfo *wb = (const WindowInfo *)b;

  int diff = wa->focus_history_id - wb->focus_history_id;
  if (diff != 0)
    return diff;

  const char *addr_a = wa->address ? wa->address : "";
  const char *addr_b = wb->address ? wb->address : "";
  return strcmp(addr_a, addr_b);
}

/* --- Sorting (Linear: workspace_id ASC, workspace_name ASC, address ASC) --- */
static int compare_linear(const void *a, const void *b) {
  const WindowInfo *wa = (const WindowInfo *)a;
  const WindowInfo *wb = (const WindowInfo *)b;

  if (wa->workspace_id != wb->workspace_id)
    return wa->workspace_id - wb->workspace_id;

  const char *name_a = wa->workspace_name ? wa->workspace_name : "";
  const char *name_b = wb->workspace_name ? wb->workspace_name : "";
  int name_diff = strcmp(name_a, name_b);
  if (name_diff != 0)
    return name_diff;

  const char *addr_a = wa->address ? wa->address : "";
  const char *addr_b = wb->address ? wb->address : "";
  return strcmp(addr_a, addr_b);
}

/* --- IPC --- */
static char *get_socket_path(void) {
  const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
  const char *xdg = getenv("XDG_RUNTIME_DIR");
  if (!sig || !xdg)
    return NULL;

  size_t len = strlen(xdg) + strlen(sig) + 32;
  char *path = malloc(len);
  if (path)
    snprintf(path, len, "%s/hypr/%s/.socket.sock", xdg, sig);
  return path;
}

static char *hyprland_request(const char *cmd) {
  if (!cmd || is_aborted())
    return NULL;

  char *path = get_socket_path();
  if (!path)
    return NULL;

  struct sockaddr_un addr = {0};
  if (strlen(path) >= sizeof(addr.sun_path)) {
    LOG("Hyprland socket path too long (%zu bytes)", strlen(path));
    free(path);
    return NULL;
  }

  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    free(path);
    return NULL;
  }

  if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
    LOG("Failed to set FD_CLOEXEC on IPC socket: %s", strerror(errno));

  struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0)
    LOG("Failed to set SO_RCVTIMEO on IPC socket: %s", strerror(errno));
  if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0)
    LOG("Failed to set SO_SNDTIMEO on IPC socket: %s", strerror(errno));

  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
  free(path);

  if (is_aborted()) {
    close(fd);
    return NULL;
  }

  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    if (!is_aborted())
      LOG("IPC connect failed: %s", strerror(errno));
    close(fd);
    return NULL;
  }

  /* EINTR-safe write */
  size_t cmd_len = strlen(cmd);
  size_t written_total = 0;
  while (written_total < cmd_len) {
    if (is_aborted()) {
      close(fd);
      return NULL;
    }
    ssize_t w = write(fd, cmd + written_total, cmd_len - written_total);
    if (w <= 0) {
      if (w < 0 && errno == EINTR && !is_aborted())
        continue;
      close(fd);
      return NULL;
    }
    written_total += (size_t)w;
  }

  size_t capacity = BUFFER_SIZE;
  char *resp = malloc(capacity);
  if (!resp) {
    close(fd);
    return NULL;
  }
  size_t total = 0;
  ssize_t n;

  while ((n = read(fd, resp + total, capacity - total - 1)) != 0) {
    if (n < 0) {
      if (errno == EINTR && !is_aborted())
        continue;
      /* Real error, timeout, or aborted */
      free(resp);
      close(fd);
      return NULL;
    }
    total += (size_t)n;
    if (total >= capacity - 1) {
      capacity *= 2;
      char *tmp = realloc(resp, capacity);
      if (!tmp) {
        free(resp);
        close(fd);
        return NULL;
      }
      resp = tmp;
    }
  }
  resp[total] = '\0';
  close(fd);
  return resp;
}

/* --- Active Workspace Query --- */

typedef struct {
  bool valid;
  bool has_id;
  int id;
  char name[256];
  char address[256];
} ActiveWorkspace;

/*
 * Query Hyprland for the currently focused workspace.
 * Populates out->valid = true if at least one identifier (id, name, address)
 * was retrieved.
 */
static void get_active_workspace(ActiveWorkspace *out) {
  memset(out, 0, sizeof(*out));

  char *json_str = hyprland_request("j/activeworkspace");
  if (!json_str) {
    LOG("Failed to query active workspace");
    return;
  }

  struct json_object *root = json_tokener_parse(json_str);
  free(json_str);

  if (!root || !json_object_is_type(root, json_type_object)) {
    if (root)
      json_object_put(root);
    LOG("Failed to parse active workspace JSON");
    return;
  }

  struct json_object *id_obj = NULL, *name_obj = NULL, *addr_obj = NULL;
  if (json_object_object_get_ex(root, "id", &id_obj) && id_obj &&
      !json_object_is_type(id_obj, json_type_null)) {
    out->has_id = true;
    out->id = json_object_get_int(id_obj);
  }
  if (json_object_object_get_ex(root, "name", &name_obj) && name_obj) {
    const char *s = json_object_get_string(name_obj);
    if (s && *s)
      snprintf(out->name, sizeof(out->name), "%s", s);
  }
  if (json_object_object_get_ex(root, "address", &addr_obj) && addr_obj) {
    const char *s = json_object_get_string(addr_obj);
    if (s && *s)
      snprintf(out->address, sizeof(out->address), "%s", s);
  }

  out->valid = (out->has_id || out->name[0] != '\0' || out->address[0] != '\0');
  if (out->valid) {
    if (out->has_id) {
      VLOG("Active workspace: id=%d, name='%s', address='%s'", out->id,
           out->name, out->address);
    } else {
      VLOG("Active workspace: id=(none), name='%s', address='%s'", out->name,
           out->address);
    }
  }

  json_object_put(root);
}

/* --- JSON Parsing --- */

/*
 * Parse the Hyprland client list JSON into AppState.
 *
 * target_ws:       if non-NULL and target_ws->valid, only include windows
 *                  matching this workspace (by address, name, or id).
 * ignore_pinned:   skip pinned (always-on-top, all-workspace) windows.
 * ignore_special:  skip windows on special (scratchpad) workspaces.
 */
static int parse_clients(const char *json_str, AppState *state,
                         const ActiveWorkspace *target_ws, bool ignore_pinned,
                         bool ignore_special) {
  struct json_object *root = json_tokener_parse(json_str);
  if (!root || !json_object_is_type(root, json_type_array)) {
    if (root)
      json_object_put(root);
    return -1;
  }

  size_t len = json_object_array_length(root);
  for (size_t i = 0; i < len; i++) {
    struct json_object *obj = json_object_array_get_idx(root, i);
    struct json_object *ws_obj = NULL, *ws_id = NULL, *ws_name = NULL,
                       *ws_type = NULL, *ws_addr = NULL, *addr = NULL,
                       *title = NULL, *cls = NULL, *focus = NULL,
                       *floating = NULL, *pinned = NULL;

    if (!json_object_object_get_ex(obj, "workspace", &ws_obj) || !ws_obj ||
        !json_object_is_type(ws_obj, json_type_object))
      continue;

    const char *ws_name_str = "";
    if (json_object_object_get_ex(ws_obj, "name", &ws_name) && ws_name) {
      const char *s = json_object_get_string(ws_name);
      if (s)
        ws_name_str = s;
    }

    const char *ws_type_str = "";
    if (json_object_object_get_ex(ws_obj, "type", &ws_type) && ws_type) {
      const char *s = json_object_get_string(ws_type);
      if (s)
        ws_type_str = s;
    }

    const char *ws_addr_str = "";
    if (json_object_object_get_ex(ws_obj, "address", &ws_addr) && ws_addr) {
      const char *s = json_object_get_string(ws_addr);
      if (s)
        ws_addr_str = s;
    }

    bool has_ws_id = false;
    if (json_object_object_get_ex(ws_obj, "id", &ws_id) && ws_id &&
        !json_object_is_type(ws_id, json_type_null)) {
      has_ws_id = true;
    }

    int wid = has_ws_id ? json_object_get_int(ws_id) : -1;
    if (!has_ws_id && (!ws_name_str || !*ws_name_str))
      continue;

    bool is_special = false;
    if (ws_type_str && *ws_type_str) {
      is_special = (strcmp(ws_type_str, "special") == 0);
    } else if (ws_name_str && strncmp(ws_name_str, "special:", 8) == 0) {
      is_special = true;
    } else if (has_ws_id && wid < 0 && (!ws_name_str || !*ws_name_str)) {
      is_special = true;
    }

    /* Skip special (scratchpad) workspaces when configured without hiding
     * regular named workspaces. */
    if (ignore_special && is_special)
      continue;

    /* Workspace filter: skip windows not on the target workspace */
    if (target_ws && target_ws->valid) {
      bool match = false;
      if (ws_addr_str && *ws_addr_str && target_ws->address[0]) {
        match = (strcmp(ws_addr_str, target_ws->address) == 0);
      } else if (ws_name_str && *ws_name_str && target_ws->name[0]) {
        match = (strcmp(ws_name_str, target_ws->name) == 0);
      } else if (has_ws_id && target_ws->has_id) {
        match = (wid == target_ws->id);
      }
      if (!match)
        continue;
    }

    json_object_object_get_ex(obj, "address", &addr);
    json_object_object_get_ex(obj, "title", &title);
    json_object_object_get_ex(obj, "class", &cls);
    json_object_object_get_ex(obj, "focusHistoryID", &focus);
    json_object_object_get_ex(obj, "floating", &floating);
    json_object_object_get_ex(obj, "pinned", &pinned);

    /* Pinned filter: skip always-on-top, all-workspace overlays (e.g. browser
     * Picture-in-Picture) when ignore_pinned is set. A pinned window is visible
     * on every workspace already, so cycling to it in an MRU switcher is a no-op. */
    bool is_pinned = pinned ? json_object_get_boolean(pinned) : false;
    if (ignore_pinned && is_pinned)
      continue;

    WindowInfo info = {0};
    const char *addr_str = addr ? json_object_get_string(addr) : "";
    const char *title_str = title ? json_object_get_string(title) : "";
    const char *cls_str = cls ? json_object_get_string(cls) : "";

    info.address = safe_strdup(addr_str);
    info.title = safe_strdup(title_str);
    info.class_name = safe_strdup(cls_str);
    info.workspace_name = safe_strdup(ws_name_str);
    if (!info.address || !info.title || !info.class_name || !info.workspace_name) {
      window_info_free(&info);
      LOG("Out of memory while parsing clients");
      break;
    }

    info.workspace_id = wid;
    info.focus_history_id = focus ? json_object_get_int(focus) : 9999;
    info.is_active = (info.focus_history_id == 0);
    info.is_floating = floating ? json_object_get_boolean(floating) : false;
    info.is_pinned = is_pinned;
    info.group_count = 1;

    if (app_state_add(state, &info) < 0) {
      window_info_free(&info);
      LOG("Failed to add window (OOM)");
      break;
    }
  }

  json_object_put(root);
  return 0;
}

/* --- Aggregation (Context Mode) --- */
static void aggregate_context(AppState *state) {
  if (state->count <= 1)
    return;

  int count = state->count;
  WindowInfo *out = malloc(count * sizeof(WindowInfo));
  if (!out)
    return;
  int out_count = 0;

  for (int i = 0; i < count; i++) {
    WindowInfo *win = &state->windows[i];

    if (!win->is_floating) {
      int found = -1;
      const char *win_ws = win->workspace_name ? win->workspace_name : "";
      const char *win_cls = win->class_name ? win->class_name : "";
      for (int j = 0; j < out_count; j++) {
        const char *out_ws = out[j].workspace_name ? out[j].workspace_name : "";
        const char *out_cls = out[j].class_name ? out[j].class_name : "";
        if (!out[j].is_floating && out[j].workspace_id == win->workspace_id &&
            strcmp(out_ws, win_ws) == 0 && strcmp(out_cls, win_cls) == 0) {
          found = j;
          break;
        }
      }

      if (found >= 0) {
        out[found].group_count++;
        continue;
      }
    }

    WindowInfo *dst = &out[out_count];
    memset(dst, 0, sizeof(*dst));
    dst->address = safe_strdup(win->address);
    dst->title = safe_strdup(win->title);
    dst->class_name = safe_strdup(win->class_name);
    dst->workspace_name = safe_strdup(win->workspace_name);
    if (!dst->address || !dst->title || !dst->class_name || !dst->workspace_name) {
      LOG("Out of memory while aggregating context windows");
      for (int k = 0; k <= out_count; k++)
        window_info_free(&out[k]);
      free(out);
      return;
    }
    dst->workspace_id = win->workspace_id;
    dst->focus_history_id = win->focus_history_id;
    dst->is_active = win->is_active;
    dst->is_floating = win->is_floating;
    dst->is_pinned = win->is_pinned;
    dst->group_count = 1;
    out_count++;
  }

  for (int i = 0; i < count; i++)
    window_info_free(&state->windows[i]);
  free(state->windows);

  state->windows = out;
  state->count = out_count;
  state->capacity = count;
}

/* --- Public API --- */
int update_window_list(AppState *state, Config *cfg, bool is_linear) {
  if (!state)
    return -1;

  /* Determine workspace filter target */
  ActiveWorkspace target_ws = {0};
  if (state->filter_workspace) {
    get_active_workspace(&target_ws);
    if (!target_ws.valid)
      LOG("Workspace filter requested but query failed — showing all windows");
  }

  char *json = hyprland_request("j/clients");
  if (!json)
    return -1;

  if (parse_clients(json, state, &target_ws, cfg ? cfg->ignore_pinned : false,
                    cfg ? cfg->ignore_special : false) < 0) {
    free(json);
    return -1;
  }
  free(json);

  if (state->count > 1) {
    if (is_linear) {
      qsort(state->windows, state->count, sizeof(WindowInfo), compare_linear);
      VLOG("Sorted %d windows in linear order (workspace/address)", state->count);
    } else {
      qsort(state->windows, state->count, sizeof(WindowInfo), compare_mru);
    }
  }

  if (cfg && cfg->mode == MODE_CONTEXT) {
    aggregate_context(state);
  }

  return 0;
}

void switch_to_window(const char *address) {
  if (!address || !*address)
    return;

  if (use_lua_dispatch) {
    char batch_cmd[512];
    int n = snprintf(
        batch_cmd, sizeof(batch_cmd),
        "[[BATCH]]dispatch hl.dsp.focus({ window = \"address:%s\" }) ; "
        "dispatch hl.dsp.window.alter_zorder({ mode = \"top\", window = \"address:%s\" })",
        address, address);
    if (n < 0 || (size_t)n >= sizeof(batch_cmd)) {
      LOG("Lua batch dispatch command truncated for address '%s'", address);
      return;
    }

    char *resp = hyprland_request(batch_cmd);
    if (!resp) {
      LOG("Lua batch dispatch failed for address '%s'", address);
      return;
    }

    if (strcmp(resp, "ok\n\n\nok") != 0 && strcmp(resp, "ok") != 0) {
      LOG("Unexpected Lua batch dispatch response for '%s': %s", address, resp);
    } else {
      VLOG("Switched to window '%s' via Lua batch dispatch", address);
    }
    free(resp);
  } else {
    /* Legacy Fallback (hyprlang / pre-0.55)
     *
     * 2-step combo:
     *   1. focuswindow   — target window by address (works on all versions)
     *   2. alterzorder   — raise to top of Z-stack (replaces deprecated
     *                      bringactivetotop which is a no-op on v0.55+)
     *
     * We intentionally omit the old Step 3 (focuscurrentorlast).
     * That dispatcher is a TOGGLE — it switches focus to the PREVIOUS
     * window, which undoes Step 1.  The layer-shell focus trap is already
     * broken by the explicit focuswindow dispatch since the panel surface
     * is destroyed before this function is called. */
    char cmd1[256];
    char cmd2[256];
    int n1 = snprintf(cmd1, sizeof(cmd1), "dispatch focuswindow address:%s", address);
    int n2 = snprintf(cmd2, sizeof(cmd2), "dispatch alterzorder top");
    if (n1 < 0 || (size_t)n1 >= sizeof(cmd1) ||
        n2 < 0 || (size_t)n2 >= sizeof(cmd2)) {
      LOG("Legacy dispatch command truncated for address '%s'", address);
      return;
    }

    bool ok1 = false;
    char *resp1 = hyprland_request(cmd1);
    if (!resp1) {
      LOG("Legacy focuswindow dispatch failed for address '%s'", address);
    } else {
      if (strcmp(resp1, "ok") != 0)
        LOG("Unexpected focuswindow response for '%s': %s", address, resp1);
      else
        ok1 = true;
      free(resp1);
    }

    /* 5 ms settle time: Hyprland's synchronous IPC processes one
     * connection at a time, but the compositor's internal focus-tree
     * commit may not be fully visible to the next dispatch yet.
     * This brief sleep lets the focus state propagate before we
     * touch Z-order.  Imperceptible to users. */
    {
      struct timespec ts = {.tv_sec = 0, .tv_nsec = 5000000L};
      nanosleep(&ts, NULL);
    }

    char *resp2 = hyprland_request(cmd2);
    if (!resp2) {
      LOG("Legacy alterzorder dispatch failed for address '%s'", address);
    } else {
      if (strcmp(resp2, "ok") != 0)
        LOG("Unexpected alterzorder response for '%s': %s", address, resp2);
      else if (ok1)
        VLOG("Switched to window '%s' via legacy dispatch", address);
      free(resp2);
    }
  }
}
