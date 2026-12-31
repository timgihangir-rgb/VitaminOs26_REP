/* programs/common/gfxconf.h — конфигурация графического окружения.
 *
 * Читается обоими процессами оболочки: графическим сервером (/bin/gfxsrv)
 * и менеджером окон (/bin/wm). Сначала берётся личный /home/<user>/gfx.conf
 * текущего пользователя, а если его нет — общий /etc/gfx.conf. Формат строк
 * `ключ = значение`, комментарии начинаются с `#` или `;`.
 *
 * Неизвестные ключи игнорируются, значения зажимаются в безопасные
 * диапазоны, поэтому опечатка в конфиге не ломает рабочий стол.
 */

#ifndef VITA_GFXCONF_H
#define VITA_GFXCONF_H

#include "gfx.h"
#include "vitauser.h"
#include "personalconf.h"
#include "conf_defaults.h"

#define GFX_CONF_MAX 32768

struct gfx_config {
    /* ─── Сервер (gfxsrv) ───────────────────────────────────────────── */
    int idle_sleep_ms;
    int drag_interval_ms;
    int clock_poll_ms;
    int clock_idle_ms;
    int cursor_enabled;

    /* ─── Менеджер окон (wm) ────────────────────────────────────────── */
    int double_click_ms;
    int drag_threshold;
    int autostart_clock;

    /* ─── Раскладка рабочего стола ──────────────────────────────────── */
    int show_icons;
    int icon_labels;
    int icon_x, icon_y, icon_w, icon_h, icon_pitch;

    int taskbar_h;
    int start_x, start_margin, start_w, start_h;
    int tray_w, tray_margin;
    int task_x, task_gap, task_max_w, task_y_off, task_h;

    int menu_w, menu_strip, menu_pad, menu_item_h, menu_sep_h, menu_min_h;
    int show_clock;

    /* ─── Тексты оболочки ───────────────────────────────────────────── */
    char start_label[24];
    char menu_title[48];
    char shutdown_label[32];
    char reboot_label[32];

    /* ─── Тема ──────────────────────────────────────────────────────── */
    unsigned int white, black;
    unsigned int desk_bg;
    unsigned int icon_text, icon_shadow, icon_sel_bg, icon_sel_text;
    unsigned int taskbar_bg, taskbar_light, taskbar_text, tray_bg;
    unsigned int start_logo_a, start_logo_b, start_logo_c, start_logo_d;

    unsigned int btn_face, btn_light, btn_shadow, btn_dark;
    unsigned int btn_text, btn_text_disabled;

    unsigned int win_shadow;
    unsigned int win_border_light, win_border_white;
    unsigned int win_border_shadow, win_border_dark;

    unsigned int title_act_l, title_act_r, title_inact;
    unsigned int title_text, title_text_off;

    unsigned int hilite_bg, hilite_text;
    unsigned int menu_bg, menu_strip_bg, menu_text, menu_strip_text;
    unsigned int menu_sep_dark, menu_sep_light;
    unsigned int menu_hilite_bg, menu_hilite_text;

    unsigned int cursor_fill, cursor_outline;

    /* ─── Размеры окон приложений по умолчанию ──────────────────────── */
    int files_w, files_h;
    int editor_w, editor_h;
    int viewer_w, viewer_h;
    int player_w, player_h;
};

static struct gfx_config gfx_cfg = {
    1, 0, 250, 30, 1,           /* server */
    400, 4, 1,                  /* wm */
    1, 1, 16, 16, 64, 64, 76,   /* desktop icons */
    32,                         /* taskbar_h */
    3, 3, 80, 26,               /* start */
    76, 4,                      /* tray */
    88, 3, 160, 4, 24,          /* task buttons */
    220, 24, 6, 30, 8, 140,     /* start menu */
    1,                          /* show_clock */
    "Start", "Vitamin OS 26", "Shut down", "Restart",

