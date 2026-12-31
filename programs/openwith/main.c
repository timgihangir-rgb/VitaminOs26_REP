/* programs/openwith/main.c — окно выбора программы «Открыть с помощью».
 *
 * Запускается из Files или WM, когда для файла нашлось несколько программ
 * (кандидаты уже опрошены через --can-open и переданы аргументами):
 *   argv[1] — слот поверхности, argv[2] — путь к файлу,
 *   argv[3..] — имена бинарников кандидатов.
 *
 * Показывает список с иконками, имя файла, галочку «Remember choice for
 * .ext» и кнопки Open/Cancel. После выбора (мышь/Enter) при отмеченной
 * галочке сохраняет расширение в ~/.openwith.conf, просит WM создать окно
 * выбранного приложения и запускает его с путём к файлу.
 *
 * Управление: Up/Down — выбор, Enter — открыть, Esc — отмена,
 * Space/Tab — переключить «Remember», мышь — выбор/двойной клик/кнопки.
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/openwith.h"

#define OW_MAX_CANDS 8
#define OW_PATH_SZ   256
#define OW_NAME_SZ   96
#define OW_ROW_H     28

static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;
static int focused;
static int cw, ch;
static int last_w = -1, last_h = -1;

static int cands[OW_MAX_CANDS];
static int cand_count;
static int selected;
static int list_scroll;

static char file_path[OW_PATH_SZ];
static char file_name[OW_NAME_SZ];
static char file_ext[16];

static int remember;
static int done;
static int do_launch;
static char launch_exe[32];

static int e0_state;
static unsigned int last_mouse_seq, prev_buttons;
static int last_click_row = -1;
static unsigned long long last_click_tick;

static int list_x, list_y, list_w, list_h;
static int check_x, check_y, check_w, check_h;
static int open_x, open_y, open_w, open_h;
static int cancel_x, cancel_y, cancel_w, cancel_h;

static const char *icon_viewer[16] = {
    "................",
    "..llllllllllll..",
    "..l##########d..",
    "..l#CCCCCCCC#d..",
    "..l#CCYCCCCC#d..",
    "..l#CCYYCCCC#d..",
    "..l#CCCCCCCC#d..",
    "..l#CCggCCCC#d..",
    "..l#CggggCCC#d..",
    "..l#ggggggCC#d..",
    "..l#gggggggg#d..",
    "..l#gggggggg#d..",
    "..l#gggggggg#d..",
    "..l##########d..",
    "..dddddddddddd..",
    "................",
};

static const char *icon_editor[16] = {
    "................",
    "..llllllllllll..",
    "..l##########d..",
    "..l#wwwwwwww#d..",
    "..l#wbbbbwww#d..",
    "..l#wwwwwwww#d..",
    "..l#wbbbbbbw#d..",
    "..l#wwwwwwww#d..",
    "..l#wbbbbbww#d..",
    "..l#wwwwwwww#d..",
    "..l#wbbbbwww#d..",
    "..l#wwwwrrrr#d..",
    "..l#wwwwrYRr#d..",
    "..l##########d..",
    "..dddddddddddd..",
    "................",
};

static const char *icon_player[16] = {
    "................",
    "..llllllllllll..",
    "..l##########d..",
    "..l#bbbbbbbb#d..",
    "..l#bggbbbbb#d..",
    "..l#bggggbbb#d..",
    "..l#bggggggb#d..",
    "..l#bggggggg#d..",
    "..l#bggggggb#d..",
    "..l#bggggbbb#d..",
    "..l#bggbbbbb#d..",
    "..l#bbbbbbbb#d..",
    "..l#bbbbbbbb#d..",
    "..l##########d..",
    "..dddddddddddd..",
    "................",
};

static const char *icon_tester[16] = {
    "................",
    "..llllllllllll..",
    "..l##########d..",
    "..l#CCCCCCCC#d..",
    "..l#CCCWWCCC#d..",
    "..l#CCWWCCCC#d..",
    "..l#CCCCCCCC#d..",
    "..l#CCCCCCCC#d..",
    "..l#CCCCCCCC#d..",
    "..l#CCCWWCCC#d..",
    "..l#CCCWWCCC#d..",
    "..l#CCCCCCCC#d..",
    "..l#CCCCCCCC#d..",
    "..l##########d..",
    "..dddddddddddd..",
    "................",
};

static const char *icon_default[16] = {
    "................",
    "..llllllllllll..",
    "..l##########d..",
    "..l#wwwwwwww#d..",
    "..l#wbbbbbbw#d..",
    "..l#wbbbbbbw#d..",
    "..l#wwwwwwww#d..",
    "..l#wwwwwwww#d..",
    "..l#wwwwwwww#d..",
    "..l#wwwwwwww#d..",
    "..l#wwwwwwww#d..",
    "..l#wwwwwwww#d..",
    "..l#wwwwwwww#d..",
    "..l##########d..",
    "..dddddddddddd..",
    "................",
};

static void compute_layout(void);
static void render(void);
static void poll_keyboard(void);
static void poll_mouse(void);
static void open_selected(void);

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int i;
    (void)vga_offset;

    slot_id = 0;
    if (argc > 1 && argv[1] && argv[1][0] >= '0' && argv[1][0] <= '9')
        slot_id = (unsigned int)(argv[1][0] - '0');
    file_path[0] = 0;
    file_name[0] = 0;
    file_ext[0] = 0;
    if (argc > 2 && argv[2] && argv[2][0]) {
        int n = 0;
        while (argv[2][n] && n < OW_PATH_SZ - 1) {
            file_path[n] = argv[2][n];
            n++;
        }
        file_path[n] = 0;
        {
            const char *base = argv[2];
            const char *p;
            for (p = argv[2]; *p; p++)
                if (*p == '/')
                    base = p + 1;
            n = 0;
            while (base[n] && n < OW_NAME_SZ - 1) {
                file_name[n] = base[n];
                n++;
            }
            file_name[n] = 0;
        }
        ow_path_ext(file_path, file_ext, sizeof(file_ext));
    }
    cand_count = 0;
    for (i = 3; i < argc && cand_count < OW_MAX_CANDS; i++) {
        int a;
        if (!argv[i] || !argv[i][0])
            continue;
        a = desk_app_index_by_exe(argv[i]);
        if (a >= 0 && desk_app_available(a))
            cands[cand_count++] = a;
    }
    if (cand_count <= 0)
        return;
    selected = 0;
    list_scroll = 0;
    remember = 0;
    done = 0;
    do_launch = 0;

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

    compute_layout();
    render();
    focused = (win->flags & WIN_FOCUSED) != 0;
    last_mouse_seq = MOUSE->seq;
    prev_buttons = MOUSE->buttons;

    for (;;) {
        int now_focused;
        if (done || win->close_req || win->magic != WIN_MAGIC)
            break;
        if ((int)win->w != last_w || (int)win->h != last_h) {
            compute_layout();
            render();
        }
        now_focused = (win->flags & WIN_FOCUSED) != 0;
        if (now_focused != focused) {
            focused = now_focused;
            e0_state = 0;
            render();
        }
        if (focused) {
            poll_keyboard();
            if (done || win->close_req || win->magic != WIN_MAGIC)
                break;
            poll_mouse();
        }
        if (!focused)
            abi_sleep(abi_ticks() + 1);
        else if (!abi_kbhit())
            abi_sleep(abi_ticks() + 1);
    }
    if (do_launch)
        (void)ow_launch_via_wm(launch_exe, file_path);
    win->close_req = 1;
    win->dirty++;
}

static int in_rect(int x, int y, int rx, int ry, int rw, int rh) {
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static int visible_rows(void) {
    int n = (list_h - 4) / OW_ROW_H;
    return n > 0 ? n : 1;
}

static void compute_layout(void) {
    int max_list_bottom;
    cw = (int)win->w;
    ch = (int)win->h - WIN_TITLE_H;
    if (cw > surf.w)
        cw = surf.w;
    if (ch > surf.h)
        ch = surf.h;
    if (cw < 1)
        cw = 1;
    if (ch < 1)
        ch = 1;
    last_w = (int)win->w;
    last_h = (int)win->h;

    list_x = 16;
    list_y = 58;
    list_w = cw - 32;
    if (list_w < 120)
        list_w = 120;
    max_list_bottom = ch - 88;
    if (max_list_bottom < list_y + 34)
        max_list_bottom = list_y + 34;
    list_h = cand_count * OW_ROW_H + 4;
    if (list_y + list_h > max_list_bottom)
        list_h = max_list_bottom - list_y;

    check_x = 16;
    check_y = list_y + list_h + 14;
    check_w = cw - 92;
    if (check_w < 120)
        check_w = 120;
    check_h = 18;

    open_w = 82;
    open_h = 26;
    cancel_w = 82;
    cancel_h = 26;
    cancel_x = cw - 16 - cancel_w;
    open_x = cancel_x - 8 - open_w;
    open_y = ch - 14 - open_h;
    cancel_y = open_y;
    if (open_x < 16) {
        open_x = 16;
        cancel_x = open_x + open_w + 8;
    }
    if (open_y < check_y + 24)
        open_y = check_y + 24;
    cancel_y = open_y;
}

static unsigned int icon_color(char c) {
    switch (c) {
    case 'l': return C_WHITE;
    case '#': return C_BTN_FACE;
    case 'd': return C_BTN_DARK;
    case 'c': return C_TITLE_ACT_L;
    case 'C': return C_TITLE_ACT_R;
    case 'G': return C_WHITE;
    case 'b': return C_BLACK;
    case 'g': return RGB(0x00, 0xC0, 0x00);
    case 'w': return C_WHITE;
    case 'Y': return RGB(0xE0, 0xB0, 0x00);
    case 'R': return RGB(0xC0, 0x00, 0x00);
    case 'r': return RGB(0xC0, 0x00, 0x00);
    default: return 0;
    }
}

static const char **icon_for_app(int app_idx) {
    unsigned int icon = desk_apps[app_idx].icon;
    if (icon == WIN_ICON_VIEWER)
        return icon_viewer;
    if (icon == WIN_ICON_PLAYER)
        return icon_player;
    if (icon == WIN_ICON_EDITOR)
        return icon_editor;
    if (icon == WIN_ICON_OPENTESTER)
        return icon_tester;
    return icon_default;
}

static void draw_app_icon(int app_idx, int x, int y) {
    const char **pat = icon_for_app(app_idx);
    int ix, iy;
    for (iy = 0; iy < 16; iy++) {
        for (ix = 0; ix < 16; ix++) {
            char ch = pat[iy][ix];
            unsigned int c;
            if (ch == '.' || ch == 0)
                continue;
            c = icon_color(ch);
            if (c)
                s_px(&surf, x + ix, y + iy, c);
        }
    }
}

static void draw_text_clip(int x, int y, const char *str, int maxc,
                           unsigned int fg, unsigned int bg) {
    int i;
    for (i = 0; i < maxc && str[i]; i++)
        s_glyph(&surf, x + i * 8, y, (unsigned char)str[i], fg, bg);
}

static void draw_button(int x, int y, int w, int h, const char *label) {
    int l = 0;
    int tx, ty;
    while (label[l])
        l++;
    s_fill(&surf, x, y, w, h, C_BTN_FACE);
    s_hline(&surf, x, y, w, C_BTN_LIGHT);
    s_vline(&surf, x, y, h, C_BTN_LIGHT);
    s_hline(&surf, x, y + h - 1, w, C_BTN_DARK);
    s_vline(&surf, x + w - 1, y, h, C_BTN_DARK);
    s_hline(&surf, x + 1, y + 1, w - 2, C_WHITE);
    s_vline(&surf, x + 1, y + 1, h - 2, C_WHITE);
    s_hline(&surf, x + 1, y + h - 2, w - 2, C_BTN_SHADOW);
    s_vline(&surf, x + w - 2, y + 1, h - 2, C_BTN_SHADOW);
    tx = x + (w - l * 8) / 2;
    ty = y + (h - 16) / 2;
    draw_text_clip(tx, ty, label, l, C_BTN_DARK, C_BTN_FACE);
}

static void render(void) {
    int i, rows, maxc;
    char rem[72];
    int rn = 0;

    s_fill(&surf, 0, 0, cw, ch, C_BTN_FACE);
    maxc = (cw - 32) / 8;
    if (maxc < 1)
        maxc = 1;
    draw_text_clip(16, 12, "Open file with:", maxc, C_BLACK, C_BTN_FACE);
    draw_text_clip(16, 32, file_name[0] ? file_name : file_path, maxc,
                   C_TITLE_ACT_L, C_BTN_FACE);

    s_fill(&surf, list_x, list_y, list_w, list_h, C_WHITE);
    s_frame(&surf, list_x, list_y, list_w, list_h, C_BTN_SHADOW);
    rows = visible_rows();
    for (i = 0; i < rows && list_scroll + i < cand_count; i++) {
        int idx = list_scroll + i;
        int app = cands[idx];
        int ry = list_y + 2 + i * OW_ROW_H;
        int sel = (idx == selected);
        unsigned int fg = sel ? C_HILITE_TEXT : C_BLACK;
        unsigned int bg = sel ? C_HILITE : C_WHITE;
        if (sel)
            s_fill(&surf, list_x + 2, ry, list_w - 4, OW_ROW_H, bg);
        draw_app_icon(app, list_x + 8, ry + (OW_ROW_H - 16) / 2);
        draw_text_clip(list_x + 32, ry + (OW_ROW_H - 16) / 2,
                       desk_apps[app].name, (list_w - 40) / 8, fg, bg);
    }

    {
        const char *label = "Remember choice";
        const char *prefix = "Remember choice for ";
        if (file_ext[0]) {
            int k = 0;
            while (prefix[k] && rn < (int)sizeof(rem) - 1)
                rem[rn++] = prefix[k++];
            k = 0;
            while (file_ext[k] && rn < (int)sizeof(rem) - 1)
                rem[rn++] = file_ext[k++];
            rem[rn] = 0;
            label = rem;
        }
        s_fill(&surf, check_x, check_y, 14, 14, C_WHITE);
        s_frame(&surf, check_x, check_y, 14, 14, C_BTN_DARK);
        if (remember) {
            int k;
            for (k = 0; k < 7; k++) {
                s_px(&surf, check_x + 3 + k, check_y + 3 + k, C_BLACK);
                s_px(&surf, check_x + 10 - k, check_y + 3 + k, C_BLACK);
            }
        }
        draw_text_clip(check_x + 22, check_y - 1, label,
                       (check_w + 70) / 8, C_BLACK, C_BTN_FACE);
    }

    draw_button(open_x, open_y, open_w, open_h, "Open");
    draw_button(cancel_x, cancel_y, cancel_w, cancel_h, "Cancel");
    draw_text_clip(16, open_y + 5, "Enter: open  Esc: cancel",
                   (open_x - 24) / 8, C_BTN_DARK, C_BTN_FACE);

    win->dmg_x = 0;
    win->dmg_y = 0;
    win->dmg_w = (unsigned int)cw;
    win->dmg_h = (unsigned int)ch;
    win->dirty++;
}

static void open_selected(void) {
    if (selected < 0 || selected >= cand_count)
        return;
    ow_copy(launch_exe, sizeof(launch_exe),
            desk_apps[cands[selected]].exe);
    if (remember && file_ext[0])
        (void)ow_conf_save(file_ext, launch_exe);
    do_launch = 1;
    done = 1;
}

static void poll_keyboard(void) {
    while (abi_kbhit()) {
        unsigned int sc = (unsigned int)abi_kbread();
        unsigned int base = sc & 0x7Fu;
        int release = (sc & 0x80u) != 0;
        if (sc == 0xE0) {
            e0_state = 1;
            continue;
        }
        if (release) {
            e0_state = 0;
            continue;
        }
        if (base == 0x1D || base == 0x38 || base == 0x2A || base == 0x36) {
            e0_state = 0;
            continue;
        }
        if (e0_state) {
            e0_state = 0;
            if (base == 0x48) {
                if (selected > 0) {
                    selected--;
                    render();
                }
                continue;
            }
            if (base == 0x50) {
                if (selected + 1 < cand_count) {
                    selected++;
                    render();
                }
                continue;
            }
            if (base == 0x1C) {
                open_selected();
                return;
            }
            continue;
        }
        if (base == 0x48) {
            if (selected > 0) {
                selected--;
                render();
            }
            continue;
        }
        if (base == 0x50) {
            if (selected + 1 < cand_count) {
                selected++;
                render();
            }
            continue;
        }
        if (base == 0x1C) {
            open_selected();
            return;
        }
        if (base == 0x01 || base == 0x44 || base == 0x10) {
            done = 1;
            return;
        }
        if (base == 0x39 || base == 0x0F || base == 0x13) {
            remember = !remember;
            render();
            continue;
        }
        if (win->close_req || win->magic != WIN_MAGIC)
            return;
    }
}

static void poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    unsigned int b;
    int lx, ly;
    if (m->magic != MOUSE_MAGIC || m->seq == last_mouse_seq)
        return;
    last_mouse_seq = m->seq;
    b = m->buttons;
    if ((b & MOUSE_LEFT) && !(prev_buttons & MOUSE_LEFT)) {
        lx = m->x - win->x;
        ly = m->y - (win->y + WIN_TITLE_H);
        if (lx >= 0 && lx < cw && ly >= 0 && ly < ch) {
            if (in_rect(lx, ly, list_x, list_y, list_w, list_h)) {
                int row = (ly - (list_y + 2)) / OW_ROW_H;
                int idx = list_scroll + row;
                if (row >= 0 && row < visible_rows() && idx < cand_count) {
                    unsigned long long now = abi_ticks();
                    if (idx == last_click_row &&
                        now - last_click_tick <= 400) {
                        selected = idx;
                        open_selected();
                    } else {
                        selected = idx;
                        last_click_row = idx;
                        last_click_tick = now;
                        render();
                    }
                }
            } else if (in_rect(lx, ly, check_x, check_y, check_w, check_h)) {
                remember = !remember;
                render();
            } else if (in_rect(lx, ly, open_x, open_y, open_w, open_h)) {
                open_selected();
            } else if (in_rect(lx, ly, cancel_x, cancel_y,
                               cancel_w, cancel_h)) {
                done = 1;
            }
        }
    }
    prev_buttons = b;
}
