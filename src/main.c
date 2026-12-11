/* src/main.c - Snappy Switcher Daemon (v4.5.0) */
#define _POSIX_C_SOURCE 200809L

#include "backend.h"
#include "config.h"
#include "hyprland.h"
#include "icons.h"
#include "input.h"
#include "log.h"
#include "render.h"
#include "socket.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr_backend.h"
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

bool g_verbose = false;

#define LOG(fmt, ...) SNAPPY_LOG("Daemon", fmt, ##__VA_ARGS__)
#define VLOG(fmt, ...) SNAPPY_VLOG("Daemon", fmt, ##__VA_ARGS__)

/* Retry limits for robust startup */
#define WAYLAND_RETRY_MAX 25
#define WAYLAND_RETRY_MS 200
#define PROTOCOL_RETRY_MAX 50
#define PROTOCOL_RETRY_MS 100

/* Ruthless Takeover Protocol */
#define TAKEOVER_TIMEOUT_MS 1000
#define TAKEOVER_POLL_MS 50

/* Global State */
struct wl_display *display = NULL;
struct wl_compositor *compositor = NULL;
struct wl_shm *shm = NULL;
struct zwlr_layer_shell_v1 *layer_shell = NULL;
struct wl_surface *surface = NULL;
struct zwlr_layer_surface_v1 *layer_surface = NULL;
struct wl_seat *seat = NULL;
struct wl_keyboard *keyboard = NULL;

int output_scale = 1;

typedef struct OutputEntry {
  uint32_t name;
  uint32_t version;
  struct wl_output *output;
  int32_t scale;
  struct OutputEntry *next;
} OutputEntry;

static OutputEntry *outputs = NULL;
static uint32_t seat_version = 0;
static uint32_t seat_global_name = 0;

static bool running = true;
static bool visible = false;
static bool is_configured = false;

static AppState app_state;
static Config *config = NULL;
static int socket_fd = -1;

static Backend *backend = NULL;

/* Signal Handling */
static volatile sig_atomic_t should_quit = 0;
static volatile sig_atomic_t caught_signal = 0;

/* Safety timeout: auto-dismiss the switcher if it gets stuck (e.g. keyboard
 * focus never granted due to a competing exclusive overlay like a lock screen,
 * or modifier release events lost due to compositor quirks).
 * The timer resets on every user navigation action (Tab, arrows). */
#define SAFETY_TIMEOUT_SEC 10
static struct timespec watchdog_timestamp;
static bool watchdog_active = false;

static void signal_handler(int sig) {
  caught_signal = sig;
  should_quit = 1;
}