    0xFFFFFF, 0x000000,         /* white, black */
    0x008080,                   /* desk_bg */
    0xFFFFFF, 0x000000, 0x000080, 0xFFFFFF, /* icons */
    0xC0C0C0, 0xFFFFFF, 0x000000, 0xC0C0C0, /* taskbar/tray */
    0xC00000, 0x008000, 0x0000C0, 0xC0C000, /* start logo */
    0xC0C0C0, 0xDFDFDF, 0x808080, 0x404040, /* buttons */
    0x000000, 0x808080,
    0x404040,                   /* window shadow */
    0xDFDFDF, 0xFFFFFF, 0x808080, 0x404040, /* window borders */
    0x000080, 0x1084D0, 0x808080, /* titles */
    0xFFFFFF, 0xDFDFDF,
    0x000080, 0xFFFFFF,         /* selection */
    0xC0C0C0, 0x404040, 0x000000, 0xDFDFDF, /* menu */
    0x808080, 0xDFDFDF,
    0x000080, 0xFFFFFF,         /* menu selection */
    0xFFFFFF, 0x000000,         /* cursor */
    720, 520, 860, 580, 820, 560, 500, 240 /* app window sizes */
    /* Terminal window size lives in the user's ~/term.conf, not here. */
};

static void gc_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (cap <= 0)
        return;
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int gc_streq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static char *gc_trim_left(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static void gc_trim_right(char *s) {
    int n = 0;
    while (s[n])
        n++;
    while (n > 0) {
        char c = s[n - 1];
        if (c != ' ' && c != '\t' && c != '\r')
            break;
        s[--n] = 0;
    }
}

static int gc_parse_int(const char *s, int fallback) {
    int v = 0, any = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        any = 1;
        s++;
    }
    return any ? v : fallback;
}

static int gc_parse_bool(const char *s, int fallback) {
    if (gc_streq(s, "on") || gc_streq(s, "yes") || gc_streq(s, "true") ||
        gc_streq(s, "1"))
        return 1;
    if (gc_streq(s, "off") || gc_streq(s, "no") || gc_streq(s, "false") ||
        gc_streq(s, "0"))
        return 0;
    return fallback;
}

static int gc_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static unsigned int gc_parse_color(const char *s, unsigned int fallback) {
    unsigned int v = 0;
    int any = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    if (s[0] == '#') {
        s++;
        while (gc_hex(*s) >= 0) {
            v = (v << 4) | (unsigned int)gc_hex(*s);
            any = 1;
            s++;
        }
        return any ? (v & 0xFFFFFFu) : fallback;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        while (gc_hex(*s) >= 0) {
            v = (v << 4) | (unsigned int)gc_hex(*s);
            any = 1;
            s++;
        }
        return any ? (v & 0xFFFFFFu) : fallback;
    }
    if (s[0] >= '0' && s[0] <= '9') {
        unsigned int dec = 0;
        int n = 0;
        while (*s >= '0' && *s <= '9' && n < 8) {
            dec = dec * 10 + (unsigned int)(*s - '0');
            s++;
            n++;
        }
        return n ? (dec & 0xFFFFFFu) : fallback;
    }
    if (gc_streq(s, "black")) return 0x000000;
    if (gc_streq(s, "white")) return 0xFFFFFF;
    if (gc_streq(s, "red")) return 0xC00000;
    if (gc_streq(s, "green")) return 0x008000;
    if (gc_streq(s, "blue")) return 0x0000C0;
    if (gc_streq(s, "yellow")) return 0xFFFF00;
    if (gc_streq(s, "cyan") || gc_streq(s, "aqua")) return 0x00FFFF;
    if (gc_streq(s, "magenta") || gc_streq(s, "fuchsia")) return 0xFF00FF;
    if (gc_streq(s, "gray") || gc_streq(s, "grey") ||
        gc_streq(s, "silver")) return 0xC0C0C0;
    if (gc_streq(s, "dark_gray") || gc_streq(s, "dark_grey")) return 0x808080;
    if (gc_streq(s, "light_gray") || gc_streq(s, "light_grey")) return 0xDFDFDF;
    if (gc_streq(s, "teal")) return 0x008080;
    if (gc_streq(s, "navy")) return 0x000080;
    if (gc_streq(s, "maroon")) return 0x800000;
    if (gc_streq(s, "olive")) return 0x808000;
    if (gc_streq(s, "purple")) return 0x800080;
    if (gc_streq(s, "lime")) return 0x00FF00;
    if (gc_streq(s, "orange")) return 0xFF8000;
    return fallback;
}

