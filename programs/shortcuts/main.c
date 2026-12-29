/* programs/shortcuts/main.c — графический менеджер ярлыков рабочего стола.
 *
 * Ярлык — текстовый файл ~/Desktop/*.shortcut:
 *   title = DOOM
 *   target = /bin/doom
 *   args = /home/user/doom1.wad
 *
 * Программа позволяет создать/изменить/удалить ярлык, выбрать графическое
 * приложение из реестра DESK_APPS и проверить, что цель действительно
 * является графическим приложением. После сохранения рабочий стол
 * перерисовывается сразу (UI->desktop_reload).
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/desktop.h"

#define MAX_SHOTS 32
#define EDIT_MAX 150

static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;
static int focused;
static int cw, ch;
static int left_w, content_x, content_w;

static struct desk_item sc_items[MAX_SHOTS];
static int sc_count;
static int selected = -1;
static int scroll_top;
static char editing_name[80];

static char field[3][EDIT_MAX + 1];
static int focus_field = 0;
static char status_msg[180];

static int new_x, new_y, new_w, new_h;
static int save_x, save_y, save_w, save_h;
static int del_x, del_y, del_w, del_h;
static int close_x, close_y, close_w, close_h;

static unsigned int last_mouse_seq, prev_buttons;
static int shift_down, e0_state;
static int last_w = -1, last_h = -1;

static int slen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int seq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void scopy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0) return;
    while (src && src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static char *trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s;
    while (*e) e++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        e--;
    *e = 0;
    return s;
}

static void compute_layout(void) {
    cw = (int)win->w;
    ch = (int)win->h - WIN_TITLE_H;
    if (cw > surf.w) cw = surf.w;
    if (ch > surf.h) ch = surf.h;
    if (cw < 200) cw = 200;
    if (ch < 120) ch = 120;
    left_w = (cw >= 520) ? 220 : 150;
    content_x = left_w + 10;
    content_w = cw - content_x - 10;
    save_w = 70; new_w = 70; del_w = 70; close_w = 70;
    new_h = save_h = del_h = close_h = 24;
    new_x = 10;
    new_y = ch - 32;
    save_x = content_x;
    save_y = ch - 32;
    del_x = save_x + save_w + 6;
    del_y = save_y;
    close_x = cw - close_w - 10;
    close_y = save_y;
}

static void refresh_list(void) {
    struct desk_item all[DESK_MAX_ITEMS];
    int n, i, c = 0;
    n = desktop_scan(all, DESK_MAX_ITEMS, 0, 0);
    for (i = 0; i < n && c < MAX_SHOTS; i++) {
        if (all[i].kind == DESK_ITEM_SHORTCUT)
            desktop_item_copy(&sc_items[c++], &all[i]);
    }
    sc_count = c;
    if (selected >= sc_count)
        selected = sc_count - 1;
    if (selected < -1)
        selected = -1;
}

static void load_fields_from_item(int idx) {
    if (idx < 0 || idx >= sc_count) return;
    scopy(editing_name, sizeof(editing_name), sc_items[idx].name);
    scopy(field[0], sizeof(field[0]), sc_items[idx].title);
    scopy(field[1], sizeof(field[1]), sc_items[idx].target);
    scopy(field[2], sizeof(field[2]), sc_items[idx].args);
    selected = idx;
    focus_field = 0;
}

static void clear_fields(void) {
    editing_name[0] = 0;
    field[0][0] = field[1][0] = field[2][0] = 0;
    selected = -1;
    focus_field = 0;
}

static int file_exists(const char *path) {
    int fd = (int)abi_open(path, O_RDONLY);
    if (fd < 0) return 0;
    abi_close(fd);
    return 1;
}

static void sanitize_name(const char *title, char *out, int cap) {
    int n = 0, i = 0;
    while (title && title[i] && n < cap - 12) {
        char c = title[i++];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out[n++] = c;
        } else if (c == ' ' || c == '.') {
            out[n++] = '_';
        }
        if (n > 0 && out[n - 1] == '_' && (n == 1 || out[n - 2] == '_'))
            n--;
    }
    while (n > 0 && out[n - 1] == '_') n--;
    if (n == 0) {
        const char *d = "shortcut";
        while (*d && n < cap - 12) out[n++] = *d++;
    }
    out[n] = 0;
}

static void do_save(void) {
    char dir[160], name[80], path[280], title[EDIT_MAX + 1];
    char target[EDIT_MAX + 1], args[EDIT_MAX + 1];
    int app, fd, attempt;
    char *t, *g, *a;

    scopy(title, sizeof(title), field[0]);
    scopy(target, sizeof(target), field[1]);
    scopy(args, sizeof(args), field[2]);
    t = trim(title);
    g = trim(target);
    a = trim(args);
    if (!g[0]) {
        scopy(status_msg, sizeof(status_msg), "Target is required");
        return;
    }
    app = desktop_target_app(g);
    if (app < 0) {
        scopy(status_msg, sizeof(status_msg),
              "Not a graphical application: cannot be placed on Desktop");
        return;
    }
    if (!t[0])
        scopy(t, EDIT_MAX + 1, desk_apps[app].name);
    if (!desktop_dir_for_user(dir, sizeof(dir))) {
        scopy(status_msg, sizeof(status_msg), "Cannot locate Desktop folder");
        return;
    }
    if (!file_exists(dir))
        (void)abi_fs(FS_OP_MKDIR, dir, 0, 0);
    if (editing_name[0]) {
        scopy(name, sizeof(name), editing_name);
    } else {
        sanitize_name(t, name, sizeof(name));
        for (attempt = 1; attempt < 100; attempt++) {
            scopy(path, sizeof(path), dir);
            {
                int l = slen(path);
                path[l++] = '/';
                path[l] = 0;
                scopy(path + l, sizeof(path) - l, name);
                if (attempt > 1) {
                    char suf[16];
                    int k = 0, v = attempt;
                    char tmp[12];
                    int tn = 0;
                    suf[k++] = '-';
                    if (v >= 10) tmp[tn++] = (char)('0' + v / 10);
                    tmp[tn++] = (char)('0' + v % 10);
                    while (tn > 0) suf[k++] = tmp[--tn];
                    suf[k] = 0;
                    {
                        int ll = slen(path);
                        scopy(path + ll, sizeof(path) - ll, suf);
                    }
                }
                {
                    int ll = slen(path);
                    scopy(path + ll, sizeof(path) - ll, ".shortcut");
                }
            }
            if (!file_exists(path))
                break;
        }
        scopy(editing_name, sizeof(editing_name), name);
        {
            int l = slen(editing_name);
            scopy(editing_name + l, sizeof(editing_name) - l, ".shortcut");
        }
    }
    scopy(path, sizeof(path), dir);
    {
        int l = slen(path);
        path[l++] = '/';
        path[l] = 0;
        scopy(path + l, sizeof(path) - l, editing_name);
    }
    if (!desk_ends_with(editing_name, ".shortcut")) {
        int l = slen(path);
        scopy(path + l, sizeof(path) - l, ".shortcut");
        l = slen(editing_name);
        scopy(editing_name + l, sizeof(editing_name) - l, ".shortcut");
    }
    if (desktop_shortcut_write(path, t, g, a) != 0) {
        scopy(status_msg, sizeof(status_msg), "Cannot save shortcut");
        return;
    }
    UI->desktop_reload = UI->desktop_reload + 1;
    refresh_list();
    {
        int i;
        selected = -1;
        for (i = 0; i < sc_count; i++)
            if (seq(sc_items[i].name, editing_name)) { selected = i; break; }
    }
    scopy(status_msg, sizeof(status_msg), "Shortcut saved on Desktop");
}

static void do_delete(void) {
    char dir[160], path[280];
    if (!editing_name[0]) {
        scopy(status_msg, sizeof(status_msg), "Select a shortcut first");
        return;
    }
    if (!desktop_dir_for_user(dir, sizeof(dir))) return;
    scopy(path, sizeof(path), dir);
    {
        int l = slen(path);
        path[l++] = '/';
        path[l] = 0;
        scopy(path + l, sizeof(path) - l, editing_name);
    }
    if (abi_fs(FS_OP_RM, path, 0, 0) != 0) {
        scopy(status_msg, sizeof(status_msg), "Cannot delete shortcut");
        return;
    }
    UI->desktop_reload = UI->desktop_reload + 1;
    clear_fields();
    refresh_list();
    scopy(status_msg, sizeof(status_msg), "Shortcut deleted");
}

/* ─── Отрисовка ─────────────────────────────────────────────────────────── */