/* Helper: Polite Sleep */
static void sleep_ms(int ms) {
  struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

static uint32_t min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static void update_effective_output_scale(void) {
  int max_scale = 1;
  for (OutputEntry *e = outputs; e; e = e->next) {
    if (e->scale > max_scale)
      max_scale = e->scale;
  }
  if (output_scale != max_scale) {
    output_scale = max_scale;
    VLOG("Output scale: %d", output_scale);
  }
}

static void destroy_output_entry(OutputEntry *entry) {
  if (!entry)
    return;
  if (entry->output) {
#ifdef WL_OUTPUT_RELEASE_SINCE_VERSION
    if (entry->version >= WL_OUTPUT_RELEASE_SINCE_VERSION)
      wl_output_release(entry->output);
    else
#endif
      wl_output_destroy(entry->output);
  }
  free(entry);
}

static void release_keyboard_proxy(void) {
  if (!keyboard)
    return;
#ifdef WL_KEYBOARD_RELEASE_SINCE_VERSION
  if (seat_version >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
    wl_keyboard_release(keyboard);
  else
#endif
    wl_keyboard_destroy(keyboard);
  keyboard = NULL;
}

static void release_seat_proxy(void) {
  release_keyboard_proxy();
  if (!seat)
    return;
#ifdef WL_SEAT_RELEASE_SINCE_VERSION
  if (seat_version >= WL_SEAT_RELEASE_SINCE_VERSION)
    wl_seat_release(seat);
  else
#endif
    wl_seat_destroy(seat);
  seat = NULL;
  seat_version = 0;
  seat_global_name = 0;
}

/* --- Wayland Events --- */
static void layer_surface_configure(void *data,
                                    struct zwlr_layer_surface_v1 *layer_surf,
                                    uint32_t serial, uint32_t w, uint32_t h) {
  (void)data;
  zwlr_layer_surface_v1_ack_configure(layer_surf, serial);

  if (!visible)
    return;

  if (w > 0 && h > 0) {
    app_state.width = w;
    app_state.height = h;
  }
  is_configured = true;
  app_state.needs_render = true;
}

static void layer_surface_closed(void *data,
                                 struct zwlr_layer_surface_v1 *layer_surf) {
  (void)data;
  (void)layer_surf;
  LOG("Layer surface closed by compositor");
  should_quit = 1;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

static void seat_capabilities(void *data, struct wl_seat *wl_seat,
                              uint32_t caps) {
  (void)wl_seat;
  AppState *state = (AppState *)data;
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
    keyboard = wl_seat_get_keyboard(seat);
    if (keyboard) {
      wl_keyboard_add_listener(keyboard, get_keyboard_listener(), state);
      VLOG("Keyboard listener attached");
    } else {
      LOG("Failed to get wl_keyboard from seat");
    }
  } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) {
    /* The seat lost its keyboard (suspend/resume, VT switch, input device
     * hotplug). Releasing the inert wl_keyboard lets us re-acquire one when
     * the capability returns. */
    release_keyboard_proxy();
    VLOG("Keyboard listener released (seat lost keyboard capability)");
  }
}

static void seat_name(void *data, struct wl_seat *wl_seat, const char *name) {
  (void)data;
  (void)wl_seat;
  (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

/* --- wl_output listener (HiDPI scale tracking) --- */
static void output_geometry(void *data, struct wl_output *wl_output, int32_t x,
                            int32_t y, int32_t pw, int32_t ph, int32_t subpx,
                            const char *make, const char *model,
                            int32_t transform) {
  (void)data;
  (void)wl_output;
  (void)x;
  (void)y;
  (void)pw;
  (void)ph;
  (void)subpx;
  (void)make;
  (void)model;
  (void)transform;
}

static void output_mode(void *data, struct wl_output *wl_output, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh) {
  (void)data;
  (void)wl_output;
  (void)flags;
  (void)w;
  (void)h;
  (void)refresh;
}

static void output_done(void *data, struct wl_output *wl_output) {
  (void)data;
  (void)wl_output;
}

static void output_scale_event(void *data, struct wl_output *wl_output,
                               int32_t factor) {
  (void)wl_output;
  OutputEntry *entry = (OutputEntry *)data;
  if (factor >= 1) {
    if (entry)
      entry->scale = factor;
    update_effective_output_scale();
  }
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale_event,
};

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface,
                            uint32_t version) {
  AppState *state = (AppState *)data;

  if (strcmp(interface, wl_compositor_interface.name) == 0 && !compositor) {
    compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                  min_u32(version, 4));
  } else if (strcmp(interface, wl_shm_interface.name) == 0 && !shm) {
    shm =
        wl_registry_bind(registry, name, &wl_shm_interface, min_u32(version, 1));
  } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0 &&
             !layer_shell) {
    layer_shell = wl_registry_bind(
        registry, name, &zwlr_layer_shell_v1_interface, min_u32(version, 1));
  } else if (strcmp(interface, wl_seat_interface.name) == 0 && !seat) {
    uint32_t bind_ver = min_u32(version, 5);
    seat = wl_registry_bind(registry, name, &wl_seat_interface, bind_ver);
    if (seat) {
      seat_version = bind_ver;
      seat_global_name = name;
      wl_seat_add_listener(seat, &seat_listener, state);
    }
  } else if (strcmp(interface, wl_output_interface.name) == 0) {
    uint32_t bind_ver = min_u32(version, 3);
    OutputEntry *entry = calloc(1, sizeof(OutputEntry));
    if (!entry)
      return;
    entry->name = name;
    entry->version = bind_ver;
    entry->scale = 1;
    entry->output =
        wl_registry_bind(registry, name, &wl_output_interface, bind_ver);
    if (!entry->output) {
      free(entry);
      return;
    }
    entry->next = outputs;
    outputs = entry;
    wl_output_add_listener(entry->output, &output_listener, entry);
  }
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name) {
  (void)data;
  (void)registry;

  if (seat && name == seat_global_name) {
    VLOG("Seat global %u removed", name);
    release_seat_proxy();
    return;
  }

  OutputEntry **prev = &outputs;
  OutputEntry *curr = outputs;
  while (curr) {
    if (curr->name == name) {
      *prev = curr->next;
      destroy_output_entry(curr);
      update_effective_output_scale();
      VLOG("Output global %u removed", name);
      return;
    }
    prev = &curr->next;
    curr = curr->next;
  }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = registry_global_remove};

/* --- Logic --- */

static void destroy_panel(void) {
  visible = false;
  is_configured = false;
  input_set_visible(false);

  if (layer_surface) {
    zwlr_layer_surface_v1_destroy(layer_surface);
    layer_surface = NULL;
  }
  if (surface) {
    wl_surface_destroy(surface);
    surface = NULL;
  }
  VLOG("Panel destroyed");
}

