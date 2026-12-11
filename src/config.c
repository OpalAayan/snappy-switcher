/* src/config.c - Modular Configuration with Theme Support */
#define _POSIX_C_SOURCE 200809L

#include "config.h"
#include "log.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG(fmt, ...) SNAPPY_LOG("Config", fmt, ##__VA_ARGS__)
#define VLOG(fmt, ...) SNAPPY_VLOG("Config", fmt, ##__VA_ARGS__)

/* --- Defaults ("Snappy Slate" Theme) --- */
static void set_defaults(Config *cfg) {
  cfg->mode = MODE_CONTEXT;
  cfg->follow_monitor = false;
  cfg->show_workspace_badge = true;
  cfg->sticky_mode = false;
  cfg->ignore_pinned = false;
  cfg->ignore_special = true;
  /* Default Fallback / Debug Colors (0xRRGGBBAA) */
  cfg->background = 0xff0000ff;
  cfg->card_bg = 0x0000ffff;
  cfg->card_selected = 0xff8800ff;
  cfg->text_color = 0xffffffff;
  cfg->subtext_color = 0xffff00ff;
  cfg->border_color = 0x00ff00ff;
  cfg->bundle_bg = 0xff00ffff;
  cfg->badge_bg = 0x00ffffff;
  cfg->badge_text_color = 0xff0000ff;
  cfg->badge_bg_selected = 0xaa00ffff;
  cfg->badge_text_color_selected = 0xffff00ff;
  cfg->border_width = 1;
  cfg->card_border_width = 2;
  cfg->card_radius = 15;

  /* Layout */
  cfg->card_width = 160;
  cfg->card_height = 140;
  cfg->card_gap = 10;
  cfg->padding = 20;
  cfg->max_cols = 5;

  /* Icons */
  cfg->icon_size = 56;
  cfg->icon_radius = 15;
  cfg->icon_letter_size = 24;

  /* Error banner */
  // cfg->error_width = 480;
  // cfg->error_height = 160;
  cfg->error_font_size = 13;
  snprintf(cfg->icon_theme, sizeof(cfg->icon_theme), "%s", "Tela-dracula");
  snprintf(cfg->icon_fallback, sizeof(cfg->icon_fallback), "%s",
           "Tela-circle-dracula");
  cfg->show_letter_fallback = true;

  /* Font */
  snprintf(cfg->font_family, sizeof(cfg->font_family), "%s", "Sans");
  snprintf(cfg->font_weight, sizeof(cfg->font_weight), "%s", "Bold");
  cfg->title_size = 10;
}

static void validate_config(Config *cfg) {
  if (!cfg)
    return;
  if (cfg->max_cols < 1)
    cfg->max_cols = 1;
  if (cfg->card_width <= 0)
    cfg->card_width = 160;
  if (cfg->card_height <= 0)
    cfg->card_height = 140;
  if (cfg->icon_size <= 0)
    cfg->icon_size = 56;
  if (cfg->title_size <= 0)
    cfg->title_size = 10;
  if (cfg->icon_letter_size <= 0)
    cfg->icon_letter_size = 24;
  if (cfg->error_font_size <= 0)
    cfg->error_font_size = 13;
  if (cfg->padding < 0)
    cfg->padding = 0;
  if (cfg->card_gap < 0)
    cfg->card_gap = 0;
  if (cfg->card_radius < 0)
    cfg->card_radius = 0;
  if (cfg->icon_radius < 0)
    cfg->icon_radius = 0;
  if (cfg->border_width < 0)
    cfg->border_width = 0;
  if (cfg->card_border_width < 0)
    cfg->card_border_width = 0;
}

/* --- Hex Color Helper (supports #RRGGBB and #RRGGBBAA) --- */
static uint32_t parse_hex_color(const char *str) {
  if (!str)
    return 0;
  if (str[0] == '#')
    str++;
  uint32_t val = (uint32_t)strtoul(str, NULL, 16);
  size_t len = strlen(str);
  if (len <= 6)
    val = (val << 8) | 0xFF; /* RGB -> RGBA (fully opaque) */
  return val;
}

/* --- String Trimming --- */
static char *trim(char *str) {
  if (!str)
    return str;
  while (isspace((unsigned char)*str))
    str++;
  if (*str == '\0')
    return str;
  char *end = str + strlen(str) - 1;
  while (end > str &&
         (isspace((unsigned char)*end) || *end == '\n' || *end == '\r'))
    *end-- = '\0';
  return str;
}

