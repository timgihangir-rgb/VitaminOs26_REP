/* programs/settings/main.c — графическая настройка конфигов VitaminOS26.
 *
 * Это тонкая оболочка над текстовыми конфигами:
 *   Desktop  -> ~/gfx.conf      (у root: /etc/gfx.conf)
 *   Sound    -> ~/audio.conf    (у root: /etc/audio.conf)
 *   System   -> /etc/vita.conf
 *   Terminal -> ~/term.conf     (у root: /root/term.conf)
 *
 * Программа читает и переписывает только нужные строки `ключ = значение`,
 * сохраняя остальные комментарии и настройки файла. После изменения
 * конфиг применяется сразу: gfx.conf — через UI->cfg_reload (gfxsrv/wm
 * перечитывают его на лету), audio.conf — sndsrv сам следит за файлом,
 * vita.conf — через `config reload`.
 *
 * Управление: мышь или клавиатура.
 *   Tab          переключить раздел
 *   Up/Down      выбрать строку
 *   Enter/Space  переключить bool / начать редактирование значения
 *   Left/Right   уменьшить/увеличить число
 *   Enter        применить введённое значение, Esc — отменить
 *   Reload       перечитать файл, Close — закрыть окно
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"

#define MAX_ROWS 20
#define CFG_MAX 32768

#define T_BOOL  0
#define T_INT   1
#define T_COLOR 2
#define T_TEXT  3

struct setting_def {
    const char *key;
    const char *label;
    int type;
    int min, max, step;
    const char *def;
};

static const struct setting_def desk_defs[] = {
    {"desk.show_icons", "Desktop icons", T_BOOL, 0, 0, 0, "on"},
    {"desk.icon_labels", "Icon labels", T_BOOL, 0, 0, 0, "on"},
    {"desk.show_clock", "Tray clock", T_BOOL, 0, 0, 0, "on"},
    {"server.cursor_enabled", "Mouse cursor", T_BOOL, 0, 0, 0, "on"},
    {"desk.taskbar_h", "Taskbar height", T_INT, 20, 96, 2, "32"},
    {"desk.icon_pitch", "Icon spacing", T_INT, 32, 160, 4, "76"},
    {"desk.background", "Desktop background", T_COLOR, 0, 0, 0, "#008080"},
    {"desk.taskbar_bg", "Taskbar color", T_COLOR, 0, 0, 0, "#C0C0C0"},
    {"window.title_active_left", "Active title left", T_COLOR, 0, 0, 0, "#000080"},
    {"window.title_active_right", "Active title right", T_COLOR, 0, 0, 0, "#1084D0"},
    {"window.title_inactive", "Inactive title", T_COLOR, 0, 0, 0, "#808080"},
    {"desk.start_label", "Start button text", T_TEXT, 0, 0, 0, "Start"},
    {"desk.menu_title", "Start menu title", T_TEXT, 0, 0, 0, "Vitamin OS 26"},
};

static const struct setting_def term_defs[] = {
    {"window.width", "Terminal window width", T_INT, 240, 1280, 20, "760"},
    {"window.height", "Terminal window height", T_INT, 160, 800, 20, "540"},
    {"scrollback.lines", "Scrollback lines", T_INT, 64, 4096, 256, "4096"},
    {"scrollback.wheel_lines", "Wheel scroll lines", T_INT, 1, 50, 1, "3"},
};

static const struct setting_def sound_defs[] = {
    {"audio.enabled", "Sound enabled", T_BOOL, 0, 0, 0, "on"},
    {"audio.volume", "Volume (0..100)", T_INT, 0, 100, 5, "65"},
    {"audio.muted", "Muted", T_BOOL, 0, 0, 0, "off"},
    {"audio.startup_sound", "Startup sound", T_BOOL, 0, 0, 0, "on"},
    {"audio.startup_builtin", "Builtin jingle fallback", T_BOOL, 0, 0, 0, "on"},
    {"audio.startup_file", "Startup WAV file", T_TEXT, 0, 0, 0, "startup.wav"},
};

static const struct setting_def system_defs[] = {
    {"hostname", "Hostname", T_TEXT, 0, 0, 0, "VitaminOS26"},
    {"keyboard.layout", "Keyboard layout", T_TEXT, 0, 0, 0, "us"},
    {"keyboard.layout_switch", "Layout switch hotkey", T_BOOL, 0, 0, 0, "on"},
    {"keyboard.desk_switch", "Desktop switch hotkey", T_BOOL, 0, 0, 0, "on"},
    {"desk.count", "Virtual desktops", T_INT, 1, 4, 1, "4"},
    {"shell.show_desk", "Prompt: desktop", T_BOOL, 0, 0, 0, "on"},
    {"shell.show_user", "Prompt: user", T_BOOL, 0, 0, 0, "on"},
    {"shell.show_host", "Prompt: hostname", T_BOOL, 0, 0, 0, "off"},
    {"shell.show_path", "Prompt: path", T_BOOL, 0, 0, 0, "on"},
    {"shell.show_layout", "Prompt: layout", T_BOOL, 0, 0, 0, "on"},
    {"shell.show_symbol", "Prompt: symbol", T_BOOL, 0, 0, 0, "on"},
    {"fs.sync_on_command", "Sync disk after command", T_BOOL, 0, 0, 0, "on"},
};

static const char *sec_names[4] = {"Desktop", "Sound", "System", "Terminal"};

static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;
static int focused;
static int section;
static int selected;
static int scroll_top;
static int editing;
static char edit_buf[160];
static int edit_len;
static int editing_sec;
static int editing_idx;
static char cfg_buf[CFG_MAX];
static char cfg_out[CFG_MAX];
static char status_msg[160];
static char user_name[40];
static int is_root_user;

static int pass_prompt;
static char pass_buf[64];
static int pass_len;
static int pending_sec, pending_idx;
static char pending_val[160];

static unsigned int last_mouse_seq;
static unsigned int prev_buttons;
static int shift_down, e0_state;

static int last_w = -1, last_h = -1;

/* Размеры, пересчитываемые под текущее окно. */
static int cw, ch;
static int sidebar_w, header_h, row_h, footer_h, list_y;
static int content_x, content_w;
static int reload_x, reload_y, reload_w, reload_h;
static int close_x, close_y, close_w, close_h;

