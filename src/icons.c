/* src/icons.c - Robust XDG Icon Theme Loader */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "icons.h"
#include "log.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef HAVE_RSVG
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <librsvg/rsvg.h>
#endif

#define LOG(fmt, ...) SNAPPY_LOG("Icons", fmt, ##__VA_ARGS__)
#define VLOG(fmt, ...) SNAPPY_VLOG("Icons", fmt, ##__VA_ARGS__)
#define MAX_CACHE 256
#define MAX_PATH 512

/* =========================================================================
 * CLASS NAME MAPPING TABLE
 * ========================================================================= */

/* Maps WM_CLASS names that don't match their icon/desktop file names */
typedef struct {
  const char *wm_class;  /* WM_CLASS as reported by Wayland */
  const char *icon_name; /* Correct icon or desktop file name */
} ClassMapping;

static const ClassMapping class_mappings[] = {
    /* Sublime */
    {"sublime_merge", "sublime-merge"},
    {"sublime_text", "sublime-text"},

    /* JetBrains IDEs */
    {"jetbrains-idea", "idea"},
    {"jetbrains-idea-ce", "idea"},
    {"jetbrains-pycharm", "pycharm"},
    {"jetbrains-pycharm-ce", "pycharm"},
    {"jetbrains-clion", "clion"},
    {"jetbrains-webstorm", "webstorm"},
    {"jetbrains-goland", "goland"},
    {"jetbrains-rider", "rider"},
    {"jetbrains-datagrip", "datagrip"},

    /* VS Code variants */
    {"code-oss", "visual-studio-code"},
    {"code", "visual-studio-code"},
    {"vscodium", "vscodium"},

    /* Gaming */
    {"steam", "steam"},
    {"Steam", "steam"},

    /* Browsers */
    {"google-chrome", "google-chrome"},
    {"chromium-browser", "chromium"},

    /* Media */
    {"vlc", "vlc"},
    {"mpv", "mpv"},

    /* Communication */
    {"discord", "discord"},
    {"slack", "slack"},
    {"telegram-desktop", "telegram"},
    {"TelegramDesktop", "telegram"},

    /* Terminals */
    {"Alacritty", "Alacritty"},
    {"kitty", "kitty"},
    {"foot", "foot"},

    /* Misc */
    {"org.wezfurlong.wezterm", "org.wezfurlong.wezterm"},
    {"wezterm-gui", "org.wezfurlong.wezterm"},
    {"md.obsidian.Obsidian", "obsidian"},
    {"Gimp-2.10", "gimp"},
    {"gimp-2.99", "gimp"},

    {NULL, NULL} /* Sentinel */
};

/* =========================================================================
 * INTERNAL TYPES
 * ========================================================================= */

/* Icon cache entry */
typedef struct {
  char class_name[128];
  int size;
  cairo_surface_t *surface;
} IconCacheEntry;

/* =========================================================================
 * GLOBAL STATE
 * ========================================================================= */

static IconCacheEntry icon_cache[MAX_CACHE];
static int cache_count = 0;
static int cache_next_evict = 0;
static char current_theme[64] = "Tela-dracula";
static char fallback_theme_name[64] = "Tela-circle-dracula";
static Config *icon_cfg = NULL;

void icons_set_config(Config *cfg) { icon_cfg = cfg; }

/* XDG icon search paths */
static char user_icons_path[MAX_PATH];
static char user_icons_path2[MAX_PATH];
static char dyn_icon_paths[64][MAX_PATH];
static const char *icon_dirs[64];

/* Desktop file search paths */
static char user_desktop_path[MAX_PATH];
static char dyn_desktop_paths[64][MAX_PATH];
static const char *desktop_dirs[64];

/* =========================================================================
 * UTILITY FUNCTIONS
 * ========================================================================= */

/* Convert string to lowercase */
static void to_lowercase(char *dest, const char *src, size_t max) {
  size_t i;
  for (i = 0; i < max - 1 && src[i]; i++) {
    dest[i] = tolower((unsigned char)src[i]);
  }
  dest[i] = '\0';
}

/* Check if file exists */
static int file_exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* Lookup user-configured [custom_icons] override, returns NULL if none */
static const char *get_custom_icon(const char *class_name) {
  if (!icon_cfg || !class_name || !class_name[0])
    return NULL;
  for (int i = 0; i < icon_cfg->custom_icons_count; i++) {
    if (strcasecmp(icon_cfg->custom_icons[i].wm_class, class_name) == 0) {
      return icon_cfg->custom_icons[i].icon_target;
    }
  }
  return NULL;
}

/* Lookup mapped class name, returns NULL if no mapping exists */
static const char *get_mapped_class(const char *class_name) {
  for (int i = 0; class_mappings[i].wm_class != NULL; i++) {
    if (strcasecmp(class_mappings[i].wm_class, class_name) == 0) {
      return class_mappings[i].icon_name;
    }
  }
  return NULL;
}

/* =========================================================================
 * PATH INITIALIZATION
 * ========================================================================= */

static void normalize_dir_path(char *path) {
  size_t len = strlen(path);
  while (len > 1 && path[len - 1] == '/') {
    path[--len] = '\0';
  }
}