static void create_panel(void) {
  if (surface) {
    VLOG("Panel already exists");
    return;
  }
  if (!compositor || !layer_shell || !display) {
    LOG("Cannot create panel: Wayland globals unavailable");
    return;
  }

  surface = wl_compositor_create_surface(compositor);
  if (!surface) {
    LOG("Failed to create surface");
    return;
  }

  layer_surface = zwlr_layer_shell_v1_get_layer_surface(
      layer_shell, surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
      "snappy-switcher");
  if (!layer_surface) {
    LOG("Failed to create layer surface");
    wl_surface_destroy(surface);
    surface = NULL;
    return;
  }

  is_configured = false;
  zwlr_layer_surface_v1_set_size(layer_surface, 1, 1);
  zwlr_layer_surface_v1_set_anchor(layer_surface, 0);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  zwlr_layer_surface_v1_add_listener(layer_surface, &layer_surface_listener,
                                     NULL);

  wl_surface_set_buffer_scale(surface, output_scale);
  wl_surface_commit(surface);
  if (wl_display_roundtrip(display) < 0) {
    LOG("Failed initial roundtrip for layer surface");
    destroy_panel();
    return;
  }

  VLOG("Panel created");
}

static void hide_switcher(void) {
  if (!visible)
    return;

  visible = false;
  is_configured = false;
  watchdog_active = false;
  input_set_visible(false);
  input_set_toggle_mode(
      false); /* Reset toggle state to avoid leaking into next session */

  /* Clear any error banner from this session */
  free(app_state.error_message);
  app_state.error_message = NULL;

  /* Reset workspace filter so it doesn't leak into the next session */
  app_state.filter_workspace = false;

  /* Release exclusive keyboard focus before hiding/destroying the surface. */
  if (layer_surface && surface) {
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(surface);
    if (display)
      wl_display_flush(display);
  }

  if (config && config->follow_monitor) {
    destroy_panel();
  } else if (surface) {
    wl_surface_attach(surface, NULL, 0, 0);
    wl_surface_commit(surface);
    if (display)
      wl_display_flush(display);
    VLOG("Panel hidden (not destroyed)");
  }
}

static void show_switcher(bool is_linear) {
  if (visible)
    return;

  VLOG("Showing switcher...");

  if (!surface) {
    create_panel();
    if (!surface || !layer_surface) {
      LOG("Failed to create panel");
      return;
    }
  }

  input_reset_alt_state();

  /* Preserve filter_workspace across state reset — it was set by
   * handle_command() before we were called, and app_state_init()
   * would clobber it back to false. */
  bool ws_filter = app_state.filter_workspace;

  app_state_free(&app_state);
  app_state_init(&app_state);

  app_state.filter_workspace = ws_filter;

  if (!backend) {
    LOG("Error: Backend not initialized");
    if (config && config->follow_monitor)
      destroy_panel();
    return;
  }

  if (backend->get_windows(&app_state, config, is_linear) < 0) {
    LOG("Failed to update window list");
    if (config && config->follow_monitor)
      destroy_panel();
    return;
  }

  if (is_linear) {
    int active_idx = 0;
    for (int i = 0; i < app_state.count; i++) {
      if (app_state.windows[i].is_active) {
        active_idx = i;
        break;
      }
    }
    if (config && config->sticky_mode) {
      app_state.selected_index = active_idx;
    } else {
      app_state.selected_index =
          (app_state.count > 1) ? (active_idx + 1) % app_state.count : 0;
    }
  } else {
    if (config && config->sticky_mode) {
      app_state.selected_index = 0;
    } else {
      app_state.selected_index = (app_state.count > 1) ? 1 : 0;
    }
  }

  calculate_dimensions(&app_state, &app_state.width, &app_state.height);
  int max_cols = (config && config->max_cols > 0) ? config->max_cols : 5;
  int cols = (app_state.count > 0 && app_state.count < max_cols)
                 ? app_state.count
                 : max_cols;
  if (cols < 1)
    cols = 1;
  app_state.cols = cols;

  zwlr_layer_surface_v1_set_size(layer_surface, app_state.width,
                                 app_state.height);
  /* EXCLUSIVE keyboard interactivity ensures focus even over pointer-locked apps */
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);

  is_configured = false;
  visible = true;
  input_set_visible(true);

  clock_gettime(CLOCK_MONOTONIC, &watchdog_timestamp);
  watchdog_active = true;

  wl_surface_set_buffer_scale(surface, output_scale);
  wl_surface_commit(surface);
  if (display)
    wl_display_flush(display);
}

static void select_and_hide(void) {
  char *address = NULL;
  if (visible && app_state.count > 0 && app_state.selected_index >= 0 &&
      app_state.selected_index < app_state.count && backend) {
    WindowInfo *win = &app_state.windows[app_state.selected_index];
    if (win->address && win->address[0])
      address = strdup(win->address);
    VLOG("Switching to: %s (using %s backend)",
         win->title ? win->title : "", backend->get_name());
  }
  hide_switcher();
  if (display)
    wl_display_roundtrip(display);
  if (address) {
    backend->activate_window(address);
    free(address);
  }
}

static void copy_field(char *dst, size_t dst_size, const char *src) {
  if (!dst || dst_size == 0)
    return;
  snprintf(dst, dst_size, "%s", src ? src : "");
}