static int s_len(const char *s) {
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static int s_eq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void s_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int parse_int(const char *s, int fallback) {
    int v = 0, any = 0, neg = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') {
        any = 1;
        v = v * 10 + (*s - '0');
        if (v > 1000000)
            v = 1000000;
        s++;
    }
    if (!any)
        return fallback;
    return neg ? -v : v;
}

static int parse_bool(const char *s, int fallback) {
    if (s_eq(s, "on") || s_eq(s, "yes") || s_eq(s, "true") || s_eq(s, "1"))
        return 1;
    if (s_eq(s, "off") || s_eq(s, "no") || s_eq(s, "false") || s_eq(s, "0"))
        return 0;
    return fallback;
}

static void int_to_str(char *out, int v) {
    char tmp[16];
    int n = 0, k = 0;
    if (v < 0) {
        out[k++] = '-';
        v = -v;
    }
    if (v == 0)
        tmp[n++] = '0';
    while (v > 0) {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n > 0)
        out[k++] = tmp[--n];
    out[k] = 0;
}

static void section_defs(int sec, const struct setting_def **defs, int *count) {
    if (sec == 0) {
        *defs = desk_defs;
        *count = (int)(sizeof(desk_defs) / sizeof(desk_defs[0]));
    } else if (sec == 1) {
        *defs = sound_defs;
        *count = (int)(sizeof(sound_defs) / sizeof(sound_defs[0]));
    } else if (sec == 2) {
        *defs = system_defs;
        *count = (int)(sizeof(system_defs) / sizeof(system_defs[0]));
    } else {
        *defs = term_defs;
        *count = (int)(sizeof(term_defs) / sizeof(term_defs[0]));
    }
}

/* ─── Пути и файлы конфигов ─────────────────────────────────────────────── */

static void home_path(char *out, int cap, const char *file) {
    s_copy(out, cap, "/home/");
    {
        int l = s_len(out);
        s_copy(out + l, cap - l, user_name);
        l = s_len(out);
        if (l < cap - 1) {
            out[l++] = '/';
            out[l] = 0;
            s_copy(out + l, cap - l, file);
        }
    }
}

static void section_path(int sec, char *out, int cap) {
    if (sec == 0) {
        if (is_root_user)
            s_copy(out, cap, "/etc/gfx.conf");
        else
            home_path(out, cap, "gfx.conf");
    } else if (sec == 1) {
        if (is_root_user)
            s_copy(out, cap, "/etc/audio.conf");
        else
            home_path(out, cap, "audio.conf");
    } else if (sec == 2) {
        s_copy(out, cap, "/etc/vita.conf");
    } else {
        if (is_root_user)
            s_copy(out, cap, "/root/term.conf");
        else
            home_path(out, cap, "term.conf");
    }
}

static void section_fallback(int sec, char *out, int cap) {
    if (sec == 0)
        s_copy(out, cap, "/etc/gfx.conf");
    else if (sec == 1)
        s_copy(out, cap, "/etc/audio.conf");
    else
        out[0] = 0;
}

static int read_text_file(const char *path, char *buf, int cap) {
    int fd = (int)abi_open(path, O_RDONLY);
    long n;
    if (fd < 0)
        return -1;
    n = abi_read(fd, buf, (unsigned long)(cap - 1));
    abi_close(fd);
    if (n < 0)
        return -1;
    if (n >= cap)
        n = cap - 1;
    buf[n] = 0;
    return (int)n;
}

static int write_text_file(const char *path, const char *buf, int len) {
    int fd = (int)abi_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    long w;
    if (fd < 0)
        return fd;
    w = abi_write(fd, buf, (unsigned long)len);
    abi_close(fd);
    return (w == len) ? 0 : -1;
}

/* ─── Разбор и правка `ключ = значение` с сохранением остального файла ──── */

static int line_key_matches(const char *line, int len, const char *key) {
    int i = 0, end = len;
    int ke, klen;
    while (i < end && (line[i] == ' ' || line[i] == '\t'))
        i++;
    if (i >= end || line[i] == '#' || line[i] == ';')
        return 0;
    ke = i;
    while (ke < end && line[ke] != '=')
        ke++;
    if (ke >= end)
        return 0;
    while (ke > i && (line[ke - 1] == ' ' || line[ke - 1] == '\t' ||
                      line[ke - 1] == '\r'))
        ke--;
    klen = ke - i;
    {
        int kl = s_len(key);
        if (klen != kl)
            return 0;
        for (int k = 0; k < klen; k++)
            if (line[i + k] != key[k])
                return 0;
    }
    return 1;
}

