/* programs/wm/main.c — менеджер окон VitaminOS26.
 *
 * Политика рабочего стола в стиле Windows 98: меню Пуск, панель задач с
 * кнопкой для каждого окна, кнопки свернуть/развернуть/закрыть, иконки
 * рабочего стола, перетаскивание за заголовок. Ничего не рисует — кадр
 * принадлежит композитору (/bin/gfxsrv): WM меняет общую таблицу окон и
 * состояние UI, а сервер перерисовывает их.
 *
 * Любая графическая программа — обычный клиент: WM создаёт ей запись в
 * таблице и запускает exe из реестра DESK_APPS (programs/common/desk.h),
 * передав номер слота поверхности. Приложения, которых нет в /bin, в меню и
 * на рабочем столе не показываются.
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/desk.h"
#include "../common/desktop.h"
#include "../common/openwith.h"
#include "../common/termconf.h"

#define MAX_TITLE 31
#define DBLCLICK_MS 400

static int screen_w, screen_h;
static int drag = -1;
static void clear_drag_ui(void);
static unsigned int z_top = 10;
static struct desk_item ditems[DESK_MAX_ITEMS];
static struct desk_item ditems_tmp[DESK_MAX_ITEMS];
static int ditem_count;
static unsigned int dlast_reload;
static unsigned long long dcheck_tick;
static unsigned long long tray_check_tick;
static unsigned int last_seq = 0;
static unsigned int prev_buttons = 0;

static int last_click_kind = -1;
static int last_click_id = -1;
static unsigned int last_click_t = 0;
static int last_click_x, last_click_y;

static int in(int x, int y, int rx, int ry, int rw, int rh) {
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void set_title(struct gfx_win *w, const char *s) {
    int i;
    for (i = 0; i < MAX_TITLE && s[i]; i++)
        w->title[i] = s[i];
    w->title[i] = 0;
}

static int name_eq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void clear_focus(void) {
    int i;
    for (i = 0; i < MAX_WIN; i++)
        if (desk_win_open(&WINS[i]))
            WINS[i].flags &= ~WIN_FOCUSED;
}

static void focus(struct gfx_win *w) {
    if (w->flags & WIN_MINIMIZED)
        w->flags &= ~WIN_MINIMIZED;
    if (w->flags & WIN_FOCUSED)
        return;
    clear_focus();
    w->flags |= WIN_FOCUSED;
    w->z = ++z_top;
}

static void focus_top(void) {
    int i, best = -1;
    unsigned int bz = 0;
    clear_focus();
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        if (!desk_win_visible(w))
            continue;
        if (best < 0 || w->z > bz) {
            best = i;
            bz = w->z;
        }
    }
    if (best >= 0)
        WINS[best].flags |= WIN_FOCUSED;
}

/* Свободный слот поверхности. */
static int free_slot(void) {
    int slot;
    for (slot = 0; slot < (int)POOL->slots; slot++) {
        int used = 0, i;
        for (i = 0; i < MAX_WIN; i++)
            if (desk_win_open(&WINS[i]) && WINS[i].slot == (unsigned int)slot)
                used = 1;
        if (!used)
            return slot;
    }
    return -1;
}

static int task_windows(int *idxs) {
    int i, n = 0;
    for (i = 0; i < MAX_WIN; i++)
        if (desk_win_open(&WINS[i]))
            idxs[n++] = i;
    return n;
}

static int parse_extra_args(const char *src, char store[][160], int maxargs,
                            const char **out) {
    int n = 0;
    const char *p = src;
    while (p && *p && n < maxargs) {
        int k = 0, quote = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        if (*p == '"' || *p == '\'') {
            quote = *p;
            p++;
        }
        while (*p && k < 159) {
            if (quote) {
                if (*p == quote) {
                    p++;
                    break;
                }
            } else if (*p == ' ' || *p == '\t') {
                break;
            }
            store[n][k++] = *p++;
        }
        store[n][k] = 0;
        out[n] = store[n];
        n++;
        if (!quote) {
            while (*p && *p != ' ' && *p != '\t')
                p++;
        }
    }
    return n;
}