static void redraw_all(void);

static void draw_button(int x, int y, int w, int h, const char *label, int pressed) {
    int l = slen(label);
    int tx = x + (w - l * 8) / 2 + (pressed ? 1 : 0);
    int ty = y + (h - 16) / 2 + (pressed ? 1 : 0);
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
    s_text(&surf, tx, ty, label, C_BTN_DARK, C_BTN_FACE);
}

static void draw_field_box(int x, int y, int w, int h, const char *value, int active) {
    s_fill(&surf, x, y, w, h, C_WHITE);
    s_frame(&surf, x, y, w, h, active ? C_HILITE : C_BTN_SHADOW);
    {
        int vl = slen(value);
        int maxc = (w - 8) / 8;
        char tmp[EDIT_MAX + 1];
        if (vl > maxc) vl = maxc;
        if (vl < 0) vl = 0;
        for (int i = 0; i < vl; i++) tmp[i] = value[i];
        tmp[vl] = 0;
        s_text(&surf, x + 4, y + 4, tmp, C_BLACK, C_WHITE);
        if (active)
            s_fill(&surf, x + 4 + vl * 8, y + 4, 2, 16, C_HILITE);
    }
}

static void redraw_all(void) {
    int i;
    compute_layout();
    s_fill(&surf, 0, 0, cw, ch, C_BTN_FACE);

    /* Левая панель — список ярлыков. */
    s_fill(&surf, 0, 0, left_w, ch, C_BTN_FACE);
    s_vline(&surf, left_w - 1, 0, ch, C_BTN_SHADOW);
    s_text(&surf, 10, 10, "Desktop shortcuts", C_HILITE, C_BTN_FACE);
    s_hline(&surf, 0, 32, left_w - 1, C_BTN_SHADOW);
    {
        int max_rows = (ch - 34 - 40) / 26;
        if (max_rows < 1) max_rows = 1;
        if (selected >= 0) {
            if (selected < scroll_top) scroll_top = selected;
            if (selected >= scroll_top + max_rows)
                scroll_top = selected - max_rows + 1;
        }
        if (scroll_top < 0) scroll_top = 0;
        for (i = scroll_top; i < sc_count && i < scroll_top + max_rows; i++) {
            int y = 38 + (i - scroll_top) * 26;
            int sel = (i == selected);
            s_fill(&surf, 6, y, left_w - 13, 24, sel ? C_HILITE : C_BTN_FACE);
            if (!sel)
                s_hline(&surf, 6, y + 23, left_w - 13, C_BTN_SHADOW);
            s_text(&surf, 12, y + 4, sc_items[i].label, 
                   sel ? C_HILITE_TEXT : C_BTN_DARK,
                   sel ? C_HILITE : C_BTN_FACE);
        }
        if (sc_count == 0)
            s_text(&surf, 12, 42, "(no shortcuts)", C_BTN_SHADOW, C_BTN_FACE);
    }
    draw_button(new_x, new_y, new_w, new_h, "New", 0);

    /* Правая панель — форма. */
    s_text(&surf, content_x, 12, "Shortcut properties", C_BLACK, C_BTN_FACE);
    {
        static const char *labels[3] = {"Title:", "Target:", "Arguments:"};
        int y;
        for (i = 0; i < 3; i++) {
            y = 40 + i * 38;
            s_text(&surf, content_x, y + 4, labels[i], C_BTN_DARK, C_BTN_FACE);
            draw_field_box(content_x + 92, y, content_w - 92, 24,
                           field[i], focus_field == i);
        }
    }
    s_hline(&surf, content_x, 164, content_w, C_BTN_SHADOW);
    s_text(&surf, content_x, 174, "Graphical applications (click to choose target):",
           C_BTN_DARK, C_BTN_FACE);
    {
        int cols = content_w >= 420 ? 2 : 1;
        int bw = (content_w - (cols - 1) * 6) / cols;
        int n = 0;
        for (i = 0; i < DESK_APP_COUNT; i++) {
            int col, row, bx, by;
            char label[64];
            if (!desk_app_visible(i))
                continue;
            col = n % cols;
            row = n / cols;
            bx = content_x + col * (bw + 6);
            by = 200 + row * 26;
            if (by + 22 > ch - 40) break;
            scopy(label, sizeof(label), "/bin/");
            {
                int l = slen(label);
                scopy(label + l, sizeof(label) - l, desk_apps[i].exe);
            }
            {
                int l = slen(label);
                if (l < (int)sizeof(label) - 4) {
                    label[l++] = ' '; label[l++] = ' '; label[l] = 0;
                }
                scopy(label + l, sizeof(label) - l, desk_apps[i].name);
            }
            draw_button(bx, by, bw, 22, label, 0);
            n++;
        }
    }
    draw_button(save_x, save_y, save_w, save_h, "Save", 0);
    draw_button(del_x, del_y, del_w, del_h, "Delete", 0);
    draw_button(close_x, close_y, close_w, close_h, "Close", 0);
    s_hline(&surf, left_w, ch - 42, cw - left_w, C_BTN_SHADOW);
    if (status_msg[0])
        s_text(&surf, content_x, ch - 66, status_msg, C_BTN_DARK, C_BTN_FACE);

    win->dmg_x = win->dmg_y = win->dmg_w = win->dmg_h = 0;
    win->dirty++;
}