static int cfg_get(const char *text, const char *key, char *out, int cap) {
    const char *p = text;
    int found = 0;
    while (p && *p) {
        const char *e = p;
        while (*e && *e != '\n')
            e++;
        if (line_key_matches(p, (int)(e - p), key)) {
            int i = 0, end = (int)(e - p);
            while (i < end && p[i] != '=')
                i++;
            if (i < end)
                i++;
            while (i < end && (p[i] == ' ' || p[i] == '\t'))
                i++;
            while (end > i && (p[end - 1] == ' ' || p[end - 1] == '\t' ||
                               p[end - 1] == '\r'))
                end--;
            {
                int n = end - i;
                if (n >= cap)
                    n = cap - 1;
                for (int k = 0; k < n; k++)
                    out[k] = p[i + k];
                out[n] = 0;
                found = 1;
            }
        }
        if (*e == '\n')
            p = e + 1;
        else
            p = e;
    }
    return found;
}

static int cfg_append(char *dst, int *n, int cap, const char *s) {
    while (s && *s) {
        if (*n >= cap - 1)
            return 0;
        dst[(*n)++] = *s++;
    }
    dst[*n] = 0;
    return 1;
}

static int cfg_set_key(char *text, int cap, const char *key, const char *value) {
    int n = 0, replaced = 0;
    const char *p = text;
    cfg_out[0] = 0;
    while (p && *p) {
        const char *e = p;
        int len;
        while (*e && *e != '\n')
            e++;
        len = (int)(e - p);
        if (line_key_matches(p, len, key)) {
            if (!cfg_append(cfg_out, &n, cap, key) ||
                !cfg_append(cfg_out, &n, cap, " = ") ||
                !cfg_append(cfg_out, &n, cap, value) ||
                !cfg_append(cfg_out, &n, cap, "\n"))
                return 0;
            replaced = 1;
        } else {
            for (int k = 0; k < len; k++) {
                if (n >= cap - 1)
                    return 0;
                cfg_out[n++] = p[k];
            }
            cfg_out[n] = 0;
            if (*e == '\n') {
                if (n >= cap - 1)
                    return 0;
                cfg_out[n++] = '\n';
                cfg_out[n] = 0;
            }
        }
        if (*e == '\n')
            p = e + 1;
        else
            break;
    }
    if (!replaced) {
        if (n > 0 && cfg_out[n - 1] != '\n') {
            if (n >= cap - 1)
                return 0;
            cfg_out[n++] = '\n';
            cfg_out[n] = 0;
        }
        if (!cfg_append(cfg_out, &n, cap, key) ||
            !cfg_append(cfg_out, &n, cap, " = ") ||
            !cfg_append(cfg_out, &n, cap, value) ||
            !cfg_append(cfg_out, &n, cap, "\n"))
            return 0;
    }
    if (n >= cap)
        return 0;
    for (int k = 0; k <= n; k++)
        text[k] = cfg_out[k];
    return 1;
}

/* ─── Загрузка/применение ───────────────────────────────────────────────── */

static void compute_layout(void) {
    cw = (int)win->w;
    ch = (int)win->h - WIN_TITLE_H;
    if (cw > surf.w) cw = surf.w;
    if (ch > surf.h) ch = surf.h;
    if (cw < 200) cw = 200;
    if (ch < 120) ch = 120;
    sidebar_w = (cw >= 560) ? 188 : 132;
    header_h = 38;
    row_h = 28;
    footer_h = 42;
    list_y = header_h + 6;
    content_x = sidebar_w + 8;
    content_w = cw - content_x - 8;
    reload_w = 86;
    reload_h = 24;
    close_w = 70;
    close_h = 24;
    close_x = cw - close_w - 8;
    reload_x = close_x - reload_w - 6;
    reload_y = ch - close_h - 9;
    close_y = reload_y;
}

static void load_section(int sec) {
    char path[160], fallback[160];
    int n;
    section = sec;
    selected = 0;
    scroll_top = 0;
    editing = 0;
    section_path(sec, path, sizeof(path));
    section_fallback(sec, fallback, sizeof(fallback));
    n = read_text_file(path, cfg_buf, sizeof(cfg_buf));
    if (n <= 0 && fallback[0])
        n = read_text_file(fallback, cfg_buf, sizeof(cfg_buf));
    if (n <= 0) {
        cfg_buf[0] = 0;
        s_copy(status_msg, sizeof(status_msg), "Cannot read config");
    } else {
        status_msg[0] = 0;
    }
}

static int current_value(int sec, int idx, char *out, int cap) {
    const struct setting_def *defs;
    int count;
    section_defs(sec, &defs, &count);
    if (idx < 0 || idx >= count)
        return 0;
    if (!cfg_get(cfg_buf, defs[idx].key, out, cap)) {
        s_copy(out, cap, defs[idx].def);
    }
    return 1;
}

static int parse_color_hex(const char *s) {
    unsigned int v = 0;
    int any = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s == '#')
        s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    while (*s) {
        int h = -1;
        if (*s >= '0' && *s <= '9') h = *s - '0';
        else if (*s >= 'a' && *s <= 'f') h = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') h = *s - 'A' + 10;
        if (h < 0)
            break;
        v = (v << 4) | (unsigned int)h;
        any = 1;
        s++;
    }
    return any ? (int)(v & 0xFFFFFFu) : 0x808080;
}