static int open_app_ex_args(int app_idx, const char *path, const char *title,
                            const char *extra_args, int do_spawn) {
    const struct desk_app *a;
    struct gfx_win *w = 0;
    char slot_str[4];
    char arg_store[12][160];
    const char *extra_ptrs[12];
    const char *args[16];
    int nextra = 0, argc = 2, k;
    int i, slot, n_open = 0;
    int ww, wh, x, y, off, work_h;

    if (app_idx < 0 || app_idx >= DESK_APP_COUNT)
        return -1;
    if (!desk_app_available(app_idx))
        return -1;
    a = &desk_apps[app_idx];

    slot = free_slot();
    if (slot < 0)
        return -1;
    for (i = 0; i < MAX_WIN; i++) {
        if (desk_win_open(&WINS[i]))
            n_open++;
        else if (!w) {
            w = &WINS[i];
        }
    }
    if (!w)
        return -1;

    work_h = desk_taskbar_y(screen_h);
    ww = desk_app_width(app_idx);
    wh = desk_app_height(app_idx);
    if (app_idx == DESK_APP_TERM_INDEX) {
        /* У терминала свой личный конфиг: перечитываем его при каждом
         * открытии, чтобы изменения ~/term.conf действовали на новые окна. */
        term_conf_load();
        ww = term_cfg.window_w;
        wh = term_cfg.window_h;
    }
    if (ww > screen_w - 16)
        ww = screen_w - 16;
    if (wh > work_h - 16)
        wh = work_h - 16;
    if (ww > (int)POOL->w)
        ww = (int)POOL->w;
    if (wh > (int)POOL->h)
        wh = (int)POOL->h;
    if (ww < 160)
        ww = 160;
    if (wh < 120)
        wh = 120;

    off = (n_open % 4) * 24;
    x = (screen_w - ww) / 2 + off - 36;
    y = (work_h - wh) / 2 + off - 36;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + ww > screen_w) x = screen_w - ww;
    if (y + wh > work_h) y = work_h - wh;

    w->magic = WIN_MAGIC;
    w->kind = a->kind;
    w->icon = a->icon;
    w->id = (unsigned int)(slot + 1);
    w->x = x;
    w->y = y;
    w->w = (unsigned int)ww;
    w->h = (unsigned int)wh;
    w->pid = 0;
    w->slot = (unsigned int)slot;
    w->flags = WIN_VISIBLE;
    w->dirty = 1;
    w->dmg_x = 0;
    w->dmg_y = 0;
    w->dmg_w = 0;
    w->dmg_h = 0;
    w->close_req = 0;
    w->state = WIN_READY;
    w->restore_x = 0;
    w->restore_y = 0;
    w->restore_w = 0;
    w->restore_h = 0;
    set_title(w, (title && title[0]) ? title : a->name);
    focus(w);

    if (!do_spawn)
        return slot;

    slot_str[0] = (char)('0' + (slot % 10));
    slot_str[1] = 0;
    args[0] = a->exe;
    args[1] = slot_str;
    if (extra_args && extra_args[0]) {
        nextra = parse_extra_args(extra_args, arg_store, 12, extra_ptrs);
    } else if (path && path[0]) {
        desk_s_copy(arg_store[0], sizeof(arg_store[0]), path);
        extra_ptrs[0] = arg_store[0];
        nextra = 1;
    }
    for (k = 0; k < nextra; k++)
        args[argc++] = extra_ptrs[k];
    args[argc] = 0;
    if (abi_exec(a->exe, argc, args) <= 0) {
        w->magic = 0;
        w->kind = 0;
        w->state = WIN_FREE;
        w->flags = 0;
        w->dirty++;
        focus_top();
        return -1;
    }
    return slot;
}