/* ─── Ввод ──────────────────────────────────────────────────────────────── */

static void on_click(int x, int y) {
    int i;
    if (x >= new_x && x < new_x + new_w && y >= new_y && y < new_y + new_h) {
        clear_fields();
        scopy(status_msg, sizeof(status_msg), "New shortcut");
        redraw_all();
        return;
    }
    if (x >= save_x && x < save_x + save_w && y >= save_y && y < save_y + save_h) {
        do_save();
        redraw_all();
        return;
    }
    if (x >= del_x && x < del_x + del_w && y >= del_y && y < del_y + del_h) {
        do_delete();
        redraw_all();
        return;
    }
    if (x >= close_x && x < close_x + close_w && y >= close_y && y < close_y + close_h) {
        win->close_req = 1;
        win->dirty++;
        return;
    }
    if (x < left_w - 1) {
        int max_rows = (ch - 34 - 40) / 26;
        if (max_rows < 1) max_rows = 1;
        if (y >= 38) {
            i = scroll_top + (y - 38) / 26;
            if (i >= 0 && i < sc_count) {
                load_fields_from_item(i);
                status_msg[0] = 0;
                redraw_all();
            }
        }
        return;
    }
    if (x >= content_x + 92 && x < content_x + 92 + (content_w - 92)) {
        for (i = 0; i < 3; i++) {
            int fy = 40 + i * 38;
            if (y >= fy && y < fy + 24) {
                focus_field = i;
                redraw_all();
                return;
            }
        }
    }
    {
        int cols = content_w >= 420 ? 2 : 1;
        int bw = (content_w - (cols - 1) * 6) / cols;
        int n = 0;
        for (i = 0; i < DESK_APP_COUNT; i++) {
            int col, row, bx, by;
            if (!desk_app_visible(i))
                continue;
            col = n % cols;
            row = n / cols;
            bx = content_x + col * (bw + 6);
            by = 200 + row * 26;
            n++;
            if (x >= bx && x < bx + bw && y >= by && y < by + 22) {
                scopy(field[1], sizeof(field[1]), "/bin/");
                {
                    int l = slen(field[1]);
                    scopy(field[1] + l, sizeof(field[1]) - l, desk_apps[i].exe);
                }
                if (!field[0][0])
                    scopy(field[0], sizeof(field[0]), desk_apps[i].name);
                focus_field = 1;
                redraw_all();
                return;
            }
        }
    }
}