/* --- Parse a single key-value pair --- */
static void apply_value(Config *cfg, const char *section, const char *key,
                        const char *val) {
  /* General */
  if (strcasecmp(section, "general") == 0) {
    if (strcasecmp(key, "mode") == 0) {
      if (strcasecmp(val, "context") == 0)
        cfg->mode = MODE_CONTEXT;
      else if (strcasecmp(val, "overview") == 0)
        cfg->mode = MODE_OVERVIEW;
    } else if (strcasecmp(key, "follow_monitor") == 0) {
      cfg->follow_monitor =
          (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0);
    } else if (strcasecmp(key, "show_workspace_badge") == 0) {
      cfg->show_workspace_badge =
          (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0);
    } else if (strcasecmp(key, "sticky_mode") == 0) {
      cfg->sticky_mode =
          (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0);
    } else if (strcasecmp(key, "ignore_pinned") == 0) {
      cfg->ignore_pinned =
          (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0);
    } else if (strcasecmp(key, "ignore_special") == 0) {
      cfg->ignore_special =
          (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0);
    }
  }
  /* Colors (from theme or manual override) */
  else if (strcasecmp(section, "colors") == 0 ||
           strcasecmp(section, "theme") == 0) {
    if (strcasecmp(key, "background") == 0)
      cfg->background = parse_hex_color(val);
    else if (strcasecmp(key, "card_bg") == 0)
      cfg->card_bg = parse_hex_color(val);
    else if (strcasecmp(key, "card_selected") == 0)
      cfg->card_selected = parse_hex_color(val);
    else if (strcasecmp(key, "text_color") == 0)
      cfg->text_color = parse_hex_color(val);
    else if (strcasecmp(key, "subtext_color") == 0)
      cfg->subtext_color = parse_hex_color(val);
    else if (strcasecmp(key, "border_color") == 0)
      cfg->border_color = parse_hex_color(val);
    else if (strcasecmp(key, "bundle_bg") == 0)
      cfg->bundle_bg = parse_hex_color(val);
    else if (strcasecmp(key, "badge_bg") == 0)
      cfg->badge_bg = parse_hex_color(val);
    else if (strcasecmp(key, "badge_text_color") == 0)
      cfg->badge_text_color = parse_hex_color(val);
    else if (strcasecmp(key, "badge_bg_selected") == 0) {
      cfg->badge_bg_selected = parse_hex_color(val);
      cfg->has_badge_bg_selected = true;
    } else if (strcasecmp(key, "badge_text_color_selected") == 0) {
      cfg->badge_text_color_selected = parse_hex_color(val);
      cfg->has_badge_text_color_selected = true;
    } else if (strcasecmp(key, "border_width") == 0)
      cfg->border_width = atoi(val);
    else if (strcasecmp(key, "card_border_width") == 0)
      cfg->card_border_width = atoi(val);
    else if (strcasecmp(key, "corner_radius") == 0)
      cfg->card_radius = atoi(val);
  }
  /* Layout */
  else if (strcasecmp(section, "layout") == 0) {
    if (strcasecmp(key, "card_width") == 0)
      cfg->card_width = atoi(val);
    else if (strcasecmp(key, "card_height") == 0)
      cfg->card_height = atoi(val);
    else if (strcasecmp(key, "card_gap") == 0)
      cfg->card_gap = atoi(val);
    else if (strcasecmp(key, "padding") == 0)
      cfg->padding = atoi(val);
    else if (strcasecmp(key, "max_cols") == 0)
      cfg->max_cols = atoi(val);
    else if (strcasecmp(key, "icon_size") == 0)
      cfg->icon_size = atoi(val);
    else if (strcasecmp(key, "icon_radius") == 0)
      cfg->icon_radius = atoi(val);
    // else if (strcasecmp(key, "error_width") == 0)
    // cfg->error_width = atoi(val);
    // else if (strcasecmp(key, "error_height") == 0)
    // cfg->error_height = atoi(val);
    else if (strcasecmp(key, "error_font_size") == 0)
      cfg->error_font_size = atoi(val);
  }
  /* Icons */
  else if (strcasecmp(section, "icons") == 0) {
    if (strcasecmp(key, "theme") == 0)
      snprintf(cfg->icon_theme, sizeof(cfg->icon_theme), "%s", val);
    else if (strcasecmp(key, "fallback") == 0)
      snprintf(cfg->icon_fallback, sizeof(cfg->icon_fallback), "%s", val);
    else if (strcasecmp(key, "show_letter_fallback") == 0)
      cfg->show_letter_fallback =
          (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0);
  }
  /* Font */
  else if (strcasecmp(section, "font") == 0) {
    if (strcasecmp(key, "family") == 0)
      snprintf(cfg->font_family, sizeof(cfg->font_family), "%s", val);
    else if (strcasecmp(key, "weight") == 0)
      snprintf(cfg->font_weight, sizeof(cfg->font_weight), "%s", val);
    else if (strcasecmp(key, "title_size") == 0)
      cfg->title_size = atoi(val);
    else if (strcasecmp(key, "icon_letter_size") == 0)
      cfg->icon_letter_size = atoi(val);
  }
  /* Custom Icons: map window class -> file path or theme icon name */
  else if (strcasecmp(section, "custom_icons") == 0 ||
           strcasecmp(section, "custom_icon") == 0) {
    if (key[0] == '\0' || val[0] == '\0')
      return;

    char expanded_val[512];
    if (val[0] == '~' && val[1] == '/') {
      const char *home = getenv("HOME");
      if (home && home[0] != '\0') {
        snprintf(expanded_val, sizeof(expanded_val), "%s%s", home, val + 1);
      } else {
        snprintf(expanded_val, sizeof(expanded_val), "%s", val);
      }
    } else {
      snprintf(expanded_val, sizeof(expanded_val), "%s", val);
    }

    /* Update existing entry if already present (e.g. second pass in load_config_from) */
    for (int i = 0; i < cfg->custom_icons_count; i++) {
      if (strcasecmp(cfg->custom_icons[i].wm_class, key) == 0) {
        snprintf(cfg->custom_icons[i].icon_target,
                 sizeof(cfg->custom_icons[i].icon_target), "%s", expanded_val);
        return;
      }
    }

    if (cfg->custom_icons_count < MAX_CUSTOM_ICONS) {
      CustomIconEntry *entry = &cfg->custom_icons[cfg->custom_icons_count++];
      snprintf(entry->wm_class, sizeof(entry->wm_class), "%s", key);
      snprintf(entry->icon_target, sizeof(entry->icon_target), "%s",
               expanded_val);
      VLOG("Custom icon mapping: '%s' -> '%s'", entry->wm_class,
           entry->icon_target);
    } else {
      LOG("Warning: MAX_CUSTOM_ICONS (%d) reached, ignoring '%s'",
          MAX_CUSTOM_ICONS, key);
    }
  }
}