static bool dir_already_added(const char **dirs, int count, const char *path) {
  for (int i = 0; i < count; i++) {
    if (strcmp(dirs[i], path) == 0)
      return true;
  }
  return false;
}

static void join_dir(char *dst, size_t dst_size, const char *base,
                     const char *sub) {
  char clean_base[MAX_PATH];
  snprintf(clean_base, sizeof(clean_base), "%s", base);
  normalize_dir_path(clean_base);
  if (strcmp(clean_base, "/") == 0) {
    snprintf(dst, dst_size, "/%s", sub);
  } else {
    snprintf(dst, dst_size, "%s/%s", clean_base, sub);
  }
  normalize_dir_path(dst);
}

static void init_paths(void) {
  const char *home = getenv("HOME");
  const char *data_home = getenv("XDG_DATA_HOME");
  int icon_idx = 0;
  int desktop_idx = 0;

  /* -----------------------------------------------------------
   * Step 1: User-local paths (highest priority, at front)
   * ----------------------------------------------------------- */

  /* $HOME/.icons */
  if (home && home[0]) {
    join_dir(user_icons_path, sizeof(user_icons_path), home, ".icons");
    if (!dir_already_added(icon_dirs, icon_idx, user_icons_path)) {
      icon_dirs[icon_idx++] = user_icons_path;
    }
  }

  /* $XDG_DATA_HOME/icons  (or ~/.local/share/icons) */
  if (data_home && data_home[0]) {
    join_dir(user_icons_path2, sizeof(user_icons_path2), data_home, "icons");
    if (!dir_already_added(icon_dirs, icon_idx, user_icons_path2)) {
      icon_dirs[icon_idx++] = user_icons_path2;
    }
  } else if (home && home[0]) {
    join_dir(user_icons_path2, sizeof(user_icons_path2), home,
             ".local/share/icons");
    if (!dir_already_added(icon_dirs, icon_idx, user_icons_path2)) {
      icon_dirs[icon_idx++] = user_icons_path2;
    }
  }

  /* $XDG_DATA_HOME/applications  (or ~/.local/share/applications) */
  if (data_home && data_home[0]) {
    join_dir(user_desktop_path, sizeof(user_desktop_path), data_home,
             "applications");
    if (!dir_already_added(desktop_dirs, desktop_idx, user_desktop_path)) {
      desktop_dirs[desktop_idx++] = user_desktop_path;
    }
  } else if (home && home[0]) {
    join_dir(user_desktop_path, sizeof(user_desktop_path), home,
             ".local/share/applications");
    if (!dir_already_added(desktop_dirs, desktop_idx, user_desktop_path)) {
      desktop_dirs[desktop_idx++] = user_desktop_path;
    }
  }

  /* -----------------------------------------------------------
   * Step 2: Parse XDG_DATA_DIRS (colon-separated)
   *         Fallback: "/usr/local/share:/usr/share"
   * ----------------------------------------------------------- */
  const char *xdg_data_dirs = getenv("XDG_DATA_DIRS");
  if (!xdg_data_dirs || xdg_data_dirs[0] == '\0') {
    xdg_data_dirs = "/usr/local/share:/usr/share";
  }

  /* strtok mutates, so work on a copy (stack buffer, no malloc) */
  char xdg_buf[4096];
  strncpy(xdg_buf, xdg_data_dirs, sizeof(xdg_buf) - 1);
  xdg_buf[sizeof(xdg_buf) - 1] = '\0';

  /* -----------------------------------------------------------
   * Step 3: Build <token>/icons and <token>/applications paths
   * ----------------------------------------------------------- */
  char *saveptr = NULL;
  char *token = strtok_r(xdg_buf, ":", &saveptr);

  while (token) {
    /* Strip leading/trailing whitespace */
    while (*token == ' ')
      token++;
    size_t tlen = strlen(token);
    while (tlen > 0 && token[tlen - 1] == ' ')
      token[--tlen] = '\0';

    if (tlen > 0) {
      /* Icon path: <token>/icons */
      if (icon_idx < 62) { /* leave room for pixmaps + NULL */
        join_dir(dyn_icon_paths[icon_idx], MAX_PATH, token, "icons");
        if (!dir_already_added(icon_dirs, icon_idx,
                               dyn_icon_paths[icon_idx])) {
          icon_dirs[icon_idx] = dyn_icon_paths[icon_idx];
          icon_idx++;
        }
      }

      /* Desktop path: <token>/applications */
      if (desktop_idx < 63) { /* leave room for NULL */
        join_dir(dyn_desktop_paths[desktop_idx], MAX_PATH, token,
                 "applications");
        if (!dir_already_added(desktop_dirs, desktop_idx,
                               dyn_desktop_paths[desktop_idx])) {
          desktop_dirs[desktop_idx] = dyn_desktop_paths[desktop_idx];
          desktop_idx++;
        }
      }
    }

    token = strtok_r(NULL, ":", &saveptr);
  }

  /* -----------------------------------------------------------
   * Step 4: Legacy fallback — pixmaps
   * ----------------------------------------------------------- */
  if (icon_idx < 63 &&
      !dir_already_added(icon_dirs, icon_idx, "/usr/share/pixmaps")) {
    icon_dirs[icon_idx++] = "/usr/share/pixmaps";
  }

  /* -----------------------------------------------------------
   * Step 5: NULL-terminate both arrays
   * ----------------------------------------------------------- */
  icon_dirs[icon_idx] = NULL;
  desktop_dirs[desktop_idx] = NULL;
}