static void redraw_all(void);

static void apply_setting(int sec, int idx, const char *value) {
    const struct setting_def *defs;
    int count;
    char path[160];
    int r;

    section_defs(sec, &defs, &count);
    if (idx < 0 || idx >= count)
        return;

    if (sec == 2 && abi_getuid() != 0) {
        pending_sec = sec;
        pending_idx = idx;
        s_copy(pending_val, sizeof(pending_val), value);
        pass_prompt = 1;
        pass_len = 0;
        pass_buf[0] = 0;
        s_copy(status_msg, sizeof(status_msg), "Root password required");
        redraw_all();
        return;
    }

    if (!cfg_set_key(cfg_buf, sizeof(cfg_buf), defs[idx].key, value)) {
        s_copy(status_msg, sizeof(status_msg), "Config file is too large");
        redraw_all();
        return;
    }
    section_path(sec, path, sizeof(path));
    r = write_text_file(path, cfg_buf, s_len(cfg_buf));
    if (r < 0) {
        if (r == -2)
            s_copy(status_msg, sizeof(status_msg), "Permission denied");
        else
            s_copy(status_msg, sizeof(status_msg), "Cannot write config");
        redraw_all();
        return;
    }
    if (sec == 0) {
        UI->cfg_reload = UI->cfg_reload + 1;
        s_copy(status_msg, sizeof(status_msg), "Applied live (desktop reloaded)");
    } else if (sec == 1) {
        s_copy(status_msg, sizeof(status_msg), "Applied (volume/mute live)");
    } else if (sec == 2) {
        char cfg_out[16];
        (void)abi_config("reload", cfg_out, sizeof cfg_out);
        s_copy(status_msg, sizeof(status_msg), "Applied live (some keys need reboot)");
    } else {
        UI->cfg_reload = UI->cfg_reload + 1;
        s_copy(status_msg, sizeof(status_msg), "Applied (new terminals)");
    }
    redraw_all();
}

static void toggle_bool(int sec, int idx) {
    const struct setting_def *defs;
    int count;
    char cur[64];
    int v;
    section_defs(sec, &defs, &count);
    if (idx < 0 || idx >= count)
        return;
    if (!current_value(sec, idx, cur, sizeof(cur)))
        return;
    v = parse_bool(cur, 0);
    apply_setting(sec, idx, v ? "off" : "on");
}

static void adjust_int(int sec, int idx, int dir) {
    const struct setting_def *defs;
    int count;
    char cur[64], out[32];
    int v;
    section_defs(sec, &defs, &count);
    if (idx < 0 || idx >= count)
        return;
    if (!current_value(sec, idx, cur, sizeof(cur)))
        return;
    v = parse_int(cur, parse_int(defs[idx].def, 0));
    v += dir * defs[idx].step;
    if (v < defs[idx].min) v = defs[idx].min;
    if (v > defs[idx].max) v = defs[idx].max;
    int_to_str(out, v);
    apply_setting(sec, idx, out);
}

static void start_edit(int sec, int idx) {
    const struct setting_def *defs;
    int count;
    section_defs(sec, &defs, &count);
    if (idx < 0 || idx >= count || defs[idx].type == T_BOOL)
        return;
    current_value(sec, idx, edit_buf, sizeof(edit_buf));
    edit_len = s_len(edit_buf);
    editing = 1;
    editing_sec = sec;
    editing_idx = idx;
    s_copy(status_msg, sizeof(status_msg), "Enter = apply, Esc = cancel");
    redraw_all();
}

static void commit_edit(void) {
    const struct setting_def *defs;
    int count;
    char val[160];
    section_defs(editing_sec, &defs, &count);
    if (editing_idx < 0 || editing_idx >= count) {
        editing = 0;
        return;
    }
    s_copy(val, sizeof(val), edit_buf);
    editing = 0;
    if (defs[editing_idx].type == T_INT) {
        int v = parse_int(val, -999999);
        char out[32];
        if (v == -999999) {
            s_copy(status_msg, sizeof(status_msg), "Not a number");
            redraw_all();
            return;
        }
        if (v < defs[editing_idx].min) v = defs[editing_idx].min;
        if (v > defs[editing_idx].max) v = defs[editing_idx].max;
        int_to_str(out, v);
        apply_setting(editing_sec, editing_idx, out);
        return;
    }
    if (defs[editing_idx].type == T_BOOL) {
        apply_setting(editing_sec, editing_idx,
                      parse_bool(val, 0) ? "on" : "off");
        return;
    }
    if (defs[editing_idx].type == T_COLOR) {
        if (val[0] == 0) {
            s_copy(status_msg, sizeof(status_msg), "Empty color");
            redraw_all();
            return;
        }
    }
    apply_setting(editing_sec, editing_idx, val);
}

static void submit_password(void) {
    pass_buf[pass_len] = 0;
    if (abi_auth(pass_buf) != 0) {
        pass_len = 0;
        pass_buf[0] = 0;
        s_copy(status_msg, sizeof(status_msg), "Wrong password");
        redraw_all();
        return;
    }
    pass_prompt = 0;
    for (int i = 0; i < pass_len; i++)
        pass_buf[i] = 0;
    pass_len = 0;
    apply_setting(pending_sec, pending_idx, pending_val);
}