/* --- Parse an INI file --- */
static int parse_ini_file(const char *path, Config *cfg, char *theme_name_out,
                          size_t theme_name_size, bool log_load) {
  FILE *f = fopen(path, "r");
  if (!f)
    return -1;

  if (log_load)
    LOG("Loading: %s", path);
  char line[512];
  char current_section[64] = "general";

  while (fgets(line, sizeof(line), f)) {
    char *start = trim(line);
    if (*start == ';' || *start == '#' || *start == '\0')
      continue;

    /* Section [section] */
    if (*start == '[') {
      char *end = strchr(start, ']');
      if (end) {
        *end = '\0';
        snprintf(current_section, sizeof(current_section), "%s", start + 1);
      }
      continue;
    }

    /* Key = Value */
    char *eq = strchr(start, '=');
    if (eq) {
      *eq = '\0';
      char *key = trim(start);
      char *val = trim(eq + 1);

      /* Special: Theme name reference */
      if (strcasecmp(current_section, "theme") == 0 &&
          strcasecmp(key, "name") == 0) {
        if (theme_name_out && theme_name_size > 0) {
          snprintf(theme_name_out, theme_name_size, "%s", val);
        }
        continue; /* Don't apply theme name as a color */
      }

      apply_value(cfg, current_section, key, val);
    }
  }

  fclose(f);
  return 0;
}

/* --- Load Theme File --- */
static int load_theme(const char *theme_name, Config *cfg) {
  if (!theme_name || theme_name[0] == '\0')
    return -1;

  const char *home = getenv("HOME");
  char path[1024];

  /* Search Order: User themes first, then system */
  const char *search_paths[] = {"%s/.config/snappy-switcher/themes/%s",
                                "/usr/share/snappy-switcher/themes/%s",
                                "/usr/local/share/snappy-switcher/themes/%s",
                                NULL};

  for (int i = 0; search_paths[i]; i++) {
    if (strstr(search_paths[i], "%s/.config")) {
      if (!home)
        continue;
      snprintf(path, sizeof(path), search_paths[i], home, theme_name);
    } else {
      snprintf(path, sizeof(path), search_paths[i], theme_name);
    }

    if (access(path, R_OK) == 0) {
      LOG("Loading theme: %s", path);
      return parse_ini_file(path, cfg, NULL, 0, false);
    }
  }

  LOG("Theme not found: %s (using defaults)", theme_name);
  return -1;
}