/* =========================================================================
 * ICON THEME SEARCH
 * ========================================================================= */

static char *find_icon_in_theme(const char *theme, const char *icon_name,
                                int size) {
  static char path[MAX_PATH * 2];
  (void)size; /* Size hint not used currently */

  const char *sizes[] = {"scalable", "512x512", "256x256", "128x128",
                         "64x64",    "48x48",   "32x32",   "24x24",
                         "22x22",    "16x16",   "1024x1024"};
  const char *categories[] = {"apps",   "applications", "mimetypes",
                              "places", "devices",      "actions",
                              "status", "categories"};
  const char *extensions[] = {".svg", ".png", ".xpm"};

  for (int d = 0; icon_dirs[d]; d++) {
    if (!icon_dirs[d][0])
      continue;

    char theme_root[MAX_PATH];
    snprintf(theme_root, sizeof(theme_root), "%s/%s", icon_dirs[d], theme);
    if (access(theme_root, X_OK) != 0)
      continue;

    /* Try theme/size/category/icon format */
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
      char size_dir[MAX_PATH + 32];
      snprintf(size_dir, sizeof(size_dir), "%s/%s", theme_root, sizes[s]);
      if (access(size_dir, X_OK) != 0)
        continue;

      for (size_t c = 0; c < sizeof(categories) / sizeof(categories[0]); c++) {
        char cat_dir[MAX_PATH + 64];
        snprintf(cat_dir, sizeof(cat_dir), "%s/%s", size_dir, categories[c]);
        if (access(cat_dir, X_OK) != 0)
          continue;

        for (size_t e = 0; e < sizeof(extensions) / sizeof(extensions[0]);
             e++) {
          snprintf(path, sizeof(path), "%s/%s%s", cat_dir, icon_name,
                   extensions[e]);
          if (file_exists(path))
            return path;
        }
      }
    }

    /* Try theme/category/size/icon format (alternate layout) */
    for (size_t c = 0; c < sizeof(categories) / sizeof(categories[0]); c++) {
      char cat_dir[MAX_PATH + 32];
      snprintf(cat_dir, sizeof(cat_dir), "%s/%s", theme_root, categories[c]);
      if (access(cat_dir, X_OK) != 0)
        continue;

      for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        char size_dir[MAX_PATH + 64];
        snprintf(size_dir, sizeof(size_dir), "%s/%s", cat_dir, sizes[s]);
        if (access(size_dir, X_OK) != 0)
          continue;

        for (size_t e = 0; e < sizeof(extensions) / sizeof(extensions[0]);
             e++) {
          snprintf(path, sizeof(path), "%s/%s%s", size_dir, icon_name,
                   extensions[e]);
          if (file_exists(path))
            return path;
        }
      }
    }
  }

  /* Try pixmaps as last resort */
  for (size_t e = 0; e < sizeof(extensions) / sizeof(extensions[0]); e++) {
    snprintf(path, sizeof(path), "/usr/share/pixmaps/%s%s", icon_name,
             extensions[e]);
    if (file_exists(path))
      return path;
  }

  return NULL;
}

/* =========================================================================
 * DESKTOP FILE HANDLING
 * ========================================================================= */

/* Check if a .desktop file's StartupWMClass= matches class_name */
static bool desktop_matches_wm_class(const char *desktop_path,
                                     const char *class_name) {
  FILE *fp = fopen(desktop_path, "r");
  if (!fp)
    return false;

  char line[512];
  while (fgets(line, sizeof(line), fp)) {
    if (strncasecmp(line, "StartupWMClass=", 15) == 0) {
      char *value = line + 15;
      while (*value == ' ')
        value++;
      char *end = value + strlen(value) - 1;
      while (end > value && (*end == '\n' || *end == '\r' || *end == ' ')) {
        *end-- = '\0';
      }
      if (strcasecmp(value, class_name) == 0) {
        fclose(fp);
        return true;
      }
    }
  }
  fclose(fp);
  return false;
}

/* Check if a .desktop file has NoDisplay=true (helper/handler desktop entry) */
static bool desktop_is_no_display(const char *desktop_path) {
  FILE *fp = fopen(desktop_path, "r");
  if (!fp)
    return false;

  char line[512];
  while (fgets(line, sizeof(line), fp)) {
    if (strncasecmp(line, "NoDisplay=", 10) == 0) {
      char *value = line + 10;
      while (*value == ' ')
        value++;
      if (strncasecmp(value, "true", 4) == 0) {
        fclose(fp);
        return true;
      }
    }
  }
  fclose(fp);
  return false;
}