static void poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    if (m->magic != MOUSE_MAGIC || m->seq == last_mouse_seq)
        return;
    last_mouse_seq = m->seq;
    {
        unsigned int b = m->buttons;
        if ((b & MOUSE_LEFT) && !(prev_buttons & MOUSE_LEFT)) {
            if (win && win->magic == WIN_MAGIC && !win->close_req) {
                int lx = m->x - win->x;
                int ly = m->y - (win->y + WIN_TITLE_H);
                if (lx >= 0 && lx < cw && ly >= 0 && ly < ch)
                    on_click(lx, ly);
            }
        }
        prev_buttons = b;
    }
}

static void handle_key(unsigned int sc) {
    unsigned int base = sc & 0x7Fu;
    int release = (sc & 0x80u) != 0;
    if (release) {
        if (base == 0x2A || base == 0x36) shift_down = 0;
        e0_state = 0;
        return;
    }
    if (sc == 0xE0) { e0_state = 1; return; }
    if (base == 0x2A || base == 0x36) { shift_down = 1; e0_state = 0; return; }
    if (base == 0x1D || base == 0x38) { e0_state = 0; return; }
    if (e0_state) {
        e0_state = 0;
        if (base == 0x48) { if (focus_field > 0) focus_field--; redraw_all(); }
        if (base == 0x50) { if (focus_field < 2) focus_field++; redraw_all(); }
        return;
    }
    if (base == 0x0F) {
        focus_field = (focus_field + (shift_down ? 2 : 1)) % 3;
        redraw_all();
        return;
    }
    if (base == 0x1C) {
        do_save();
        redraw_all();
        return;
    }
    if (base == 0x01) {
        status_msg[0] = 0;
        redraw_all();
        return;
    }
    if (base == 0x0E) {
        int l = slen(field[focus_field]);
        if (l > 0) {
            field[focus_field][l - 1] = 0;
            redraw_all();
        }
        return;
    }
    {
        unsigned int c = abi_kbtranslate_shift(base, shift_down);
        int l = slen(field[focus_field]);
        if (c >= 0x20 && c < 0x7F && l < EDIT_MAX) {
            field[focus_field][l] = (char)c;
            field[focus_field][l + 1] = 0;
            redraw_all();
        }
    }
}

static void poll_keyboard(void) {
    while (abi_kbhit()) {
        unsigned int sc = (unsigned int)abi_kbread();
        handle_key(sc);
        if (win->close_req || win->magic != WIN_MAGIC)
            return;
    }
}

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

    clear_fields();
    refresh_list();
    if (sc_count > 0)
        load_fields_from_item(0);
    compute_layout();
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