static void handle_command(const char *payload) {
  /* Protocol: CMD:MOD:WORKSPACE_FLAG:SOURCE:SILENT_FLAG:LINEAR_FLAG:PATH
   * Supports bare commands (e.g. "QUIT") and 4-7 field payloads.
   * Field 7 (PATH) is parsed as the entire remainder of the string so
   * paths containing ':' are preserved intact. */
  if (!payload || !*payload)
    return;

  char cmd_buf[32] = {0};
  char mod_buf[64] = {0};
  char ws_buf[16] = {0};
  char source_buf[16] = {0};
  char silent_buf[4] = {0};
  char linear_buf[4] = {0};
  char path_buf[1024] = {0};

  const char *p = payload;
  char *fields[6] = {cmd_buf, mod_buf, ws_buf, source_buf, silent_buf, linear_buf};
  size_t field_sizes[6] = {sizeof(cmd_buf),    sizeof(mod_buf),
                           sizeof(ws_buf),     sizeof(source_buf),
                           sizeof(silent_buf), sizeof(linear_buf)};

  for (int i = 0; i < 6; i++) {
    const char *colon = strchr(p, ':');
    if (!colon) {
      copy_field(fields[i], field_sizes[i], p);
      p = NULL;
      break;
    }
    size_t seg_len = (size_t)(colon - p);
    if (seg_len >= field_sizes[i])
      seg_len = field_sizes[i] - 1;
    memcpy(fields[i], p, seg_len);
    fields[i][seg_len] = '\0';
    p = colon + 1;
  }

  if (p && *p) {
    copy_field(path_buf, sizeof(path_buf), p);
  }

  if (cmd_buf[0] == '\0') {
    LOG("Malformed command: '%s'", payload);
    return;
  }

  int ws_flag = atoi(ws_buf);
  bool is_silent = (strcmp(silent_buf, "1") == 0);
  bool is_linear = (strcmp(linear_buf, "1") == 0);

  /* Route commands that don't need modifier/workspace context */
  if (strcmp(cmd_buf, CMD_QUIT) == 0) {
    should_quit = 1;
    return;
  }
  if (strcmp(cmd_buf, CMD_HIDE) == 0) {
    hide_switcher();
    return;
  }
  if (strcmp(cmd_buf, CMD_SELECT) == 0) {
    select_and_hide();
    return;
  }
  if (strcmp(cmd_buf, CMD_RELOAD) == 0) {
    LOG("Reloading config...");
    if (visible)
      hide_switcher();

    Config *new_cfg = load_config_from(path_buf[0] ? path_buf : NULL);
    if (!new_cfg)
      new_cfg = get_default_config();
    if (!new_cfg) {
      LOG("Failed to allocate configuration during reload; keeping current");
      return;
    }

    free_config(config);
    config = new_cfg;
    icons_cleanup();
    render_set_config(config);
    icons_set_config(config);
    icons_init(config->icon_theme, config->icon_fallback);

    if (config->follow_monitor) {
      if (surface)
        destroy_panel();
    } else if (!surface) {
      create_panel();
    }
    return;
  }

  /* --- Silent Mode: bypass Wayland UI entirely --- */
  if (is_silent &&
      (strcmp(cmd_buf, CMD_NEXT) == 0 || strcmp(cmd_buf, CMD_PREV) == 0)) {
    if (visible) {
      hide_switcher();
    }

    if (!backend) {
      LOG("Silent mode: backend not initialized");
      return;
    }

    AppState silent_state;
    app_state_init(&silent_state);
    silent_state.filter_workspace = (ws_flag != 0);

    if (backend->get_windows(&silent_state, config, is_linear) < 0) {
      LOG("Silent mode: failed to fetch window list");
      app_state_free(&silent_state);
      return;
    }

    if (silent_state.count <= 1) {
      VLOG("Silent mode: %d window(s), nothing to switch to",
           silent_state.count);
      app_state_free(&silent_state);
      return;
    }

    int dir = (strcmp(cmd_buf, CMD_NEXT) == 0) ? 1 : -1;
    int target;

    if (is_linear) {
      int active_idx = 0;
      for (int i = 0; i < silent_state.count; i++) {
        if (silent_state.windows[i].is_active) {
          active_idx = i;
          break;
        }
      }
      target = (active_idx + dir + silent_state.count) % silent_state.count;
    } else {
      target = (dir == 1) ? 1 : silent_state.count - 1;
    }

    const char *raw_addr = silent_state.windows[target].address;
    char *address = (raw_addr && raw_addr[0]) ? strdup(raw_addr) : NULL;
    VLOG("Silent mode: focusing window '%s' (index %d/%d)",
         silent_state.windows[target].title
             ? silent_state.windows[target].title
             : "",
         target, silent_state.count);

    app_state_free(&silent_state);

    if (address) {
      backend->activate_window(address);
      free(address);
    }
    return;
  }

  /* Determine invocation source and modifier presence */
  bool from_cli = (strcmp(source_buf, "cli") == 0);
  bool has_real_mod = (mod_buf[0] != '\0' && strcmp(mod_buf, "none") != 0);

  /* Route command */
  if (strcmp(cmd_buf, CMD_TOGGLE) == 0) {
    if (visible) {
      hide_switcher();
    } else {
      if (has_real_mod)
        input_set_dismiss_modifier(mod_buf);
      app_state.filter_workspace = (ws_flag != 0);
      if (app_state.filter_workspace)
        VLOG("Workspace filter: ON");
      input_set_toggle_mode(true);
      show_switcher(is_linear);
    }
    return;
  }

  /* NEXT / PREV navigation */
  if (strcmp(cmd_buf, CMD_NEXT) == 0 || strcmp(cmd_buf, CMD_PREV) == 0) {
    if (!visible) {
      if (has_real_mod)
        input_set_dismiss_modifier(mod_buf);
      app_state.filter_workspace = (ws_flag != 0);
      if (app_state.filter_workspace)
        VLOG("Workspace filter: ON");

      if (from_cli && !has_real_mod) {
        input_set_toggle_mode(true);
      } else {
        input_set_toggle_mode(false);
      }
      show_switcher(is_linear);
    } else {
      int dir = (strcmp(cmd_buf, CMD_NEXT) == 0) ? 1 : -1;
      if (app_state.count > 0) {
        app_state.selected_index =
            (app_state.selected_index + dir + app_state.count) %
            app_state.count;
        app_state.needs_render = true;
      }
    }
    return;
  }

  LOG("Unknown command: '%s'", cmd_buf);
}