/* Scan directory for desktop file matching class name (exact v4.5.0 behavior) */
static char *find_desktop_file_by_scan(const char *class_name) {
  static char found_path[MAX_PATH];
  char lowercase_class[128];
  to_lowercase(lowercase_class, class_name, sizeof(lowercase_class));

  for (int d = 0; desktop_dirs[d]; d++) {
    DIR *dir = opendir(desktop_dirs[d]);
    if (!dir)
      continue;

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
      if (entry->d_type != DT_REG && entry->d_type != DT_LNK &&
          entry->d_type != DT_UNKNOWN)
        continue;

      const char *name = entry->d_name;
      size_t len = strlen(name);
      if (len < 9 || strcmp(name + len - 8, ".desktop") != 0)
        continue;

      /* Convert filename to lowercase for comparison */
      char lowercase_name[256];
      to_lowercase(lowercase_name, name, sizeof(lowercase_name));

      /* Check various patterns:
       * 1. classname.desktop
       * 2. org.something.classname.desktop
       * 3. com.company.classname.desktop
       */
      if (strstr(lowercase_name, lowercase_class) != NULL) {
        snprintf(found_path, sizeof(found_path), "%s/%s", desktop_dirs[d],
                 name);
        if (desktop_is_no_display(found_path))
          continue;
        closedir(dir);
        VLOG("Found desktop file: %s", found_path);
        return found_path;
      }
    }
    closedir(dir);
  }

  /* Second-pass fallback scan: only if filename substring match found nothing,
   * check StartupWMClass= inside .desktop files */
  for (int d = 0; desktop_dirs[d]; d++) {
    DIR *dir = opendir(desktop_dirs[d]);
    if (!dir)
      continue;

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
      if (entry->d_type != DT_REG && entry->d_type != DT_LNK &&
          entry->d_type != DT_UNKNOWN)
        continue;

      const char *name = entry->d_name;
      size_t len = strlen(name);
      if (len < 9 || strcmp(name + len - 8, ".desktop") != 0)
        continue;

      snprintf(found_path, sizeof(found_path), "%s/%s", desktop_dirs[d], name);
      if (desktop_matches_wm_class(found_path, class_name)) {
        closedir(dir);
        VLOG("Found desktop file (by StartupWMClass): %s", found_path);
        return found_path;
      }
    }
    closedir(dir);
  }

  return NULL;
}

/* Extract Icon= from desktop file */
static char *extract_icon_from_desktop(const char *desktop_path) {
  static char icon_name[256];
  FILE *fp = fopen(desktop_path, "r");
  if (!fp)
    return NULL;

  char line[512];
  while (fgets(line, sizeof(line), fp)) {
    if (strncmp(line, "Icon=", 5) == 0) {
      char *value = line + 5;
      /* Remove newline and whitespace */
      char *end = value + strlen(value) - 1;
      while (end > value && (*end == '\n' || *end == '\r' || *end == ' ')) {
        *end-- = '\0';
      }
      strncpy(icon_name, value, sizeof(icon_name) - 1);
      icon_name[sizeof(icon_name) - 1] = '\0';
      fclose(fp);
      return icon_name;
    }
  }
  fclose(fp);
  return NULL;
}

/* Find icon name from desktop file for a class name */
static char *find_desktop_icon(const char *class_name) {
  static char icon_name[256];
  char desktop_path[MAX_PATH];
  char lowercase[128];
  to_lowercase(lowercase, class_name, sizeof(lowercase));

  /* Method 1: Try direct match lowercase.desktop */
  for (int d = 0; desktop_dirs[d]; d++) {
    snprintf(desktop_path, sizeof(desktop_path), "%s/%s.desktop",
             desktop_dirs[d], lowercase);
    if (file_exists(desktop_path)) {
      char *icon = extract_icon_from_desktop(desktop_path);
      if (icon)
        return icon;
    }
  }

  /* Method 2: Scan directories for matching desktop file */
  char *found = find_desktop_file_by_scan(class_name);
  if (found) {
    char *icon = extract_icon_from_desktop(found);
    if (icon)
      return icon;
  }

  /* Method 3: Try common flatpak patterns */
  const char *flatpak_patterns[] = {"org.gnome.%s",   "org.kde.%s",
                                    "org.mozilla.%s", "com.github.%s",
                                    "io.github.%s",   NULL};
  for (int p = 0; flatpak_patterns[p]; p++) {
    for (int d = 0; desktop_dirs[d]; d++) {
      snprintf(desktop_path, sizeof(desktop_path), flatpak_patterns[p],
               class_name);
      char full_path[768]; /* Larger to avoid truncation */
      snprintf(full_path, sizeof(full_path), "%s/%s.desktop", desktop_dirs[d],
               desktop_path);
      if (file_exists(full_path)) {
        char *icon = extract_icon_from_desktop(full_path);
        if (icon)
          return icon;
      }
    }
  }

  /* Method 4 (Last-resort for reverse-DNS classes like "md.obsidian.Obsidian"
   * that had no matching org.x.y.desktop): try the tail segment ("obsidian.desktop") */
  const char *dot_tail = strrchr(lowercase, '.');
  if (dot_tail && dot_tail[1] != '\0') {
    const char *short_name = dot_tail + 1;
    for (int d = 0; desktop_dirs[d]; d++) {
      snprintf(desktop_path, sizeof(desktop_path), "%s/%s.desktop",
               desktop_dirs[d], short_name);
      if (file_exists(desktop_path)) {
        char *icon = extract_icon_from_desktop(desktop_path);
        if (icon)
          return icon;
      }
    }
  }

  /* Fallback: use lowercase class name as icon name */
  strncpy(icon_name, lowercase, sizeof(icon_name) - 1);
  icon_name[sizeof(icon_name) - 1] = '\0';
  return icon_name;
}