static int open_app_ex(int app_idx, const char *path, int do_spawn) {
    return open_app_ex_args(app_idx, path, 0, 0, do_spawn);
}

static void open_app(int app_idx) {
    (void)open_app_ex(app_idx, 0, 1);
}

static void show_toast(const char *msg) {
    int i = 0;
    while (msg && msg[i] && i < (int)sizeof(UI->toast) - 1) {
        UI->toast[i] = msg[i];
        i++;
    }
    UI->toast[i] = 0;
    UI->toast_seq = UI->toast_seq + 1;
}

static void refresh_desktop_cache(void) {
    int n, k, changed = 0;
    dlast_reload = UI->desktop_reload;
    dcheck_tick = abi_ticks();
    n = desktop_scan(ditems_tmp, DESK_MAX_ITEMS, 0, 0);
    if (n != ditem_count) {
        changed = 1;
    } else {
        for (k = 0; k < n; k++) {
            if (!desktop_items_equal(&ditems[k], &ditems_tmp[k])) {
                changed = 1;
                break;
            }
        }
    }
    if (!changed)
        return;
    for (k = 0; k < n; k++)
        desktop_item_copy(&ditems[k], &ditems_tmp[k]);
    ditem_count = n;
    if (UI->icon_sel >= ditem_count)
        UI->icon_sel = -1;
}

static int wm_show_openwith(const char *path, int *cands, int count) {
    char extra[768];
    int n = 0, i;
    const char *p;
    extra[n++] = '"';
    for (p = path; p && *p && n < (int)sizeof(extra) - 2; p++)
        if (*p != '"')
            extra[n++] = *p;
    extra[n++] = '"';
    for (i = 0; i < count && i < OW_MAX_CANDIDATES; i++) {
        const char *exe = desk_apps[cands[i]].exe;
        if (n < (int)sizeof(extra) - 2)
            extra[n++] = ' ';
        while (*exe && n < (int)sizeof(extra) - 2)
            extra[n++] = *exe++;
    }
    extra[n] = 0;
    return open_app_ex_args(DESK_APP_OPENWITH_INDEX, 0, "Open With",
                            extra, 1) >= 0;
}

static int wm_open_file(const char *path) {
    int app = -1, cands[OW_MAX_CANDIDATES], count = 0, decided;
    decided = ow_decide(path, &app, cands, &count);
    if (decided == OW_RESULT_DECIDED)
        return open_app_ex_args(app, path, 0, 0, 1) >= 0;
    if (decided == OW_RESULT_CHOOSE)
        return wm_show_openwith(path, cands, count);
    return 0;
}

static void desktop_activate(int idx) {
    struct desk_item *it;
    char path[300];
    if (idx < 0 || idx >= ditem_count)
        return;
    it = &ditems[idx];
    desktop_item_path(it, path, sizeof(path));
    if (it->kind == DESK_ITEM_DIR) {
        (void)open_app_ex_args(DESK_APP_FILES_INDEX, path, 0, 0, 1);
    } else if (it->kind == DESK_ITEM_TEXT || it->kind == DESK_ITEM_IMAGE ||
               it->kind == DESK_ITEM_AUDIO || it->kind == DESK_ITEM_BINARY) {
        if (wm_open_file(path))
            return;
        if (it->kind == DESK_ITEM_TEXT) {
            (void)open_app_ex_args(DESK_APP_EDITOR_INDEX, path, 0, 0, 1);
        } else if (it->kind == DESK_ITEM_IMAGE) {
            (void)open_app_ex_args(DESK_APP_VIEWER_INDEX, path, 0, 0, 1);
        } else if (it->kind == DESK_ITEM_AUDIO) {
            (void)open_app_ex_args(DESK_APP_PLAYER_INDEX, path, 0, 0, 1);
        } else {
            show_toast("Binary file cannot be launched directly. Create a shortcut with Shortcuts.");
        }
    } else if (it->kind == DESK_ITEM_SHORTCUT) {
        int app = desktop_target_app(it->target);
        if (app < 0) {
            show_toast("Not a graphical application: it cannot be on Desktop");
            return;
        }
        (void)open_app_ex_args(app, 0, it->title[0] ? it->title : 0,
                               it->args, 1);
    } else {
        show_toast("Cannot open this file");
    }
}