/* Client Mode (CLI) — builds CMD:MOD:WORKSPACE_FLAG:SOURCE:SILENT:LINEAR */
static int run_client(int argc, char **argv) {
  const char *prog = argv[0];
  const char *cmd = NULL;
  const char *mod = "none";
  int workspace = 0;
  int silent = 0;
  int linear = 0;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--mod") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "%s: --mod requires an argument\n", prog);
        return 1;
      }
      mod = argv[++i];
    } else if (strcmp(argv[i], "--workspace") == 0) {
      workspace = 1;
    } else if (strcmp(argv[i], "--silent") == 0) {
      silent = 1;
    } else if (strcmp(argv[i], "--linear") == 0) {
      linear = 1;
    } else if (strcmp(argv[i], "--verbose") == 0 ||
               strcmp(argv[i], "-v") == 0) {
      /* Already handled in main() */
    } else if (strcmp(argv[i], "--daemon") == 0 ||
               strcmp(argv[i], "--config") == 0 || strcmp(argv[i], "-c") == 0) {
      if (strcmp(argv[i], "--config") == 0 || strcmp(argv[i], "-c") == 0)
        i++;
    } else if (argv[i][0] != '-' && !cmd) {
      cmd = argv[i];
    } else if (argv[i][0] == '-') {
      fprintf(stderr, "%s: unknown option '%s'\n", prog, argv[i]);
      return 1;
    }
  }

  if (!cmd) {
    fprintf(stderr, "%s: no command specified\n", prog);
    return 1;
  }

  /* Map user command to protocol token */
  const char *proto_cmd = NULL;
  if (strcmp(cmd, "next") == 0)
    proto_cmd = CMD_NEXT;
  else if (strcmp(cmd, "prev") == 0)
    proto_cmd = CMD_PREV;
  else if (strcmp(cmd, "toggle") == 0)
    proto_cmd = CMD_TOGGLE;
  else if (strcmp(cmd, "select") == 0)
    proto_cmd = CMD_SELECT;
  else if (strcmp(cmd, "hide") == 0)
    proto_cmd = CMD_HIDE;
  else if (strcmp(cmd, "quit") == 0)
    proto_cmd = CMD_QUIT;
  else {
    fprintf(stderr, "%s: unknown command '%s'\n", prog, cmd);
    return 1;
  }

  /* Build payload: CMD:MOD:WORKSPACE_FLAG:SOURCE:SILENT:LINEAR */
  char payload[256];
  const char *source = (strcmp(mod, "none") == 0) ? "cli" : "bind";
  int n = snprintf(payload, sizeof(payload), "%s:%s:%d:%s:%d:%d", proto_cmd,
                   mod, workspace, source, silent, linear);
  if (n < 0 || (size_t)n >= sizeof(payload)) {
    fprintf(stderr, "%s: command payload too long\n", prog);
    return 1;
  }

  if (!is_daemon_running()) {
    fprintf(stderr,
            "Daemon not running. Start with: snappy-switcher --daemon\n");
    return 1;
  }
  return send_command(payload) == 0 ? 0 : 1;
}