/* =========================================================================
 * ICON LOADERS
 * ========================================================================= */

/* Load PNG icon with high-quality scaling */
static cairo_surface_t *load_png_icon(const char *path, int size) {
  if (size <= 0)
    return NULL;

  cairo_surface_t *surface = cairo_image_surface_create_from_png(path);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return NULL;
  }

  int orig_w = cairo_image_surface_get_width(surface);
  int orig_h = cairo_image_surface_get_height(surface);
  if (orig_w <= 0 || orig_h <= 0) {
    cairo_surface_destroy(surface);
    return NULL;
  }

  if (orig_w != size || orig_h != size) {
    cairo_surface_t *scaled =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
    if (cairo_surface_status(scaled) != CAIRO_STATUS_SUCCESS) {
      cairo_surface_destroy(scaled);
      cairo_surface_destroy(surface);
      return NULL;
    }

    cairo_t *cr = cairo_create(scaled);
    if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
      cairo_destroy(cr);
      cairo_surface_destroy(scaled);
      cairo_surface_destroy(surface);
      return NULL;
    }

    double scale_x = (double)size / orig_w;
    double scale_y = (double)size / orig_h;
    double scale = (scale_x < scale_y) ? scale_x : scale_y;
    double offset_x = (size - orig_w * scale) / 2.0;
    double offset_y = (size - orig_h * scale) / 2.0;

    cairo_translate(cr, offset_x, offset_y);
    cairo_scale(cr, scale, scale);

    cairo_set_source_surface(cr, surface, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    cairo_paint(cr);

    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    return scaled;
  }

  return surface;
}

/* Fallback: scan standard XDG paths for a PNG equivalent of an icon.
 * Used when an SVG path was resolved but HAVE_RSVG is not available,
 * or when the SVG render itself failed. */
static cairo_surface_t *find_png_fallback(const char *icon_name, int size) {
  char try_path[MAX_PATH * 2];
  /* Include user's active themes before falling back to hicolor/Adwaita */
  const char *themes[] = {current_theme, fallback_theme_name, "hicolor", "Adwaita"};
  const char *raster_sizes[] = {"512x512", "256x256", "128x128", "64x64",
                                "48x48",   "32x32",   "24x24"};
  const char *categories[] = {"apps", "applications"};

  for (size_t t = 0; t < sizeof(themes) / sizeof(themes[0]); t++) {
    for (int d = 0; icon_dirs[d]; d++) {
      if (!icon_dirs[d][0])
        continue;

      char theme_root[MAX_PATH];
      snprintf(theme_root, sizeof(theme_root), "%s/%s", icon_dirs[d],
               themes[t]);
      if (access(theme_root, X_OK) != 0)
        continue;

      for (size_t rs = 0; rs < sizeof(raster_sizes) / sizeof(raster_sizes[0]);
           rs++) {
        char size_dir[MAX_PATH + 32];
        snprintf(size_dir, sizeof(size_dir), "%s/%s", theme_root,
                 raster_sizes[rs]);
        if (access(size_dir, X_OK) != 0)
          continue;

        for (size_t cat = 0; cat < sizeof(categories) / sizeof(categories[0]);
             cat++) {
          char cat_dir[MAX_PATH + 64];
          snprintf(cat_dir, sizeof(cat_dir), "%s/%s", size_dir,
                   categories[cat]);
          if (access(cat_dir, X_OK) != 0)
            continue;

          snprintf(try_path, sizeof(try_path), "%s/%s.png", cat_dir, icon_name);
          if (file_exists(try_path)) {
            cairo_surface_t *s = load_png_icon(try_path, size);
            if (s) {
              VLOG("PNG fallback loaded: %s", try_path);
              return s;
            }
          }
        }
      }
    }
  }

  /* Last resort: /usr/share/pixmaps */
  snprintf(try_path, sizeof(try_path), "/usr/share/pixmaps/%s.png", icon_name);
  if (file_exists(try_path)) {
    cairo_surface_t *s = load_png_icon(try_path, size);
    if (s) {
      VLOG("PNG fallback loaded (pixmaps): %s", try_path);
      return s;
    }
  }

  return NULL;
}