static void poll_open_request(void) {
    unsigned int req = UI->open_req;
    unsigned int kind = UI->open_kind;
    char path[UI_OPEN_PATH_MAX];
    char exe[UI_OPEN_EXE_MAX];
    int i;
    if (req == UI->open_done)
        return;
    for (i = 0; i < UI_OPEN_PATH_MAX - 1; i++) {
        char c = UI->open_path[i];
        path[i] = c;
        if (!c)
            break;
    }
    path[UI_OPEN_PATH_MAX - 1] = 0;
    for (i = 0; i < UI_OPEN_EXE_MAX - 1; i++) {
        char c = UI->open_exe[i];
        exe[i] = c;
        if (!c)
            break;
    }
    exe[UI_OPEN_EXE_MAX - 1] = 0;
    if (kind == UI_OPEN_APP) {
        int app = -1, slot;
        for (i = 0; i < DESK_APP_COUNT; i++) {
            if (name_eq(desk_apps[i].exe, exe)) {
                app = i;
                break;
            }
        }
        slot = app >= 0 ? open_app_ex(app, path[0] ? path : 0, 0) : -1;
        UI->open_slot = slot >= 0 ? (unsigned int)slot : 0xFFFFFFFFu;
    } else if (kind == UI_OPEN_SHORTCUT) {
        char title[64], target[160], args[160];
        int app = -1, slot = -1;
        if (path[0] &&
            desktop_shortcut_parse(path, title, sizeof(title),
                                   target, sizeof(target),
                                   args, sizeof(args))) {
            app = desktop_target_app(target);
            if (app >= 0)
                slot = open_app_ex_args(app, 0, title, args, 1);
        }
        UI->open_slot = slot >= 0 ? (unsigned int)slot : 0xFFFFFFFFu;
    } else if (kind == UI_OPEN_FILES) {
        int slot = open_app_ex(DESK_APP_FILES_INDEX, 0, 1);
        UI->open_slot = slot >= 0 ? (unsigned int)slot : 0xFFFFFFFFu;
    } else {
        int slot = open_app_ex(DESK_APP_EDITOR_INDEX, path[0] ? path : 0, 1);
        UI->open_slot = slot >= 0 ? (unsigned int)slot : 0xFFFFFFFFu;
    }
    UI->open_done = req;
}

static void close_window(struct gfx_win *w) {
    int was_focus = (w->flags & WIN_FOCUSED) != 0;
    if (w->pid > 0)
        abi_kill(w->pid);
    w->magic = 0;
    w->kind = 0;
    w->state = WIN_FREE;
    w->flags = 0;
    w->pid = 0;
    w->dmg_w = 0;
    w->dmg_h = 0;
    w->dirty++;
    if (drag == (int)(w - WINS)) {
        clear_drag_ui();
    }
    if (was_focus)
        focus_top();
}

static int alive(unsigned int pid) {
    struct vu_proc procs[64];
    int n, i;
    if (!pid)
        return 0;
    n = abi_proc_list(procs, 64);
    if (n <= 0)
        return 0;
    for (i = 0; i < n && i < 64; i++)
        if (procs[i].pid == pid)
            return procs[i].state != 3;
    return 0;
}

static void ensure_clock(void) {
    struct vu_proc procs[64];
    const char *args[2];
    int n, i;
    n = abi_proc_list(procs, 64);
    for (i = 0; i < n && i < 64; i++) {
        if (procs[i].state != 3 && name_eq(procs[i].name, "clock"))
            return;
    }
    args[0] = "clock";
    args[1] = 0;
    abi_exec("clock", 1, args);
}