static int gc_clamp(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void gc_apply(const char *key, const char *value) {
    if (gc_streq(key, "server.idle_sleep_ms"))
        gfx_cfg.idle_sleep_ms = gc_parse_int(value, gfx_cfg.idle_sleep_ms);
    else if (gc_streq(key, "server.drag_interval_ms"))
        gfx_cfg.drag_interval_ms = gc_parse_int(value, gfx_cfg.drag_interval_ms);
    else if (gc_streq(key, "server.clock_poll_ms"))
        gfx_cfg.clock_poll_ms = gc_parse_int(value, gfx_cfg.clock_poll_ms);
    else if (gc_streq(key, "server.clock_idle_ms"))
        gfx_cfg.clock_idle_ms = gc_parse_int(value, gfx_cfg.clock_idle_ms);
    else if (gc_streq(key, "server.cursor_enabled"))
        gfx_cfg.cursor_enabled = gc_parse_bool(value, gfx_cfg.cursor_enabled);
    else if (gc_streq(key, "server.cursor_fill"))
        gfx_cfg.cursor_fill = gc_parse_color(value, gfx_cfg.cursor_fill);
    else if (gc_streq(key, "server.cursor_outline"))
        gfx_cfg.cursor_outline = gc_parse_color(value, gfx_cfg.cursor_outline);

    else if (gc_streq(key, "wm.double_click_ms"))
        gfx_cfg.double_click_ms = gc_parse_int(value, gfx_cfg.double_click_ms);
    else if (gc_streq(key, "wm.drag_threshold"))
        gfx_cfg.drag_threshold = gc_parse_int(value, gfx_cfg.drag_threshold);
    else if (gc_streq(key, "wm.autostart_clock"))
        gfx_cfg.autostart_clock = gc_parse_bool(value, gfx_cfg.autostart_clock);

    else if (gc_streq(key, "desk.show_icons"))
        gfx_cfg.show_icons = gc_parse_bool(value, gfx_cfg.show_icons);
    else if (gc_streq(key, "desk.icon_labels"))
        gfx_cfg.icon_labels = gc_parse_bool(value, gfx_cfg.icon_labels);
    else if (gc_streq(key, "desk.icon_x"))
        gfx_cfg.icon_x = gc_parse_int(value, gfx_cfg.icon_x);
    else if (gc_streq(key, "desk.icon_y"))
        gfx_cfg.icon_y = gc_parse_int(value, gfx_cfg.icon_y);
    else if (gc_streq(key, "desk.icon_w"))
        gfx_cfg.icon_w = gc_parse_int(value, gfx_cfg.icon_w);
    else if (gc_streq(key, "desk.icon_h"))
        gfx_cfg.icon_h = gc_parse_int(value, gfx_cfg.icon_h);
    else if (gc_streq(key, "desk.icon_pitch"))
        gfx_cfg.icon_pitch = gc_parse_int(value, gfx_cfg.icon_pitch);

    else if (gc_streq(key, "desk.taskbar_h"))
        gfx_cfg.taskbar_h = gc_parse_int(value, gfx_cfg.taskbar_h);
    else if (gc_streq(key, "desk.start_x"))
        gfx_cfg.start_x = gc_parse_int(value, gfx_cfg.start_x);
    else if (gc_streq(key, "desk.start_margin"))
        gfx_cfg.start_margin = gc_parse_int(value, gfx_cfg.start_margin);
    else if (gc_streq(key, "desk.start_w"))
        gfx_cfg.start_w = gc_parse_int(value, gfx_cfg.start_w);
    else if (gc_streq(key, "desk.start_h"))
        gfx_cfg.start_h = gc_parse_int(value, gfx_cfg.start_h);
    else if (gc_streq(key, "desk.tray_w"))
        gfx_cfg.tray_w = gc_parse_int(value, gfx_cfg.tray_w);
    else if (gc_streq(key, "desk.tray_margin"))
        gfx_cfg.tray_margin = gc_parse_int(value, gfx_cfg.tray_margin);
    else if (gc_streq(key, "desk.task_x"))
        gfx_cfg.task_x = gc_parse_int(value, gfx_cfg.task_x);
    else if (gc_streq(key, "desk.task_gap"))
        gfx_cfg.task_gap = gc_parse_int(value, gfx_cfg.task_gap);
    else if (gc_streq(key, "desk.task_max_w"))
        gfx_cfg.task_max_w = gc_parse_int(value, gfx_cfg.task_max_w);
    else if (gc_streq(key, "desk.task_y_off"))
        gfx_cfg.task_y_off = gc_parse_int(value, gfx_cfg.task_y_off);
    else if (gc_streq(key, "desk.task_h"))
        gfx_cfg.task_h = gc_parse_int(value, gfx_cfg.task_h);
    else if (gc_streq(key, "desk.show_clock"))
        gfx_cfg.show_clock = gc_parse_bool(value, gfx_cfg.show_clock);

    else if (gc_streq(key, "menu.width"))
        gfx_cfg.menu_w = gc_parse_int(value, gfx_cfg.menu_w);
    else if (gc_streq(key, "menu.strip"))
        gfx_cfg.menu_strip = gc_parse_int(value, gfx_cfg.menu_strip);
    else if (gc_streq(key, "menu.pad"))
        gfx_cfg.menu_pad = gc_parse_int(value, gfx_cfg.menu_pad);
    else if (gc_streq(key, "menu.item_h"))
        gfx_cfg.menu_item_h = gc_parse_int(value, gfx_cfg.menu_item_h);
    else if (gc_streq(key, "menu.sep_h"))
        gfx_cfg.menu_sep_h = gc_parse_int(value, gfx_cfg.menu_sep_h);
    else if (gc_streq(key, "menu.min_h"))
        gfx_cfg.menu_min_h = gc_parse_int(value, gfx_cfg.menu_min_h);

    else if (gc_streq(key, "desk.start_label"))
        gc_copy(gfx_cfg.start_label, sizeof(gfx_cfg.start_label), value);
    else if (gc_streq(key, "desk.menu_title"))
        gc_copy(gfx_cfg.menu_title, sizeof(gfx_cfg.menu_title), value);
    else if (gc_streq(key, "desk.shutdown_label"))
        gc_copy(gfx_cfg.shutdown_label, sizeof(gfx_cfg.shutdown_label), value);
    else if (gc_streq(key, "desk.reboot_label"))
        gc_copy(gfx_cfg.reboot_label, sizeof(gfx_cfg.reboot_label), value);

    else if (gc_streq(key, "theme.white"))
        gfx_cfg.white = gc_parse_color(value, gfx_cfg.white);
    else if (gc_streq(key, "theme.black"))
        gfx_cfg.black = gc_parse_color(value, gfx_cfg.black);
    else if (gc_streq(key, "desk.background"))
        gfx_cfg.desk_bg = gc_parse_color(value, gfx_cfg.desk_bg);
    else if (gc_streq(key, "desk.icon_text"))
        gfx_cfg.icon_text = gc_parse_color(value, gfx_cfg.icon_text);
    else if (gc_streq(key, "desk.icon_shadow"))
        gfx_cfg.icon_shadow = gc_parse_color(value, gfx_cfg.icon_shadow);
    else if (gc_streq(key, "desk.icon_sel_bg"))
        gfx_cfg.icon_sel_bg = gc_parse_color(value, gfx_cfg.icon_sel_bg);
    else if (gc_streq(key, "desk.icon_sel_text"))
        gfx_cfg.icon_sel_text = gc_parse_color(value, gfx_cfg.icon_sel_text);
    else if (gc_streq(key, "desk.taskbar_bg"))
        gfx_cfg.taskbar_bg = gc_parse_color(value, gfx_cfg.taskbar_bg);
    else if (gc_streq(key, "desk.taskbar_light"))
        gfx_cfg.taskbar_light = gc_parse_color(value, gfx_cfg.taskbar_light);
    else if (gc_streq(key, "desk.taskbar_text"))
        gfx_cfg.taskbar_text = gc_parse_color(value, gfx_cfg.taskbar_text);
    else if (gc_streq(key, "desk.tray_bg"))
        gfx_cfg.tray_bg = gc_parse_color(value, gfx_cfg.tray_bg);
    else if (gc_streq(key, "desk.start_logo_a"))
        gfx_cfg.start_logo_a = gc_parse_color(value, gfx_cfg.start_logo_a);
    else if (gc_streq(key, "desk.start_logo_b"))
        gfx_cfg.start_logo_b = gc_parse_color(value, gfx_cfg.start_logo_b);
    else if (gc_streq(key, "desk.start_logo_c"))
        gfx_cfg.start_logo_c = gc_parse_color(value, gfx_cfg.start_logo_c);
    else if (gc_streq(key, "desk.start_logo_d"))
        gfx_cfg.start_logo_d = gc_parse_color(value, gfx_cfg.start_logo_d);

    else if (gc_streq(key, "button.face"))
        gfx_cfg.btn_face = gc_parse_color(value, gfx_cfg.btn_face);
    else if (gc_streq(key, "button.light"))
        gfx_cfg.btn_light = gc_parse_color(value, gfx_cfg.btn_light);
    else if (gc_streq(key, "button.shadow"))
        gfx_cfg.btn_shadow = gc_parse_color(value, gfx_cfg.btn_shadow);
    else if (gc_streq(key, "button.dark"))
        gfx_cfg.btn_dark = gc_parse_color(value, gfx_cfg.btn_dark);
    else if (gc_streq(key, "button.text"))
        gfx_cfg.btn_text = gc_parse_color(value, gfx_cfg.btn_text);
    else if (gc_streq(key, "button.text_disabled"))
        gfx_cfg.btn_text_disabled = gc_parse_color(value, gfx_cfg.btn_text_disabled);

    else if (gc_streq(key, "window.shadow"))
        gfx_cfg.win_shadow = gc_parse_color(value, gfx_cfg.win_shadow);
    else if (gc_streq(key, "window.border_light"))
        gfx_cfg.win_border_light = gc_parse_color(value, gfx_cfg.win_border_light);
    else if (gc_streq(key, "window.border_white"))
        gfx_cfg.win_border_white = gc_parse_color(value, gfx_cfg.win_border_white);
    else if (gc_streq(key, "window.border_shadow"))
        gfx_cfg.win_border_shadow = gc_parse_color(value, gfx_cfg.win_border_shadow);
    else if (gc_streq(key, "window.border_dark"))
        gfx_cfg.win_border_dark = gc_parse_color(value, gfx_cfg.win_border_dark);
    else if (gc_streq(key, "window.title_active_left"))
        gfx_cfg.title_act_l = gc_parse_color(value, gfx_cfg.title_act_l);
    else if (gc_streq(key, "window.title_active_right"))
        gfx_cfg.title_act_r = gc_parse_color(value, gfx_cfg.title_act_r);
    else if (gc_streq(key, "window.title_inactive"))
        gfx_cfg.title_inact = gc_parse_color(value, gfx_cfg.title_inact);
    else if (gc_streq(key, "window.title_active_text"))
        gfx_cfg.title_text = gc_parse_color(value, gfx_cfg.title_text);
    else if (gc_streq(key, "window.title_inactive_text"))
        gfx_cfg.title_text_off = gc_parse_color(value, gfx_cfg.title_text_off);

    else if (gc_streq(key, "selection.background"))
        gfx_cfg.hilite_bg = gc_parse_color(value, gfx_cfg.hilite_bg);
    else if (gc_streq(key, "selection.text"))
        gfx_cfg.hilite_text = gc_parse_color(value, gfx_cfg.hilite_text);

    else if (gc_streq(key, "menu.background"))
        gfx_cfg.menu_bg = gc_parse_color(value, gfx_cfg.menu_bg);
    else if (gc_streq(key, "menu.strip_bg"))
        gfx_cfg.menu_strip_bg = gc_parse_color(value, gfx_cfg.menu_strip_bg);
    else if (gc_streq(key, "menu.text"))
        gfx_cfg.menu_text = gc_parse_color(value, gfx_cfg.menu_text);
    else if (gc_streq(key, "menu.strip_text"))
        gfx_cfg.menu_strip_text = gc_parse_color(value, gfx_cfg.menu_strip_text);
    else if (gc_streq(key, "menu.separator_dark"))
        gfx_cfg.menu_sep_dark = gc_parse_color(value, gfx_cfg.menu_sep_dark);
    else if (gc_streq(key, "menu.separator_light"))
        gfx_cfg.menu_sep_light = gc_parse_color(value, gfx_cfg.menu_sep_light);
    else if (gc_streq(key, "menu.hilite_bg"))
        gfx_cfg.menu_hilite_bg = gc_parse_color(value, gfx_cfg.menu_hilite_bg);
    else if (gc_streq(key, "menu.hilite_text"))
        gfx_cfg.menu_hilite_text = gc_parse_color(value, gfx_cfg.menu_hilite_text);

    else if (gc_streq(key, "app.files.width"))
        gfx_cfg.files_w = gc_parse_int(value, gfx_cfg.files_w);
    else if (gc_streq(key, "app.files.height"))
        gfx_cfg.files_h = gc_parse_int(value, gfx_cfg.files_h);
    else if (gc_streq(key, "app.vitawm.width"))
        gfx_cfg.editor_w = gc_parse_int(value, gfx_cfg.editor_w);
    else if (gc_streq(key, "app.vitawm.height"))
        gfx_cfg.editor_h = gc_parse_int(value, gfx_cfg.editor_h);
    else if (gc_streq(key, "app.viewer.width"))
        gfx_cfg.viewer_w = gc_parse_int(value, gfx_cfg.viewer_w);
    else if (gc_streq(key, "app.viewer.height"))
        gfx_cfg.viewer_h = gc_parse_int(value, gfx_cfg.viewer_h);
    else if (gc_streq(key, "app.player.width"))
        gfx_cfg.player_w = gc_parse_int(value, gfx_cfg.player_w);
    else if (gc_streq(key, "app.player.height"))
        gfx_cfg.player_h = gc_parse_int(value, gfx_cfg.player_h);
}

static void gfx_conf_validate(void) {
    gfx_cfg.idle_sleep_ms = gc_clamp(gfx_cfg.idle_sleep_ms, 0, 100);
    gfx_cfg.drag_interval_ms = gc_clamp(gfx_cfg.drag_interval_ms, 0, 200);
    gfx_cfg.clock_poll_ms = gc_clamp(gfx_cfg.clock_poll_ms, 50, 5000);
    gfx_cfg.clock_idle_ms = gc_clamp(gfx_cfg.clock_idle_ms, 0, 2000);
    gfx_cfg.double_click_ms = gc_clamp(gfx_cfg.double_click_ms, 100, 2000);
    gfx_cfg.drag_threshold = gc_clamp(gfx_cfg.drag_threshold, 1, 32);

    gfx_cfg.taskbar_h = gc_clamp(gfx_cfg.taskbar_h, 20, 96);
    gfx_cfg.start_margin = gc_clamp(gfx_cfg.start_margin, 0, 16);
    gfx_cfg.start_w = gc_clamp(gfx_cfg.start_w, 40, 240);
    gfx_cfg.start_h = gc_clamp(gfx_cfg.start_h, 16, gfx_cfg.taskbar_h - 2);
    gfx_cfg.start_x = gc_clamp(gfx_cfg.start_x, 0, 64);
    gfx_cfg.tray_w = gc_clamp(gfx_cfg.tray_w, 40, 200);
    gfx_cfg.tray_margin = gc_clamp(gfx_cfg.tray_margin, 0, 16);
    gfx_cfg.task_x = gc_clamp(gfx_cfg.task_x, 20, 400);
    gfx_cfg.task_gap = gc_clamp(gfx_cfg.task_gap, 0, 16);
    gfx_cfg.task_max_w = gc_clamp(gfx_cfg.task_max_w, 60, 400);
    gfx_cfg.task_y_off = gc_clamp(gfx_cfg.task_y_off, 0, gfx_cfg.taskbar_h - 16);
    gfx_cfg.task_h = gc_clamp(gfx_cfg.task_h, 16, gfx_cfg.taskbar_h - gfx_cfg.task_y_off);

    gfx_cfg.icon_w = gc_clamp(gfx_cfg.icon_w, 32, 160);
    gfx_cfg.icon_h = gc_clamp(gfx_cfg.icon_h, 32, 160);
    gfx_cfg.icon_pitch = gc_clamp(gfx_cfg.icon_pitch, gfx_cfg.icon_h, gfx_cfg.icon_h + 80);
    gfx_cfg.icon_x = gc_clamp(gfx_cfg.icon_x, 0, 300);
    gfx_cfg.icon_y = gc_clamp(gfx_cfg.icon_y, 0, 300);

    gfx_cfg.menu_w = gc_clamp(gfx_cfg.menu_w, 140, 480);
    gfx_cfg.menu_strip = gc_clamp(gfx_cfg.menu_strip, 8, gfx_cfg.menu_w - 60);
    gfx_cfg.menu_pad = gc_clamp(gfx_cfg.menu_pad, 0, 32);
    gfx_cfg.menu_item_h = gc_clamp(gfx_cfg.menu_item_h, 18, 64);
    gfx_cfg.menu_sep_h = gc_clamp(gfx_cfg.menu_sep_h, 2, 32);
    gfx_cfg.menu_min_h = gc_clamp(gfx_cfg.menu_min_h, 80, 600);

    gfx_cfg.files_w = gc_clamp(gfx_cfg.files_w, 280, 1280);
    gfx_cfg.files_h = gc_clamp(gfx_cfg.files_h, 180, 800);
    gfx_cfg.editor_w = gc_clamp(gfx_cfg.editor_w, 300, 1280);
    gfx_cfg.editor_h = gc_clamp(gfx_cfg.editor_h, 200, 800);
    gfx_cfg.viewer_w = gc_clamp(gfx_cfg.viewer_w, 300, 1280);
    gfx_cfg.viewer_h = gc_clamp(gfx_cfg.viewer_h, 200, 800);
    gfx_cfg.player_w = gc_clamp(gfx_cfg.player_w, 280, 1280);
    gfx_cfg.player_h = gc_clamp(gfx_cfg.player_h, 180, 800);
}

/* Собирает путь /home/<user>/gfx.conf для текущего пользователя.
 * Возвращает 0, если имя пользователя недоступно. */
static int gc_user_conf_path(char *path, int cap) {
    static const char home[] = "/home/";
    static const char file[] = "/gfx.conf";
    char user[40];
    int i = 0, j = 0, n;

    n = abi_whoami(user, sizeof user);
    if (n <= 0)
        return 0;
    user[sizeof user - 1] = 0;
    while (user[i] && i < (int)sizeof user - 1)
        i++;
    if (i == 0)
        return 0;
    if (cap <= (int)(sizeof home - 1 + sizeof file))
        return 0;
    for (j = 0; j < (int)(sizeof home - 1); j++)
        path[j] = home[j];
    if (i + j + (int)(sizeof file - 1) >= cap)
        return 0;
    for (n = 0; n < i; n++)
        path[j + n] = user[n];
    j += i;
    for (n = 0; n < (int)(sizeof file - 1); n++)
        path[j + n] = file[n];
    j += (int)(sizeof file - 1);
    path[j] = 0;
    return 1;
}

static void gfx_conf_load(void) {
    static char buf[GFX_CONF_MAX];
    char path[128];
    int n;

    if (gc_user_conf_path(path, sizeof path)) {
        /* Личный конфиг создаёт сама оболочка: при первом запуске пишем
         * значения по умолчанию в /home/<user>/gfx.conf. */
        static int seeded;
        if (!seeded) {
            seeded = 1;
            personal_conf_ensure(path, VITA_DEFAULT_GFX_CONF);
        }
        n = abi_vfs_read(path, buf, sizeof(buf) - 1);
        if (n < 0)
            n = abi_vfs_read("/etc/gfx.conf", buf, sizeof(buf) - 1);
    } else {
        n = abi_vfs_read("/etc/gfx.conf", buf, sizeof(buf) - 1);
    }
    if (n <= 0)
        return;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    buf[n] = 0;
    {
        char *line = buf;
        while (*line) {
            char *end = line;
            char saved;
            while (*end && *end != '\n' && *end != '\r')
                end++;
            saved = *end;
            *end = 0;
            {
                char *text = gc_trim_left(line);
                gc_trim_right(text);
                if (*text && *text != '#' && *text != ';') {
                    char *eq = text;
                    while (*eq && *eq != '=')
                        eq++;
                    if (*eq == '=') {
                        char *key, *value;
                        *eq = 0;
                        key = gc_trim_left(text);
                        gc_trim_right(key);
                        value = gc_trim_left(eq + 1);
                        gc_trim_right(value);
                        if (*key)
                            gc_apply(key, value);
                    }
                }
            }
            if (!saved)
                break;
            line = end + 1;
            if (saved == '\r' && *line == '\n')
                line++;
        }
    }
    gfx_conf_validate();
}

#endif /* VITA_GFXCONF_H */