#ifdef HAVE_RSVG
/* Load SVG icon via librsvg with robust viewport handling */
static cairo_surface_t *load_svg_icon(const char *path, int size) {
  if (size <= 0)
    return NULL;

  GError *error = NULL;
  RsvgHandle *handle = rsvg_handle_new_from_file(path, &error);
  if (!handle) {
    if (error) {
      LOG("SVG load error (%s): %s", path, error->message);
      g_error_free(error);
    }
    return NULL;
  }

  /* Create target surface - clear it explicitly */
  cairo_surface_t *surface =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    LOG("Failed to create cairo surface for SVG");
    cairo_surface_destroy(surface);
    g_object_unref(handle);
    return NULL;
  }

  cairo_t *cr = cairo_create(surface);
  if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    LOG("Failed to create cairo context for SVG");
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    g_object_unref(handle);
    return NULL;
  }

  /* Clear the surface to transparent */
  cairo_save(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
  cairo_paint(cr);
  cairo_restore(cr);

  /* Set operator back to normal compositing */
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

  /* Get intrinsic dimensions to check if SVG has valid sizing */
  gboolean has_width, has_height, has_viewbox;
  RsvgLength intrinsic_width, intrinsic_height;
  RsvgRectangle intrinsic_viewbox;

  rsvg_handle_get_intrinsic_dimensions(handle, &has_width, &intrinsic_width,
                                       &has_height, &intrinsic_height,
                                       &has_viewbox, &intrinsic_viewbox);

  /* Define viewport at target size */
  RsvgRectangle viewport = {0.0, 0.0, (double)size, (double)size};

  /* Render the SVG into the viewport */
  gboolean render_ok =
      rsvg_handle_render_document(handle, cr, &viewport, &error);

  if (!render_ok) {
    LOG("SVG render failed (%s): %s", path, error ? error->message : "unknown");
    if (error)
      g_error_free(error);

    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    g_object_unref(handle);
    return NULL;
  }

  /* Flush the surface to ensure all drawing operations are complete */
  cairo_surface_flush(surface);

  /* Validate the surface has actual content (not fully transparent) */
  unsigned char *data = cairo_image_surface_get_data(surface);
  int stride = cairo_image_surface_get_stride(surface);
  int has_content = 0;

  for (int y = 0; y < size && !has_content; y++) {
    unsigned char *row = data + y * stride;
    for (int x = 0; x < size; x++) {
      /* Check alpha channel (ARGB32 format: B,G,R,A in memory on little-endian)
       */
      if (row[x * 4 + 3] > 0) {
        has_content = 1;
        break;
      }
    }
  }

  if (!has_content) {
    VLOG("SVG rendered but appears empty: %s", path);
    /* Don't fail - some icons may be intentionally sparse */
  }

  cairo_destroy(cr);
  g_object_unref(handle);
  return surface;
}

/* Load raster formats (.jpg, .jpeg, .xpm, .webp, etc.) via GdkPixbuf
 * and scale cleanly to target icon size. */
static cairo_surface_t *load_pixbuf_icon(const char *path, int size) {
  if (size <= 0)
    return NULL;

  GError *error = NULL;
  GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(path, &error);
  if (!pixbuf) {
    if (error) {
      LOG("Pixbuf load error (%s): %s", path, error->message);
      g_error_free(error);
    }
    return NULL;
  }

  int pw = gdk_pixbuf_get_width(pixbuf);
  int ph = gdk_pixbuf_get_height(pixbuf);
  int n_ch = gdk_pixbuf_get_n_channels(pixbuf);
  int rowstride = gdk_pixbuf_get_rowstride(pixbuf);
  const guchar *pixels = gdk_pixbuf_get_pixels(pixbuf);
  gboolean has_alpha = gdk_pixbuf_get_has_alpha(pixbuf);

  if (pw <= 0 || ph <= 0 || n_ch < (has_alpha ? 4 : 3) || !pixels) {
    g_object_unref(pixbuf);
    return NULL;
  }

  cairo_surface_t *raw =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
  if (cairo_surface_status(raw) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(raw);
    g_object_unref(pixbuf);
    return NULL;
  }

  cairo_surface_flush(raw);
  unsigned char *dst_data = cairo_image_surface_get_data(raw);
  int dst_stride = cairo_image_surface_get_stride(raw);

  for (int y = 0; y < ph; y++) {
    const guchar *src_row = pixels + y * rowstride;
    uint32_t *dst_row = (uint32_t *)(dst_data + y * dst_stride);
    for (int x = 0; x < pw; x++) {
      const guchar *p = src_row + x * n_ch;
      uint8_t r = p[0];
      uint8_t g = p[1];
      uint8_t b = p[2];
      uint8_t a = has_alpha ? p[3] : 255;

      /* Premultiply alpha for CAIRO_FORMAT_ARGB32 */
      if (a == 0) {
        dst_row[x] = 0;
      } else if (a == 255) {
        dst_row[x] = (255u << 24) | ((uint32_t)r << 16) |
                     ((uint32_t)g << 8) | (uint32_t)b;
      } else {
        uint32_t rp = (r * a + 127) / 255;
        uint32_t gp = (g * a + 127) / 255;
        uint32_t bp = (b * a + 127) / 255;
        dst_row[x] = ((uint32_t)a << 24) | (rp << 16) | (gp << 8) | bp;
      }
    }
  }
  cairo_surface_mark_dirty(raw);
  g_object_unref(pixbuf);

  if (pw != size || ph != size) {
    cairo_surface_t *scaled =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
    if (cairo_surface_status(scaled) != CAIRO_STATUS_SUCCESS) {
      cairo_surface_destroy(scaled);
      cairo_surface_destroy(raw);
      return NULL;
    }

    cairo_t *cr = cairo_create(scaled);
    if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
      cairo_destroy(cr);
      cairo_surface_destroy(scaled);
      cairo_surface_destroy(raw);
      return NULL;
    }

    double scale_x = (double)size / pw;
    double scale_y = (double)size / ph;
    double scale = (scale_x < scale_y) ? scale_x : scale_y;
    double offset_x = (size - pw * scale) / 2.0;
    double offset_y = (size - ph * scale) / 2.0;

    cairo_translate(cr, offset_x, offset_y);
    cairo_scale(cr, scale, scale);

    cairo_set_source_surface(cr, raw, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    cairo_paint(cr);

    cairo_destroy(cr);
    cairo_surface_destroy(raw);
    return scaled;
  }

  return raw;
}
#endif