static void minimize_window(struct gfx_win *w) {
    w->flags &= ~WIN_FOCUSED;
    w->flags |= WIN_MINIMIZED;
    w->dirty++;
    if (drag == (int)(w - WINS)) {
        clear_drag_ui();
    }
    focus_top();
}

static void toggle_maximize(struct gfx_win *w) {
    int work_h = desk_taskbar_y(screen_h);
    if (w->flags & WIN_MAXIMIZED) {
        int rx = w->restore_x, ry = w->restore_y;
        int rw = (int)w->restore_w, rh = (int)w->restore_h;
        if (rw <= 0 || rh <= 0) {
            rw = 760;
            rh = 540;
        }
        if (rw > screen_w) rw = screen_w;
        if (rh > work_h) rh = work_h;
        if (rw > (int)POOL->w) rw = (int)POOL->w;
        if (rh > (int)POOL->h) rh = (int)POOL->h;
        if (rx < 0) rx = 0;
        if (ry < 0) ry = 0;
        if (rx + rw > screen_w) rx = screen_w - rw;
        if (ry + rh > work_h) ry = work_h - rh;
        w->flags &= ~WIN_MAXIMIZED;
        w->x = rx;
        w->y = ry;
        w->w = (unsigned int)rw;
        w->h = (unsigned int)rh;
    } else {
        w->restore_x = w->x;
        w->restore_y = w->y;
        w->restore_w = w->w;
        w->restore_h = w->h;
        w->flags |= WIN_MAXIMIZED;
        w->x = 0;
        w->y = 0;
        w->w = (unsigned int)screen_w;
        w->h = (unsigned int)work_h;
        if ((int)w->w > (int)POOL->w)
            w->w = POOL->w;
        if ((int)w->h > (int)POOL->h)
            w->h = POOL->h;
    }
    w->dirty++;
}

static int is_double_click(int kind, int id, int x, int y) {
    unsigned int now = (unsigned int)abi_ticks();
    if (last_click_kind == kind && last_click_id == id &&
        now - last_click_t <= (unsigned int)gfx_cfg.double_click_ms &&
        x >= last_click_x - 4 && x <= last_click_x + 4 &&
        y >= last_click_y - 4 && y <= last_click_y + 4) {
        last_click_kind = -1;
        return 1;
    }
    last_click_kind = kind;
    last_click_id = id;
    last_click_t = now;
    last_click_x = x;
    last_click_y = y;
    return 0;
}

static int win_resize_edges(struct gfx_win *w, int x, int y) {
    int m = WIN_RESIZE_MARGIN;
    int ww = (int)w->w, wh = (int)w->h;
    int inside_outer = x >= w->x - m && x < w->x + ww + m &&
                       y >= w->y - m && y < w->y + wh + m;
    int e = 0;
    if (!inside_outer)
        return 0;
    if (x < w->x + WIN_RESIZE_INSIDE) e |= WIN_RESIZE_L;
    if (x >= w->x + ww - WIN_RESIZE_INSIDE) e |= WIN_RESIZE_R;
    if (y < w->y + WIN_RESIZE_INSIDE) e |= WIN_RESIZE_T;
    if (y >= w->y + wh - WIN_RESIZE_INSIDE) e |= WIN_RESIZE_B;
    return e;
}

static void clear_drag_ui(void) {
    drag = -1;
    UI->drag_win = -1;
    UI->drag_mode = UI_DRAG_NONE;
    UI->drag_edges = 0;
}

static void close_tray_menus(void) {
    int i;
    for (i = 0; i < TRAY_MAX; i++) {
        if (UI->tray[i].menu_open) {
            UI->tray[i].menu_open = 0;
            UI->tray_seq = UI->tray_seq + 1;
        }
    }
    UI->tray_drag_idx = -1;
}