/* --- Safe recursive mkdir (no shell execution) --- */
static int mkdir_recursive(const char *path, mode_t mode) {
  char tmp[1024];
  char *p = NULL;
  size_t len;

  snprintf(tmp, sizeof(tmp), "%s", path);
  len = strlen(tmp);
  if (len == 0)
    return -1;
  if (tmp[len - 1] == '/')
    tmp[len - 1] = '\0';

  for (p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(tmp, mode) < 0 && errno != EEXIST)
        return -1;
      *p = '/';
    }
  }
  return (mkdir(tmp, mode) < 0 && errno != EEXIST) ? -1 : 0;
}

/* --- Create Default Config File (Self-Healing) --- */
static void create_default_config(const char *path) {
  /* Create parent directories if needed */
  char dir_path[1024];
  snprintf(dir_path, sizeof(dir_path), "%s", path);

  /* Find last slash to get directory */
  char *last_slash = strrchr(dir_path, '/');
  if (last_slash) {
    *last_slash = '\0';
    /* Create config directory safely (no shell execution) */
    if (mkdir_recursive(dir_path, 0755) < 0 && errno != EEXIST) {
      LOG("Failed to create config directory: %s", dir_path);
    }
  }

  FILE *f = fopen(path, "w");
  if (!f) {
    LOG("Failed to create config file: %s", path);
    return;
  }

  /* Write minimal self-documenting default config */
  fprintf(f, "# Snappy Switcher Configuration\n");
  fprintf(f, "# Auto-generated default config\n\n");
  fprintf(f, "[general]\n");
  fprintf(f, "# mode = context | overview\n");
  fprintf(f, "mode = context\n\n");
  fprintf(f, "[theme]\n");
  fprintf(f, "# Available: snappy-slate, tokyo-night, catppuccin-mocha,\n");
  fprintf(f, "#            dracula, nord, gruvbox-dark, rose-pine, etc.\n");
  fprintf(f, "name = snappy-slate.ini\n\n");
  fprintf(f, "[icons]\n");
  fprintf(f, "theme = Tela-dracula\n");
  fprintf(f, "fallback = Tela-circle-dracula\n");
  fprintf(f, "show_letter_fallback = true\n\n");
  fprintf(f, "# See config.ini.example for all available options.\n");

  fclose(f);
  LOG("Missing config.ini. Created default at: %s", path);
}

/* --- Main Config Loader --- */
Config *load_config_from(const char *path) {
  Config *cfg = malloc(sizeof(Config));
  if (!cfg)
    return NULL;
  memset(cfg, 0, sizeof(Config));

  set_defaults(cfg);

  char config_path[1024];
  bool use_default_search = (path == NULL || path[0] == '\0');

  if (use_default_search) {
    const char *home = getenv("HOME");
    if (!home) {
      validate_config(cfg);
      return cfg;
    }
    snprintf(config_path, sizeof(config_path),
             "%s/.config/snappy-switcher/config.ini", home);
    path = config_path;
  } else {
    snprintf(config_path, sizeof(config_path), "%s", path);
  }

  const char *effective_path = path;

  /* First Pass: Read config and extract theme name */
  char theme_name[256] = "";
  if (parse_ini_file(path, cfg, theme_name, sizeof(theme_name), true) < 0) {
    if (use_default_search) {
      /* Try system config */
      if (parse_ini_file("/etc/xdg/snappy-switcher/config.ini", cfg, theme_name,
                         sizeof(theme_name), true) == 0) {
        effective_path = "/etc/xdg/snappy-switcher/config.ini";
      } else {
        create_default_config(config_path);
        snprintf(theme_name, sizeof(theme_name), "%s", "snappy-slate.ini");
        LOG("Using defaults with snappy-slate theme");
      }
    } else {
      LOG("Config file not found: %s (using defaults)", path);
      snprintf(theme_name, sizeof(theme_name), "%s", "snappy-slate.ini");
    }
  }

  if (theme_name[0] != '\0')
    load_theme(theme_name, cfg);

  parse_ini_file(effective_path, cfg, NULL, 0, false);

  validate_config(cfg);
  return cfg;
}

Config *load_config(void) { return load_config_from(NULL); }

Config *get_default_config(void) {
  Config *cfg = malloc(sizeof(Config));
  if (cfg) {
    memset(cfg, 0, sizeof(Config));
    set_defaults(cfg);
    validate_config(cfg);
  }
  return cfg;
}

void free_config(Config *cfg) { free(cfg); }

void color_to_rgba(uint32_t color, double *r, double *g, double *b, double *a) {
  *r = ((color >> 24) & 0xFF) / 255.0;
  *g = ((color >> 16) & 0xFF) / 255.0;
  *b = ((color >> 8) & 0xFF) / 255.0;
  *a = (color & 0xFF) / 255.0;
}