/* ─── Отрисовка ─────────────────────────────────────────────────────────── */

static void draw_button(int x, int y, int w, int h, const char *label,
                        int pressed) {
    s_fill(&surf, x, y, w, h, C_BTN_FACE);
    if (pressed) {
        s_hline(&surf, x, y, w, C_BTN_SHADOW);
        s_vline(&surf, x, y, h, C_BTN_SHADOW);
        s_hline(&surf, x, y + h - 1, w, C_WHITE);
        s_vline(&surf, x + w - 1, y, h, C_WHITE);
    } else {
        s_hline(&surf, x, y, w, C_BTN_LIGHT);
        s_vline(&surf, x, y, h, C_BTN_LIGHT);
        s_hline(&surf, x, y + h - 1, w, C_BTN_DARK);
        s_vline(&surf, x + w - 1, y, h, C_BTN_DARK);
        s_hline(&surf, x + 1, y + 1, w - 2, C_WHITE);
        s_vline(&surf, x + 1, y + 1, h - 2, C_WHITE);
        s_hline(&surf, x + 1, y + h - 2, w - 2, C_BTN_SHADOW);
        s_vline(&surf, x + w - 2, y + 1, h - 2, C_BTN_SHADOW);
    }
    {
        int l = s_len(label);
        int tx = x + (w - l * 8) / 2 + (pressed ? 1 : 0);
        int ty = y + (h - 16) / 2 + (pressed ? 1 : 0);
        s_text(&surf, tx, ty, label, C_BTN_DARK, C_BTN_FACE);
    }
}

static void draw_checkbox(int x, int y, int on) {
    s_fill(&surf, x, y, 16, 16, C_WHITE);
    s_frame(&surf, x, y, 16, 16, C_BTN_DARK);
    s_frame(&surf, x + 1, y + 1, 14, 14, C_BTN_SHADOW);
    if (on) {
        int i;
        for (i = 0; i < 5; i++)
            s_fill(&surf, x + 3 + i, y + 8 + i, 2, 2, C_HILITE);
        for (i = 0; i < 6; i++)
            s_fill(&surf, x + 6 + i, y + 12 - i, 2, 2, C_HILITE);
    }
}

static void draw_section_item(int idx, int y, int selected_item) {
    int x = 8;
    int w = sidebar_w - 16;
    int h = 32;
    s_fill(&surf, x, y, w, h, selected_item ? C_HILITE : C_BTN_FACE);
    if (!selected_item) {
        s_hline(&surf, x, y + h - 1, w, C_BTN_SHADOW);
        s_hline(&surf, x, y, w, C_BTN_LIGHT);
    }
    s_text(&surf, x + 14, y + 8, sec_names[idx],
           selected_item ? C_HILITE_TEXT : C_BTN_DARK,
           selected_item ? C_HILITE : C_BTN_FACE);
}

static void draw_password_modal(void) {
    int bw = 400, bh = 176;
    int bx = (cw - bw) / 2;
    int by = (ch - bh) / 2;
    int i;
    s_fill(&surf, bx + 4, by + 4, bw, bh, C_BLACK);
    s_fill(&surf, bx, by, bw, bh, C_BTN_FACE);
    s_frame(&surf, bx, by, bw, bh, C_BTN_DARK);
    s_fill(&surf, bx + 2, by + 2, bw - 4, 22, C_HILITE);
    s_text(&surf, bx + 8, by + 5, "Root password required", C_HILITE_TEXT, C_HILITE);
    s_text(&surf, bx + 12, by + 38, "Enter root password to change /etc/vita.conf", C_BTN_DARK, C_BTN_FACE);
    s_fill(&surf, bx + 12, by + 66, bw - 24, 24, C_WHITE);
    s_frame(&surf, bx + 12, by + 66, bw - 24, 24, C_BTN_DARK);
    for (i = 0; i < pass_len && i < 40; i++)
        s_text(&surf, bx + 18 + i * 8, by + 70, "*", C_BLACK, C_WHITE);
    if (pass_len < 40)
        s_fill(&surf, bx + 18 + pass_len * 8, by + 70, 2, 16, C_HILITE);
    s_text(&surf, bx + 12, by + 110, "Enter = continue    Esc = cancel", C_BTN_SHADOW, C_BTN_FACE);
}