static int tray_popup_open(int *slot, int *px, int *py) {
    int i, count = 0, idx = 0;
    for (i = 0; i < TRAY_MAX; i++)
        if (UI->tray[i].used)
            count++;
    for (i = 0; i < TRAY_MAX; i++) {
        if (!UI->tray[i].used)
            continue;
        if (UI->tray[i].menu_open &&
            UI->tray[i].menu_kind == TRAY_MENU_SLIDER) {
            desk_tray_popup_rect_at(idx, count, screen_w, screen_h, px, py);
            *slot = i;
            return 1;
        }
        idx++;
    }
    return 0;
}

static void tray_new_value(int slot, int x) {
    int i, count = 0, idx = 0, px, py, v;
    if (slot < 0 || slot >= TRAY_MAX || !UI->tray[slot].used)
        return;
    for (i = 0; i < TRAY_MAX; i++) {
        if (UI->tray[i].used) {
            count++;
            if (i < slot)
                idx++;
        }
    }
    desk_tray_popup_rect_at(idx, count, screen_w, screen_h, &px, &py);
    v = desk_tray_slider_value(UI->tray[slot].value_min,
                               UI->tray[slot].value_max, px, x);
    if (v != UI->tray[slot].value) {
        UI->tray[slot].value = v;
        UI->tray[slot].value_seq = UI->tray[slot].value_seq + 1;
        UI->tray_seq = UI->tray_seq + 1;
    }
}