/* Load an icon file from an explicit filesystem path (.png, .svg, .jpg, etc.) */
static cairo_surface_t *load_icon_from_path(const char *path, int size,
                                            const char *fallback_icon_name) {
  if (!path || !file_exists(path))
    return NULL;

  const char *ext = strrchr(path, '.');
  if (!ext)
    return NULL;

  if (strcasecmp(ext, ".png") == 0) {
    return load_png_icon(path, size);
  }
#ifdef HAVE_RSVG
  if (strcasecmp(ext, ".svg") == 0) {
    cairo_surface_t *s = load_svg_icon(path, size);
    if (!s && fallback_icon_name) {
      LOG("SVG load failed, trying PNG fallback for: %s", fallback_icon_name);
      s = find_png_fallback(fallback_icon_name, size);
    }
    return s;
  }
  if (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0 ||
      strcasecmp(ext, ".xpm") == 0 || strcasecmp(ext, ".webp") == 0) {
    return load_pixbuf_icon(path, size);
  }
#else
  if (strcasecmp(ext, ".svg") == 0 && fallback_icon_name) {
    LOG("SVG found but RSVG disabled, searching PNG fallback for: %s",
        fallback_icon_name);
    return find_png_fallback(fallback_icon_name, size);
  }
#endif

  return NULL;
}

/* Search themes for an icon name (and its lowercase form) and load it */
static cairo_surface_t *load_icon_by_theme_name(const char *icon_name,
                                                int size) {
  if (!icon_name || !icon_name[0])
    return NULL;

  char *icon_path = find_icon_in_theme(current_theme, icon_name, size);
  if (!icon_path)
    icon_path = find_icon_in_theme(fallback_theme_name, icon_name, size);
  if (!icon_path)
    icon_path = find_icon_in_theme("hicolor", icon_name, size);
  if (!icon_path)
    icon_path = find_icon_in_theme("Adwaita", icon_name, size);

  /* If icon_name had uppercase letters (e.g. "Nautilus"), also try lowercase ("nautilus") */
  if (!icon_path) {
    char lower_name[256];
    to_lowercase(lower_name, icon_name, sizeof(lower_name));
    if (strcmp(lower_name, icon_name) != 0) {
      icon_path = find_icon_in_theme(current_theme, lower_name, size);
      if (!icon_path)
        icon_path = find_icon_in_theme(fallback_theme_name, lower_name, size);
      if (!icon_path)
        icon_path = find_icon_in_theme("hicolor", lower_name, size);
      if (!icon_path)
        icon_path = find_icon_in_theme("Adwaita", lower_name, size);
    }
  }

  if (!icon_path)
    return NULL;

  VLOG("Loading icon: %s", icon_path);
  return load_icon_from_path(icon_path, size, icon_name);
}

/* Resolve a class/icon identifier via .desktop + theme lookup */
static cairo_surface_t *resolve_and_load_icon(const char *identifier,
                                              int size) {
  if (!identifier || !identifier[0])
    return NULL;

  char *icon_name = find_desktop_icon(identifier);
  VLOG("Class '%s' -> icon '%s'", identifier, icon_name ? icon_name : "(null)");
  if (!icon_name)
    return NULL;

  /* Copy icon_name to local buffer since find_desktop_icon returns static buf */
  char resolved_name[256];
  strncpy(resolved_name, icon_name, sizeof(resolved_name) - 1);
  resolved_name[sizeof(resolved_name) - 1] = '\0';

  cairo_surface_t *surface = NULL;

  /* 1. If Icon= in .desktop was an absolute path */
  if (resolved_name[0] == '/' && file_exists(resolved_name)) {
    VLOG("Loading absolute path icon: %s", resolved_name);
    const char *slash = strrchr(resolved_name, '/');
    const char *base = slash ? slash + 1 : resolved_name;
    char base_name[256];
    strncpy(base_name, base, sizeof(base_name) - 1);
    base_name[sizeof(base_name) - 1] = '\0';
    char *dot = strrchr(base_name, '.');
    if (dot)
      *dot = '\0';

    surface = load_icon_from_path(resolved_name, size, base_name);
    if (surface)
      return surface;
    VLOG("Direct load failed, trying theme search for: %s", resolved_name);
  }

  /* 2. Search icon themes for resolved_name */
  surface = load_icon_by_theme_name(resolved_name, size);
  if (surface)
    return surface;

  /* 3. If identifier itself differs from resolved_name, try identifier directly
   *    in icon themes (useful when user specifies a raw icon name like "vscode") */
  if (strcasecmp(resolved_name, identifier) != 0) {
    surface = load_icon_by_theme_name(identifier, size);
  }

  return surface;
}