static void redraw_all(void) {
    const struct setting_def *defs;
    int count, i;
    int max_rows;

    if (!win || win->magic != WIN_MAGIC || !surf.px)
        return;
    compute_layout();
    section_defs(section, &defs, &count);

    max_rows = (ch - footer_h - list_y) / row_h;
    if (max_rows < 1)
        max_rows = 1;
    if (selected < scroll_top)
        scroll_top = selected;
    if (selected >= scroll_top + max_rows)
        scroll_top = selected - max_rows + 1;
    if (scroll_top < 0)
        scroll_top = 0;

    s_fill(&surf, 0, 0, cw, ch, C_BTN_FACE);

    /* Боковая панель. */
    s_fill(&surf, 0, 0, sidebar_w, ch, C_BTN_FACE);
    s_vline(&surf, sidebar_w - 1, 0, ch, C_BTN_SHADOW);
    s_text(&surf, 12, 10, "Settings", C_HILITE, C_BTN_FACE);
    for (i = 0; i < 4; i++) {
        int y = header_h + 8 + i * 38;
        if (y + 32 > ch - footer_h)
            break;
        draw_section_item(i, y, i == section);
    }

    /* Заголовок правой панели. */
    s_text(&surf, content_x, 10, sec_names[section], C_BLACK, C_BTN_FACE);
    {
        char path[160];
        section_path(section, path, sizeof(path));
        s_text(&surf, content_x + 8 * (s_len(sec_names[section]) + 2),
               10, path, C_BTN_SHADOW, C_BTN_FACE);
    }
    s_hline(&surf, sidebar_w, header_h - 1, cw - sidebar_w, C_BTN_SHADOW);
    s_hline(&surf, sidebar_w, header_h, cw - sidebar_w, C_WHITE);

    /* Список настроек. */
    for (i = scroll_top; i < count && i < scroll_top + max_rows; i++) {
        int y = list_y + (i - scroll_top) * row_h;
        int row_sel = (i == selected);
        int row_x = content_x;
        int row_w = content_w;
        int value_x = row_x + row_w - 228;
        int value_w = 220;
        char val[160];
        char label[96];
        unsigned int fg;

        if (value_x < row_x + 150) {
            value_x = row_x + 150;
            value_w = row_x + row_w - value_x;
            if (value_w < 80)
                value_w = 80;
        }
        current_value(section, i, val, sizeof(val));
        s_copy(label, sizeof(label), defs[i].label);
        fg = row_sel ? C_HILITE_TEXT : C_BTN_DARK;
        s_fill(&surf, row_x, y, row_w, row_h - 2,
               row_sel ? C_HILITE : C_BTN_FACE);
        if (!row_sel)
            s_hline(&surf, row_x, y + row_h - 3, row_w, C_BTN_SHADOW);
        s_text(&surf, row_x + 8, y + 6, label, fg, row_sel ? C_HILITE : C_BTN_FACE);

        if (defs[i].type == T_BOOL) {
            int on = parse_bool(val, 0);
            draw_checkbox(value_x, y + 5, on);
            s_text(&surf, value_x + 24, y + 6, on ? "On" : "Off", fg, row_sel ? C_HILITE : C_BTN_FACE);
        } else if (defs[i].type == T_INT) {
            int bx = value_x;
            int bw = 22;
            int mid_x = bx + bw + 4;
            int mid_w = value_w - 2 * (bw + 4);
            if (mid_w < 48)
                mid_w = 48;
            draw_button(bx, y + 3, bw, row_h - 8, "-", 0);
            s_fill(&surf, mid_x, y + 4, mid_w, row_h - 10, C_WHITE);
            s_frame(&surf, mid_x, y + 4, mid_w, row_h - 10, C_BTN_SHADOW);
            {
                int vl = s_len(val);
                int tx = mid_x + (mid_w - vl * 8) / 2;
                if (tx < mid_x + 2) tx = mid_x + 2;
                s_text(&surf, tx, y + 6, val, C_BLACK, C_WHITE);
            }
            draw_button(mid_x + mid_w + 4, y + 3, bw, row_h - 8, "+", 0);
        } else {
            if (defs[i].type == T_COLOR) {
                int col = parse_color_hex(val);
                s_fill(&surf, value_x, y + 5, 18, 18, (unsigned int)col);
                s_frame(&surf, value_x, y + 5, 18, 18, C_BTN_DARK);
            }
            {
                int tx = value_x + (defs[i].type == T_COLOR ? 24 : 0);
                int box_x = tx;
                int box_w = row_x + row_w - 6 - box_x;
                s_fill(&surf, box_x, y + 4, box_w, row_h - 10, C_WHITE);
                s_frame(&surf, box_x, y + 4, box_w, row_h - 10, C_BTN_SHADOW);
                if (editing && editing_sec == section && editing_idx == i) {
                    int el = edit_len;
                    if (el > box_w / 8 - 2)
                        el = box_w / 8 - 2;
                    if (el < 0) el = 0;
                    s_text(&surf, box_x + 4, y + 6, edit_buf, C_BLACK, C_WHITE);
                    s_fill(&surf, box_x + 4 + el * 8, y + 6, 2, 16, C_HILITE);
                } else {
                    int vl = s_len(val);
                    if (vl > box_w / 8 - 1)
                        vl = box_w / 8 - 1;
                    if (vl < 0) vl = 0;
                    {
                        char tmp[64];
                        int n = vl < (int)sizeof(tmp) - 1 ? vl : (int)sizeof(tmp) - 1;
                        for (int k = 0; k < n; k++)
                            tmp[k] = val[k];
                        tmp[n] = 0;
                        s_text(&surf, box_x + 4, y + 6, tmp, C_BLACK, C_WHITE);
                    }
                }
            }
        }
    }

    /* Нижняя строка состояния и кнопки. */
    s_hline(&surf, sidebar_w, ch - footer_h, cw - sidebar_w, C_BTN_SHADOW);
    s_hline(&surf, sidebar_w, ch - footer_h + 1, cw - sidebar_w, C_WHITE);
    if (status_msg[0])
        s_text(&surf, content_x, ch - 28, status_msg, C_BTN_DARK, C_BTN_FACE);
    draw_button(reload_x, reload_y, reload_w, reload_h, "Reload", 0);
    draw_button(close_x, close_y, close_w, close_h, "Close", 0);

    if (pass_prompt)
        draw_password_modal();

    win->dmg_x = 0;
    win->dmg_y = 0;
    win->dmg_w = 0;
    win->dmg_h = 0;
    win->dirty++;
}