/* Ruthless Takeover: Acquire exclusive flock, asking any live daemon to quit */
static int takeover_existing_daemon(void) {
  int lock_rc = acquire_daemon_lock();
  if (lock_rc == 0)
    return 0;
  if (lock_rc < 0)
    return -1;

  LOG("Existing daemon detected - initiating takeover...");

  bool quit_sent = (send_command(CMD_QUIT) == 0);
  if (!quit_sent) {
    VLOG("Initial QUIT failed, waiting for existing daemon to exit or bind");
  }

  int elapsed = 0;
  while (elapsed < TAKEOVER_TIMEOUT_MS) {
    if (should_quit)
      return -1;

    sleep_ms(TAKEOVER_POLL_MS);
    elapsed += TAKEOVER_POLL_MS;

    if (!quit_sent && is_daemon_running()) {
      quit_sent = (send_command(CMD_QUIT) == 0);
    }

    lock_rc = acquire_daemon_lock();
    if (lock_rc == 0) {
      LOG("Old daemon terminated gracefully after %dms", elapsed);
      return 0;
    }
    if (lock_rc < 0)
      return -1;
  }

  LOG("Timeout! Existing daemon did not release lock within %dms",
      TAKEOVER_TIMEOUT_MS);
  return -1;
}

/* Daemon Mode. config_path: NULL = use default, else load from this file. */
static int run_daemon(const char *config_path) {
  int ret = 1;
  struct wl_registry *registry = NULL;

  /* 1. Signals (installed before takeover/backend init so SIGTERM aborts cleanly) */
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = signal_handler;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  struct sigaction sa_ignore;
  memset(&sa_ignore, 0, sizeof(sa_ignore));
  sa_ignore.sa_handler = SIG_IGN;
  sigemptyset(&sa_ignore.sa_mask);
  sigaction(SIGHUP, &sa_ignore, NULL);
  sigaction(SIGUSR1, &sa_ignore, NULL);
  sigaction(SIGUSR2, &sa_ignore, NULL);
  sigaction(SIGPIPE, &sa_ignore, NULL);

  hyprland_set_abort_flag(&should_quit);

  /* Acquire single-instance daemon lock / take over from any existing instance */
  if (takeover_existing_daemon() != 0) {
    LOG("Failed to acquire daemon lock");
    goto cleanup;
  }

  /* 2. Config & Resources */
  config = load_config_from(config_path);
  if (!config)
    config = get_default_config();
  if (!config) {
    LOG("Failed to allocate configuration");
    goto cleanup;
  }

  render_set_config(config);
  icons_set_config(config);
  icons_init(config->icon_theme, config->icon_fallback);
  app_state_init(&app_state);

  backend = backend_init();
  if (!backend) {
    LOG("Failed to initialize backend");
    goto cleanup;
  }

  /* Callbacks */
  on_alt_release = select_and_hide;
  on_escape = hide_switcher;

  /* 3. Wayland Connection */
  for (int i = 0; i < WAYLAND_RETRY_MAX && !should_quit; i++) {
    display = wl_display_connect(NULL);
    if (display)
      break;
    sleep_ms(WAYLAND_RETRY_MS);
  }
  if (!display) {
    LOG("Failed to connect to Wayland");
    goto cleanup;
  }

  registry = wl_display_get_registry(display);
  if (!registry) {
    LOG("Failed to get Wayland registry");
    goto cleanup;
  }
  wl_registry_add_listener(registry, &registry_listener, &app_state);

  /* 4. Bind Protocols */
  for (int i = 0; i < PROTOCOL_RETRY_MAX && !should_quit; i++) {
    if (wl_display_roundtrip(display) < 0)
      break;
    if (compositor && layer_shell && shm)
      break;
    sleep_ms(PROTOCOL_RETRY_MS);
  }
  if (!compositor || !layer_shell || !shm) {
    LOG("Failed to bind Wayland protocols");
    goto cleanup;
  }

  /* 5. Surface Setup: skip pre-creating when follow_monitor=true so first open
   * follows the active monitor. */
  if (!config->follow_monitor) {
    create_panel();
    if (!surface || !layer_surface) {
      LOG("Failed to create initial panel");
      goto cleanup;
    }
  }

  /* 6. Socket Server */
  socket_fd = init_server();
  if (socket_fd < 0) {
    LOG("Failed to initialize IPC server socket");
    goto cleanup;
  }

  LOG("Daemon Started (PID: %d)", getpid());

  /* Poll array: [0] main compositor, [1] IPC socket, [2] wlr backend display */
  int wlr_fd = wlr_backend_get_fd();
  struct pollfd fds[3];
  fds[0].fd = wl_display_get_fd(display);
  fds[0].events = POLLIN;
  fds[1].fd = socket_fd;
  fds[1].events = POLLIN;
  fds[2].fd = wlr_fd; /* -1 if Hyprland backend — poll() ignores fd < 0 */
  fds[2].events = POLLIN;

  while (running && !should_quit) {
    /* Prepare read: drain any already-queued events first */
    while (wl_display_prepare_read(display) != 0) {
      if (wl_display_dispatch_pending(display) < 0) {
        LOG("Fatal: wl_display_dispatch_pending failed — Wayland display "
            "disconnected");
        should_quit = 1;
        break;
      }
    }
    if (should_quit)
      break;

    if (wl_display_flush(display) < 0) {
      if (errno != EAGAIN) {
        LOG("Fatal: wl_display_flush failed (%s) — Wayland display "
            "disconnected",
            strerror(errno));
        wl_display_cancel_read(display);
        break;
      }
    }

    int poll_ret = poll(fds, 3, 100);
    if (poll_ret < 0) {
      wl_display_cancel_read(display);
      if (errno == EINTR) {
        continue;
      }
      LOG("Fatal: poll() error: %s", strerror(errno));
      break;
    }

    /* Compositor disconnect detection */
    if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
      LOG("Fatal: Wayland compositor connection lost (revents=0x%x) — shutting "
          "down",
          fds[0].revents);
      wl_display_cancel_read(display);
      break;
    }

    if (fds[0].revents & POLLIN) {
      if (wl_display_read_events(display) < 0) {
        LOG("Fatal: wl_display_read_events failed — Wayland display "
            "disconnected");
        break;
      }
      if (wl_display_dispatch_pending(display) < 0) {
        LOG("Fatal: wl_display_dispatch_pending failed — Wayland display "
            "disconnected");
        break;
      }
    } else {
      wl_display_cancel_read(display);
    }

    /* Background wlr dispatch: detect disconnects and keep toplevel manager alive */
    if (fds[2].fd >= 0) {
      if (fds[2].revents & (POLLHUP | POLLERR | POLLNVAL)) {
        LOG("Fatal: WLR compositor connection lost (revents=0x%x) — shutting "
            "down",
            fds[2].revents);
        break;
      }
      if (fds[2].revents & POLLIN) {
        if (wlr_backend_dispatch() < 0) {
          LOG("Fatal: wlr_backend_dispatch failed — shutting down");
          break;
        }
      }
    }

    if (fds[1].revents & POLLIN) {
      while (!should_quit) {
        struct sockaddr_un cli_addr;
        socklen_t clilen = sizeof(cli_addr);
        int client = accept(socket_fd, (struct sockaddr *)&cli_addr, &clilen);
        if (client < 0) {
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
          }
          if (errno == EINTR)
            continue;
          LOG("Accept error: %s", strerror(errno));
          break;
        }

        fcntl(client, F_SETFD, FD_CLOEXEC);
        struct timeval rcv_tv = {.tv_sec = 1, .tv_usec = 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));

        char buffer[2048];
        size_t total = 0;
        while (total < sizeof(buffer) - 1) {
          ssize_t n = read(client, buffer + total, sizeof(buffer) - 1 - total);
          if (n > 0) {
            total += (size_t)n;
          } else if (n == 0) {
            break;
          } else {
            if (errno == EINTR && !should_quit)
              continue;
            break;
          }
        }
        close(client);

        if (total > 0) {
          buffer[total] = '\0';
          while (total > 0 &&
                 (buffer[total - 1] == '\n' || buffer[total - 1] == '\r')) {
            buffer[--total] = '\0';
          }
          VLOG("Received command: %s", buffer);
          handle_command(buffer);
        }
      }
    }

    /* Reset safety watchdog on user navigation activity */
    if (visible && watchdog_active && app_state.needs_render) {
      clock_gettime(CLOCK_MONOTONIC, &watchdog_timestamp);
    }

    /* Deferred render: one frame per loop iteration */
    if (visible && app_state.needs_render && is_configured) {
      if (app_state.error_message && layer_surface && surface) {
        uint32_t new_w, new_h;
        calculate_dimensions(&app_state, &new_w, &new_h);

        if (new_w != app_state.width || new_h != app_state.height) {
          app_state.width = new_w;
          app_state.height = new_h;
          zwlr_layer_surface_v1_set_size(layer_surface, app_state.width,
                                         app_state.height);
          wl_surface_commit(surface);
          wl_display_roundtrip(display);
          continue;
        }
      }

      if (render_ui(&app_state, app_state.width, app_state.height,
                    output_scale)) {
        app_state.needs_render = false;
      }
    }

    /* Safety timeout: auto-dismiss if stuck */
    if (visible && watchdog_active) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      double elapsed = (double)(now.tv_sec - watchdog_timestamp.tv_sec) +
                       (double)(now.tv_nsec - watchdog_timestamp.tv_nsec) / 1e9;
      if (elapsed >= (double)SAFETY_TIMEOUT_SEC) {
        LOG("Safety timeout (%.0fs): auto-dismissing stuck switcher", elapsed);
        hide_switcher();
      }
    }
  }

  ret = 0;

  if (caught_signal) {
    LOG("Caught signal %d, shutting down...", caught_signal);
  } else {
    LOG("Cleaning up...");
  }