static void on_press(int x, int y) {
    int i, n, idxs[MAX_WIN];
    int bar_y = desk_taskbar_y(screen_h);
    int tslot = desk_tray_hit(screen_w, screen_h, x, y);
    int pop_slot = -1, ppx = 0, ppy = 0;
    int pop = tray_popup_open(&pop_slot, &ppx, &ppy);
    struct gfx_win *top = 0;

    /* Меню Пуск забирает клик: либо выбирает пункт, либо закрывается. */
    if (UI->menu_open) {
        int item = desk_menu_hit(screen_h, x, y);
        UI->menu_open = 0;
        UI->menu_hover = -1;
        close_tray_menus();
        if (item == DESK_MENU_POWER_SHUTDOWN) {
            abi_power(POWER_OP_SHUTDOWN);
            return;
        }
        if (item == DESK_MENU_POWER_REBOOT) {
            abi_power(POWER_OP_REBOOT);
            return;
        }
        if (item >= 0)
            open_app(item);
        return;
    }

    /* Всплывающее меню трея (ползунок громкости и т.п.) выше всех окон. */
    if (pop && in(x, y, ppx, ppy, DESK_TRAY_POPUP_W, DESK_TRAY_POPUP_H)) {
        if (desk_tray_slider_hit(ppx, ppy, x, y)) {
            UI->tray_drag_idx = pop_slot;
            tray_new_value(pop_slot, x);
        }
        return;
    }
    if (tslot < 0)
        close_tray_menus();

    if (in(x, y, DESK_START_X, desk_start_y(screen_h),
           DESK_START_W, DESK_START_H)) {
        close_tray_menus();
        UI->menu_open = 1;
        UI->menu_hover = -1;
        return;
    }

    if (y >= bar_y) {
        int tw, tx = DESK_TASK_X;
        int ty = bar_y + DESK_TASK_Y_OFF;
        if (tslot >= 0) {
            int j;
            for (j = 0; j < TRAY_MAX; j++) {
                if (j != tslot && UI->tray[j].menu_open) {
                    UI->tray[j].menu_open = 0;
                    UI->tray_seq = UI->tray_seq + 1;
                }
            }
            if (UI->tray_drag_idx >= 0 && UI->tray_drag_idx != tslot)
                UI->tray_drag_idx = -1;
            UI->tray[tslot].click_seq = UI->tray[tslot].click_seq + 1;
            UI->tray_seq = UI->tray_seq + 1;
            return;
        }
        n = task_windows(idxs);
        tw = desk_task_btn_w(n, screen_w);
        if (y >= ty && y < ty + DESK_TASK_H) {
            for (i = 0; i < n; i++) {
                if (in(x, y, tx, ty, tw, DESK_TASK_H)) {
                    struct gfx_win *w = &WINS[idxs[i]];
                    if (w->flags & WIN_MINIMIZED)
                        focus(w);
                    else if (w->flags & WIN_FOCUSED)
                        minimize_window(w);
                    else
                        focus(w);
                    return;
                }
                tx += tw + DESK_TASK_GAP;
            }
        }
        return;
    }

    /* Сверху вниз: верхнее окно под курсором (включая рамку для resize). */
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        int m = WIN_RESIZE_MARGIN;
        if (!desk_win_visible(w))
            continue;
        if (!in(x, y, w->x - m, w->y - m,
                (int)w->w + 2 * m, (int)w->h + 2 * m))
            continue;
        if (!top || w->z > top->z)
            top = w;
    }

    if (top) {
        int wi = (int)(top - WINS);
        int edges = win_resize_edges(top, x, y);
        focus(top);
        if (edges) {
            if (!(top->flags & WIN_MAXIMIZED)) {
                drag = wi;
                UI->drag_win = wi;
                UI->drag_mode = UI_DRAG_RESIZE;
                UI->drag_edges = edges;
                UI->drag_ox = x;
                UI->drag_oy = y;
                UI->drag_x0 = top->x;
                UI->drag_y0 = top->y;
                UI->drag_w0 = (int)top->w;
                UI->drag_h0 = (int)top->h;
            }
            return;
        }
        if (in(x, y, WIN_BTN_X_CLOSE(top), WIN_BTN_Y(top),
               WIN_BTN_W, WIN_BTN_H)) {
            close_window(top);
            return;
        }
        if (in(x, y, WIN_BTN_X_MAX(top), WIN_BTN_Y(top),
               WIN_BTN_W, WIN_BTN_H)) {
            toggle_maximize(top);
            return;
        }
        if (in(x, y, WIN_BTN_X_MIN(top), WIN_BTN_Y(top),
               WIN_BTN_W, WIN_BTN_H)) {
            minimize_window(top);
            return;
        }
        if (in(x, y, top->x, top->y, (int)top->w, WIN_TITLE_H)) {
            if (is_double_click(1, wi, x, y)) {
                toggle_maximize(top);
                clear_drag_ui();
                return;
            }
            drag = wi;
            UI->drag_win = wi;
            UI->drag_mode = UI_DRAG_MOVE;
            UI->drag_edges = 0;
            UI->drag_dx = x - top->x;
            UI->drag_dy = y - top->y;
            UI->drag_ox = x;
            UI->drag_oy = y;
            return;
        }
        return;
    }

    {
        int icon = desktop_hit_item(ditem_count, x, y, screen_w, screen_h);
        if (icon >= 0) {
            UI->icon_sel = icon;
            if (is_double_click(0, icon, x, y))
                desktop_activate(icon);
            return;
        }
    }
    UI->icon_sel = -1;
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    (void)argc; (void)argv; (void)vga_offset;

    /* Ждём, пока композитор и ядро подготовят общую область. */
    while (MOUSE->magic != MOUSE_MAGIC || FBINFO->width == 0 ||
           POOL->magic != POOL_MAGIC)
        abi_sleep(abi_ticks() + 1);
    gfx_conf_load();
    term_conf_load();
    screen_w = (int)FBINFO->width;
    screen_h = (int)FBINFO->height;

    UI->magic = UI_MAGIC;
    UI->menu_open = 0;
    UI->menu_hover = -1;
    UI->icon_sel = -1;
    UI->open_req = 0;
    UI->open_done = 0;
    UI->open_path[0] = 0;
    UI->open_kind = UI_OPEN_EDITOR;
    UI->open_slot = 0;
    UI->open_exe[0] = 0;
    UI->drag_win = -1;
    UI->drag_dx = 0;
    UI->drag_dy = 0;
    UI->drag_ox = 0;
    UI->drag_oy = 0;
    UI->drag_mode = UI_DRAG_NONE;
    UI->drag_edges = 0;
    UI->drag_x0 = UI->drag_y0 = 0;
    UI->drag_w0 = UI->drag_h0 = 0;
    UI->cfg_reload = 0;
    UI->desktop_reload = UI->desktop_reload + 1;
    UI->toast[0] = 0;
    UI->toast_seq = UI->toast_seq + 1;
    UI->tray_drag_idx = -1;
    tray_check_tick = abi_ticks();

    /* Окон при старте не открываем: терминал (и любое графическое
     * приложение) пользователь запускает с рабочего стола или из меню. */
    if (gfx_cfg.autostart_clock)
        ensure_clock();

    {
        unsigned int last_cfg_reload = UI->cfg_reload;
        refresh_desktop_cache();
        for (;;) {
            struct gfx_mouse *m = MOUSE;
            int i;

            if (UI->cfg_reload != last_cfg_reload) {
                last_cfg_reload = UI->cfg_reload;
                gfx_conf_load();
                term_conf_load();
                if (gfx_cfg.autostart_clock)
                    ensure_clock();
            }
            if (UI->desktop_reload != dlast_reload ||
                abi_ticks() >= dcheck_tick + 1000)
                refresh_desktop_cache();
            if (abi_ticks() >= tray_check_tick + 1000) {
                tray_check_tick = abi_ticks();
                for (i = 0; i < TRAY_MAX; i++) {
                    if (UI->tray[i].used && UI->tray[i].pid &&
                        !alive(UI->tray[i].pid)) {
                        if (UI->tray_drag_idx == i)
                            UI->tray_drag_idx = -1;
                        UI->tray[i].used = 0;
                        UI->tray[i].menu_open = 0;
                        UI->tray[i].pid = 0;
                        UI->tray_seq = UI->tray_seq + 1;
                    }
                }
            }

            poll_open_request();

        if (m->magic == MOUSE_MAGIC && m->seq != last_seq) {
            unsigned int b = m->buttons;
            last_seq = m->seq;
            if (UI->menu_open) {
                int h = desk_menu_hit(screen_h, m->x, m->y);
                if (h != UI->menu_hover)
                    UI->menu_hover = h;
            }
            if ((b & MOUSE_LEFT) && !(prev_buttons & MOUSE_LEFT))
                on_press(m->x, m->y);
            if (UI->tray_drag_idx >= 0) {
                if (!(b & MOUSE_LEFT))
                    UI->tray_drag_idx = -1;
                else
                    tray_new_value(UI->tray_drag_idx, m->x);
            }
            if (!(b & MOUSE_LEFT)) {
                if (drag >= 0 || UI->drag_mode != UI_DRAG_NONE)
                    clear_drag_ui();
            }
            prev_buttons = b;
        }

        /* Клиент попросил закрыться сам (`exit` в терминале) или умер. */
        for (i = 0; i < MAX_WIN; i++) {
            struct gfx_win *w = &WINS[i];
            if (!desk_win_open(w))
                continue;
            if (w->close_req) {
                close_window(w);
                continue;
            }
            if (w->pid && !alive(w->pid) &&
                w->pid != (unsigned int)abi_getpid()) {
                int was_focus = (w->flags & WIN_FOCUSED) != 0;
                abi_reap(w->pid);
                w->magic = 0;
                w->kind = 0;
                w->state = WIN_FREE;
                w->flags = 0;
                w->pid = 0;
                w->dmg_w = 0;
                w->dmg_h = 0;
                w->dirty++;
                if (drag == i) {
                    clear_drag_ui();
                }
                if (was_focus)
                    focus_top();
            }
        }
            abi_sleep(abi_ticks() + 1);
        }
    }
}