/* ─── Ввод ──────────────────────────────────────────────────────────────── */

static void on_mouse_click(int x, int y) {
    int i;
    const struct setting_def *defs;
    int count;

    if (pass_prompt)
        return;
    if (x < sidebar_w) {
        for (i = 0; i < 4; i++) {
            int iy = header_h + 8 + i * 38;
            if (x >= 8 && x < sidebar_w - 8 && y >= iy && y < iy + 32) {
                if (section != i) {
                    load_section(i);
                    redraw_all();
                }
                return;
            }
        }
        return;
    }
    if (x >= reload_x && x < reload_x + reload_w &&
        y >= reload_y && y < reload_y + reload_h) {
        load_section(section);
        s_copy(status_msg, sizeof(status_msg), "Reloaded");
        redraw_all();
        return;
    }
    if (x >= close_x && x < close_x + close_w &&
        y >= close_y && y < close_y + close_h) {
        win->close_req = 1;
        win->dirty++;
        return;
    }
    section_defs(section, &defs, &count);
    if (y < list_y)
        return;
    i = scroll_top + (y - list_y) / row_h;
    if (i < 0 || i >= count)
        return;
    {
        int row_y = list_y + (i - scroll_top) * row_h;
        int row_x = content_x;
        int row_w = content_w;
        int value_x = row_x + row_w - 228;
        int value_w = 220;
        int bx = value_x;
        int bw = 22;
        int mid_x, mid_w;
        if (value_x < row_x + 150) {
            value_x = row_x + 150;
            value_w = row_x + row_w - value_x;
            if (value_w < 80) value_w = 80;
            bx = value_x;
        }
        mid_x = bx + bw + 4;
        mid_w = value_w - 2 * (bw + 4);
        if (mid_w < 48) mid_w = 48;
        if (y < row_y || y >= row_y + row_h - 2)
            return;
        if (selected != i) {
            selected = i;
            redraw_all();
        }
        if (x < value_x)
            return;
        if (defs[i].type == T_BOOL) {
            toggle_bool(section, i);
        } else if (defs[i].type == T_INT) {
            if (x < bx + bw) {
                adjust_int(section, i, -1);
            } else if (x >= mid_x + mid_w + 4 &&
                       x < mid_x + mid_w + 4 + bw) {
                adjust_int(section, i, 1);
            } else {
                start_edit(section, i);
            }
        } else {
            start_edit(section, i);
        }
    }
}

static void poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    if (m->magic != MOUSE_MAGIC)
        return;
    if (m->seq == last_mouse_seq)
        return;
    last_mouse_seq = m->seq;
    {
        unsigned int b = m->buttons;
        if ((b & MOUSE_LEFT) && !(prev_buttons & MOUSE_LEFT)) {
            if (win && win->magic == WIN_MAGIC && !win->close_req) {
                int lx = m->x - win->x;
                int ly = m->y - (win->y + WIN_TITLE_H);
                if (lx >= 0 && lx < cw && ly >= 0 && ly < ch)
                    on_mouse_click(lx, ly);
            }
        }
        prev_buttons = b;
    }
}

static void switch_section(int dir) {
    int s = section + dir;
    if (s < 0) s = 3;
    if (s > 3) s = 0;
    load_section(s);
    redraw_all();
}