cleanup:
  input_set_visible(false);
  if (socket_fd >= 0) {
    cleanup_server(socket_fd);
    socket_fd = -1;
  }
  input_cleanup();
  icons_cleanup();
  render_cleanup_buffers();
  app_state_free(&app_state);
  free_config(config);
  config = NULL;

  if (backend) {
    backend_cleanup(backend);
    backend = NULL;
  }

  if (layer_surface) {
    zwlr_layer_surface_v1_destroy(layer_surface);
    layer_surface = NULL;
  }
  if (surface) {
    wl_surface_destroy(surface);
    surface = NULL;
  }

  release_seat_proxy();

  while (outputs) {
    OutputEntry *next = outputs->next;
    destroy_output_entry(outputs);
    outputs = next;
  }

  if (layer_shell) {
    zwlr_layer_shell_v1_destroy(layer_shell);
    layer_shell = NULL;
  }
  if (shm) {
    wl_shm_destroy(shm);
    shm = NULL;
  }
  if (compositor) {
    wl_compositor_destroy(compositor);
    compositor = NULL;
  }
  if (registry) {
    wl_registry_destroy(registry);
    registry = NULL;
  }
  if (display) {
    wl_display_disconnect(display);
    display = NULL;
  }

  release_daemon_lock();
  return ret;
}