/* =========================================================================
 * PUBLIC API
 * ========================================================================= */

/* Initialize icon system */
void icons_init(const char *theme_name, const char *fallback) {
  icons_cleanup();
  init_paths();

  if (theme_name && theme_name[0]) {
    strncpy(current_theme, theme_name, sizeof(current_theme) - 1);
    current_theme[sizeof(current_theme) - 1] = '\0';
  }
  if (fallback && fallback[0]) {
    strncpy(fallback_theme_name, fallback, sizeof(fallback_theme_name) - 1);
    fallback_theme_name[sizeof(fallback_theme_name) - 1] = '\0';
  }

  cache_count = 0;
  cache_next_evict = 0;
  VLOG("Initialized: theme=%s, fallback=%s", current_theme,
       fallback_theme_name);
}

/* Load app icon by class name */
cairo_surface_t *load_app_icon(const char *class_name, int size) {
  if (!class_name || !class_name[0])
    return NULL;

  /* 1. Check cache using ORIGINAL class name (for consistency) */
  for (int i = 0; i < cache_count; i++) {
    if (strcmp(icon_cache[i].class_name, class_name) == 0 &&
        icon_cache[i].size == size) {
      if (icon_cache[i].surface) {
        cairo_surface_reference(icon_cache[i].surface);
      }
      return icon_cache[i].surface;
    }
  }

  cairo_surface_t *surface = NULL;

  /* 2. Priority 0: Check user [custom_icons] override from config.ini */
  const char *custom_target = get_custom_icon(class_name);
  if (custom_target && custom_target[0]) {
    VLOG("Custom icon override for '%s' -> '%s'", class_name, custom_target);
    if (strchr(custom_target, '/') != NULL) {
      /* Explicit file path (.png, .svg, .jpg, etc.) */
      if (file_exists(custom_target)) {
        surface = load_icon_from_path(custom_target, size, NULL);
      } else {
        LOG("Custom icon file not found: %s (falling back to default lookup)",
            custom_target);
      }
    } else {
      /* Icon name or class alias (e.g. kitty-work = kitty, code = vscode) */
      surface = load_icon_by_theme_name(custom_target, size);
      if (!surface) {
        surface = resolve_and_load_icon(custom_target, size);
      }
    }
  }

  /* 3. Built-in class mapping table (with fallback to raw class_name if
   *    the mapped icon isn't installed on this distro, e.g. Arch extra/code) */
  if (!surface) {
    const char *mapped_class = get_mapped_class(class_name);
    if (mapped_class) {
      VLOG("Mapped class '%s' -> '%s'", class_name, mapped_class);
      surface = resolve_and_load_icon(mapped_class, size);
      if (!surface && strcasecmp(mapped_class, class_name) != 0) {
        VLOG("Mapped icon '%s' not found, retrying with raw class '%s'",
             mapped_class, class_name);
      }
    }
  }

  /* 4. Standard lookup using raw class_name */
  if (!surface) {
    surface = resolve_and_load_icon(class_name, size);
  }

  /* 5. Cache result (including original class_name for cache lookup consistency) */
  int slot;
  if (cache_count < MAX_CACHE) {
    slot = cache_count++;
  } else {
    slot = cache_next_evict;
    cache_next_evict = (cache_next_evict + 1) % MAX_CACHE;
    if (icon_cache[slot].surface) {
      cairo_surface_destroy(icon_cache[slot].surface);
      icon_cache[slot].surface = NULL;
    }
  }
  strncpy(icon_cache[slot].class_name, class_name, 127);
  icon_cache[slot].class_name[127] = '\0';
  icon_cache[slot].size = size;
  icon_cache[slot].surface = surface;
  if (surface) {
    cairo_surface_reference(surface);
  }

  return surface;
}

/* Check if icon exists for app */
bool has_app_icon(const char *class_name) {
  if (!class_name)
    return false;

  for (int i = 0; i < cache_count; i++) {
    if (strcmp(icon_cache[i].class_name, class_name) == 0) {
      return icon_cache[i].surface != NULL;
    }
  }

  cairo_surface_t *s = load_app_icon(class_name, 48);
  if (s) {
    cairo_surface_destroy(s);
    return true;
  }
  return false;
}

/* Cleanup all cached icons */
void icons_cleanup(void) {
  for (int i = 0; i < cache_count; i++) {
    if (icon_cache[i].surface) {
      cairo_surface_destroy(icon_cache[i].surface);
      icon_cache[i].surface = NULL;
    }
  }
  cache_count = 0;
  cache_next_evict = 0;
  VLOG("Cache cleared");
}