static void handle_key(unsigned int sc, int e0) {
    unsigned int base = sc & 0x7Fu;
    int release = (sc & 0x80u) != 0;

    if (release) {
        if (base == 0x2A || base == 0x36) shift_down = 0;
        e0_state = 0;
        return;
    }
    if (sc == 0xE0) {
        e0_state = 1;
        return;
    }
    if (base == 0x2A || base == 0x36) {
        shift_down = 1;
        e0_state = 0;
        return;
    }
    if (base == 0x1D || base == 0x38) {
        e0_state = 0;
        return;
    }
    if (e0_state) {
        e0_state = 0;
        if (pass_prompt)
            return;
        if (editing) {
            if (base == 0x1C) { commit_edit(); return; }
            if (base == 0x01) {
                editing = 0;
                s_copy(status_msg, sizeof(status_msg), "Cancelled");
                redraw_all();
                return;
            }
            return;
        }
        if (base == 0x48) { /* up */
            if (selected > 0) { selected--; redraw_all(); }
            return;
        }
        if (base == 0x50) { /* down */
            const struct setting_def *defs;
            int count;
            section_defs(section, &defs, &count);
            if (selected + 1 < count) { selected++; redraw_all(); }
            return;
        }
        if (base == 0x4B) { /* left */
            const struct setting_def *defs;
            int count;
            section_defs(section, &defs, &count);
            if (selected < count && defs[selected].type == T_INT)
                adjust_int(section, selected, -1);
            return;
        }
        if (base == 0x4D) { /* right */
            const struct setting_def *defs;
            int count;
            section_defs(section, &defs, &count);
            if (selected < count && defs[selected].type == T_INT)
                adjust_int(section, selected, 1);
            return;
        }
        return;
    }

    if (pass_prompt) {
        if (base == 0x01) {
            pass_prompt = 0;
            for (int i = 0; i < pass_len; i++) pass_buf[i] = 0;
            pass_len = 0;
            s_copy(status_msg, sizeof(status_msg), "Cancelled");
            redraw_all();
            return;
        }
        if (base == 0x1C) {
            submit_password();
            return;
        }
        if (base == 0x0E) {
            if (pass_len > 0) pass_len--;
            pass_buf[pass_len] = 0;
            redraw_all();
            return;
        }
        {
            unsigned int c = abi_kbtranslate_shift(base, shift_down);
            if (c >= 0x20 && c < 0x7F && pass_len < (int)sizeof(pass_buf) - 1) {
                pass_buf[pass_len++] = (char)c;
                pass_buf[pass_len] = 0;
                redraw_all();
            }
        }
        return;
    }

    if (editing) {
        if (base == 0x01) {
            editing = 0;
            s_copy(status_msg, sizeof(status_msg), "Cancelled");
            redraw_all();
            return;
        }
        if (base == 0x1C) {
            commit_edit();
            return;
        }
        if (base == 0x0E) {
            if (edit_len > 0) {
                edit_len--;
                edit_buf[edit_len] = 0;
                redraw_all();
            }
            return;
        }
        {
            unsigned int c = abi_kbtranslate_shift(base, shift_down);
            if (c >= 0x20 && c < 0x7F && edit_len < (int)sizeof(edit_buf) - 1) {
                edit_buf[edit_len++] = (char)c;
                edit_buf[edit_len] = 0;
                redraw_all();
            }
        }
        return;
    }

    if (base == 0x0F) { /* Tab */
        switch_section(shift_down ? -1 : 1);
        return;
    }
    if (base == 0x48) { /* up */
        if (selected > 0) { selected--; redraw_all(); }
        return;
    }
    if (base == 0x50) { /* down */
        const struct setting_def *defs;
        int count;
        section_defs(section, &defs, &count);
        if (selected + 1 < count) { selected++; redraw_all(); }
        return;
    }
    if (base == 0x4B) { /* left */
        const struct setting_def *defs;
        int count;
        section_defs(section, &defs, &count);
        if (selected < count && defs[selected].type == T_INT)
            adjust_int(section, selected, -1);
        return;
    }
    if (base == 0x4D) { /* right */
        const struct setting_def *defs;
        int count;
        section_defs(section, &defs, &count);
        if (selected < count && defs[selected].type == T_INT)
            adjust_int(section, selected, 1);
        return;
    }
    if (base == 0x1C || base == 0x39) { /* Enter / Space */
        const struct setting_def *defs;
        int count;
        section_defs(section, &defs, &count);
        if (selected < count) {
            if (defs[selected].type == T_BOOL)
                toggle_bool(section, selected);
            else
                start_edit(section, selected);
        }
        return;
    }
    if (base == 0x01) { /* Esc */
        if (status_msg[0]) {
            status_msg[0] = 0;
            redraw_all();
        }
        return;
    }
}

static void poll_keyboard(void) {
    while (abi_kbhit()) {
        unsigned int sc = (unsigned int)abi_kbread();
        handle_key(sc, 0);
        if (win->close_req || win->magic != WIN_MAGIC)
            return;
    }
}

/* ─── Точка входа ──────────────────────────────────────────────────────── */

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int i;
    (void)vga_offset;

    slot_id = 0;
    if (argc > 1 && argv[1] && argv[1][0] >= '0' && argv[1][0] <= '9')
        slot_id = (unsigned int)(argv[1][0] - '0');

    if (gfx_begin() != 0)
        return;
    win = 0;
    for (;;) {
        for (i = 0; i < MAX_WIN; i++) {
            if (WINS[i].magic == WIN_MAGIC && WINS[i].state != WIN_FREE &&
                WINS[i].slot == slot_id) {
                win = &WINS[i];
                break;
            }
        }
        if (win)
            break;
        abi_sleep(abi_ticks() + 1);
    }
    surf = gfx_surface_for(slot_id);
    if (!surf.px)
        return;
    win->pid = (unsigned int)abi_getpid();

    user_name[0] = 0;
    if (abi_whoami(user_name, sizeof(user_name)) <= 0 || !user_name[0])
        s_copy(user_name, sizeof(user_name), "root");
    user_name[sizeof(user_name) - 1] = 0;
    is_root_user = s_eq(user_name, "root");

    compute_layout();
    load_section(0);
    redraw_all();

    focused = (win->flags & WIN_FOCUSED) != 0;
    last_mouse_seq = MOUSE->seq;
    prev_buttons = MOUSE->buttons;
    last_w = (int)win->w;
    last_h = (int)win->h;

    for (;;) {
        int now_focused;
        if (win->close_req || win->magic != WIN_MAGIC)
            break;
        if ((int)win->w != last_w || (int)win->h != last_h) {
            last_w = (int)win->w;
            last_h = (int)win->h;
            redraw_all();
        }
        now_focused = (win->flags & WIN_FOCUSED) != 0;
        if (now_focused != focused) {
            focused = now_focused;
            shift_down = 0;
            e0_state = 0;
            if (!editing && !pass_prompt)
                redraw_all();
        }
        if (focused) {
            poll_keyboard();
            if (win->close_req || win->magic != WIN_MAGIC)
                break;
            poll_mouse();
        }
        if (!focused)
            abi_sleep(abi_ticks() + 1);
        else if (!abi_kbhit())
            abi_sleep(abi_ticks() + 1);
    }
    win->close_req = 1;
    win->dirty++;
}