static void print_help(const char *prog) {
  printf("Snappy Switcher v4.5.0 - A modular, Wayland window switcher\n\n");
  printf("Usage: %s [OPTION] | <command> [--mod <key>] [--workspace] "
         "[--silent] [--linear]\n\n",
         prog);
  printf("Options:\n");
  printf("  --daemon             Start the switcher daemon\n");
  printf("  --config, -c PATH    Use config file (daemon or --reload-config)\n");
  printf("  --reload-config, -r  Reload config on running daemon\n");
  printf("  --verbose, -v        Enable verbose diagnostic logging\n");
  printf("  --help, -h           Show this help message\n\n");
  printf("Commands (requires daemon running):\n");
  printf("  next                 Select next window\n");
  printf("  prev                 Select previous window\n");
  printf("  toggle               Toggle the switcher visibility\n");
  printf("  select               Activate the selected window\n");
  printf("  hide                 Hide the switcher\n");
  printf("  quit                 Terminate the daemon\n\n");
  printf("Flags (with next, prev, toggle):\n");
  printf("  --mod <key>          Dismiss key (alt, super, ctrl, shift, space, "
         "etc.)\n");
  printf("  --workspace          Filter windows to current workspace\n");
  printf(
      "  --silent             Instant MRU switch without UI (next/prev only)\n");
  printf("  --linear             Use deterministic workspace/address sort "
         "instead of MRU\n\n");
  printf("Examples:\n");
  printf("  %s --daemon &\n", prog);
  printf("  %s --daemon --verbose &\n", prog);
  printf("  %s next --mod alt             # Alt+Tab style\n", prog);
  printf("  %s next --mod space           # Space as dismiss key\n", prog);
  printf("  %s next --workspace --mod super  # Super+Tab workspace filter\n",
         prog);
  printf("  %s toggle                     # Toggle without modifier\n", prog);
  printf("  %s next --silent              # Instant switch, no UI\n", prog);
  printf("  %s prev --silent --workspace  # Silent prev on current workspace\n",
         prog);
  printf("  %s next --linear              # Linear cycle through windows\n",
         prog);
  printf("  %s next --silent --linear     # Silent linear cycle\n", prog);
}

int main(int argc, char **argv) {
  /* Ignore SIGPIPE early: client mode must handle broken pipe via errno,
   * not be terminated by signal if daemon crashes during send_command() */
  signal(SIGPIPE, SIG_IGN);

  if (argc < 2) {
    fprintf(stderr,
            "Usage: %s <command> [--mod <key>] [--workspace] [--silent] "
            "[--linear] | --daemon [--verbose]\n",
            argv[0]);
    fprintf(stderr, "Try '%s --help' for more information.\n", argv[0]);
    return 1;
  }

  /* First pass: check for --help, --verbose, --daemon, --config, --reload-config */
  const char *config_path = NULL;
  bool daemon_mode = false;
  bool reloading_config = false;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      print_help(argv[0]);
      return 0;
    }
    if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
      g_verbose = true;
    }
    if (strcmp(argv[i], "--daemon") == 0) {
      daemon_mode = true;
    }
    if (strcmp(argv[i], "--config") == 0 || strcmp(argv[i], "-c") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "%s: --config requires an argument\n", argv[0]);
        return 1;
      }
      config_path = argv[++i];
    }
    if (strcmp(argv[i], "--reload-config") == 0 || strcmp(argv[i], "-r") == 0) {
      reloading_config = true;
    }
  }

  if (daemon_mode)
    return run_daemon(config_path);

  if (reloading_config) {
    if (!is_daemon_running()) {
      fprintf(stderr,
              "Daemon not running. Start with: snappy-switcher --daemon\n");
      return 1;
    }

    if (!config_path) {
      return send_command(CMD_RELOAD) == 0 ? 0 : 1;
    }

    char full_command[2048];
    int n = snprintf(full_command, sizeof(full_command), "%s:none:0:cli:0:0:%s",
                     CMD_RELOAD, config_path);
    if (n < 0 || (size_t)n >= sizeof(full_command)) {
      fprintf(stderr, "%s: config path too long\n", argv[0]);
      return 1;
    }
    return send_command(full_command) == 0 ? 0 : 1;
  }

  /* Client mode: pass full argv for run_client to parse */
  return run_client(argc, argv);
}
