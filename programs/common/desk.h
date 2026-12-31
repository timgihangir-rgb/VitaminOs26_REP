/* programs/common/desk.h — реестр графических приложений и раскладка
 * рабочего стола в стиле Windows 98.
 *
 * Чтобы добавить новое графическое приложение:
 *   1. добавьте строку в DESK_APPS (kind, имя бинарника в /bin, заголовок,
 *      id иконки, размер окна по умолчанию);
 *   2. нарисуйте иконку для её id в programs/gfxsrv/main.c (draw_icon);
 *   3. приложение запускается по тому же протоколу, что и term: WM создаёт
 *      окно в таблице WINS, выделяет слот поверхности и вызывает
 *      abi_exec(exe, {"exe", "<slot>", 0}). Клиент находит своё окно по
 *      номеру слота (см. programs/term/main.c).
 */

#ifndef VITA_DESK_H
#define VITA_DESK_H

#include "gfx.h"
#include "gfxconf.h"

#define WIN_ICON_TERM     1u
#define WIN_ICON_FILES    2u
#define WIN_ICON_SHUTDOWN 3u
#define WIN_ICON_REBOOT   4u
#define WIN_ICON_EDITOR   5u
#define WIN_ICON_DOOM     6u
#define WIN_ICON_SETTINGS 7u
#define WIN_ICON_SHORTCUTS 8u
#define WIN_ICON_VIEWER   9u
#define WIN_ICON_OPENTESTER 10u
#define WIN_ICON_OPENWITH   11u

#define DESK_APP_FLAG_HIDDEN   1u
#define DESK_APP_FLAG_OPENABLE 2u

#define DESK_APPS(X) \
    X(TERM, WIN_KIND_TERM, "term", "Terminal", WIN_ICON_TERM, 760, 540, 0) \
    X(FILES, WIN_KIND_FILES, "files", "Files", WIN_ICON_FILES, 720, 520, 0) \
    X(BROWSER, WIN_KIND_BROWSER, "browser", "Browser", WIN_ICON_BROWSER, 900, 620, DESK_APP_FLAG_OPENABLE) \
    X(EDITOR, WIN_KIND_EDITOR, "vitawm", "VITAWM", WIN_ICON_EDITOR, 860, 580, DESK_APP_FLAG_OPENABLE) \
    X(DOOM, WIN_KIND_DOOM, "doom", "DOOM", WIN_ICON_DOOM, 640, 500, 0) \
    X(SETTINGS, WIN_KIND_SETTINGS, "settings", "Settings", WIN_ICON_SETTINGS, 820, 560, 0) \
    X(SHORTCUTS, WIN_KIND_SHORTCUTS, "shortcuts", "Shortcuts", WIN_ICON_SHORTCUTS, 720, 470, 0) \
    X(VIEWER, WIN_KIND_VIEWER, "viewer", "Viewer", WIN_ICON_VIEWER, 820, 560, DESK_APP_FLAG_OPENABLE) \
    X(PLAYER, WIN_KIND_PLAYER, "player", "Player", WIN_ICON_PLAYER, 500, 240, DESK_APP_FLAG_OPENABLE) \
    X(OPENTESTER, WIN_KIND_OPENTESTER, "opentester", "OpenTester", WIN_ICON_OPENTESTER, 560, 360, DESK_APP_FLAG_OPENABLE) \
    X(OPENWITH, WIN_KIND_OPENWITH, "openwith", "Open With", WIN_ICON_OPENWITH, 460, 400, DESK_APP_FLAG_HIDDEN)

#define DESK_APP_ENUM(id, kind, exe, name, icon, dw, dh, flags) DESK_APP_##id##_INDEX,
enum {
    DESK_APPS(DESK_APP_ENUM)
    DESK_APP_COUNT
};
#undef DESK_APP_ENUM

struct desk_app {
    unsigned int kind;
    const char *exe;
    const char *name;
    unsigned int icon;
    int w, h;
    unsigned int flags;
};

#define DESK_APP_ROW(id, kind, exe, name, icon, dw, dh, flags) \
    { kind, exe, name, icon, dw, dh, flags },
static const struct desk_app desk_apps[DESK_APP_COUNT] = {
    DESK_APPS(DESK_APP_ROW)
};
#undef DESK_APP_ROW

static const struct desk_app *desk_app_by_kind(unsigned int kind) {
    int i;
    for (i = 0; i < DESK_APP_COUNT; i++)
        if (desk_apps[i].kind == kind)
            return &desk_apps[i];
    return 0;
}

static int desk_app_index_by_exe(const char *exe) {
    int i;
    if (!exe || !exe[0])
        return -1;
    for (i = 0; i < DESK_APP_COUNT; i++) {
        const char *a = desk_apps[i].exe;
        int k = 0;
        while (a[k] && a[k] == exe[k])
            k++;
        if (a[k] == 0 && exe[k] == 0)
            return i;
    }
    return -1;
}

static const struct desk_app *desk_app_by_exe(const char *exe) {
    int i = desk_app_index_by_exe(exe);
    return i >= 0 ? &desk_apps[i] : 0;
}

/* Размер окна приложения по умолчанию с учётом /etc/gfx.conf. */
static int desk_app_width(int idx) {
    if (idx == DESK_APP_FILES_INDEX)
        return gfx_cfg.files_w;
    if (idx == DESK_APP_EDITOR_INDEX)
        return gfx_cfg.editor_w;
    if (idx == DESK_APP_VIEWER_INDEX)
        return gfx_cfg.viewer_w;
    if (idx == DESK_APP_PLAYER_INDEX)
        return gfx_cfg.player_w;
    return desk_apps[idx].w;
}

static int desk_app_height(int idx) {
    if (idx == DESK_APP_FILES_INDEX)
        return gfx_cfg.files_h;
    if (idx == DESK_APP_EDITOR_INDEX)
        return gfx_cfg.editor_h;
    if (idx == DESK_APP_VIEWER_INDEX)
        return gfx_cfg.viewer_h;
    if (idx == DESK_APP_PLAYER_INDEX)
        return gfx_cfg.player_h;
    return desk_apps[idx].h;
}

/* Установленные графические приложения: реестр выше — это каталог, а
 * реально показываем только те, чей exe есть в /bin. Так оболочка не
 * зависит от term и переживает установку без него. */
static unsigned int desk_installed_mask_cache;
static int desk_installed_mask_ready;

static int desk_file_exists(const char *path) {
    static char dummy;
    return abi_vfs_read(path, &dummy, 0) >= 0;
}

static unsigned int desk_installed_mask(void) {
    int i;
    if (desk_installed_mask_ready)
        return desk_installed_mask_cache;
    desk_installed_mask_cache = 0;
    for (i = 0; i < DESK_APP_COUNT; i++) {
        char path[64];
        const char *s = desk_apps[i].exe;
        int n = 0;
        const char *pfx = "/bin/";
        while (pfx[n] && n < (int)sizeof(path) - 1) {
            path[n] = pfx[n];
            n++;
        }
        while (*s && n < (int)sizeof(path) - 1)
            path[n++] = *s++;
        path[n] = 0;
        if (desk_file_exists(path))
            desk_installed_mask_cache |= (1u << i);
    }
    desk_installed_mask_ready = 1;
    return desk_installed_mask_cache;
}

static int desk_app_available(int idx) {
    if (idx < 0 || idx >= DESK_APP_COUNT)
        return 0;
    return (desk_installed_mask() >> idx) & 1u;
}

static int desk_app_visible(int idx) {
    if (!desk_app_available(idx))
        return 0;
    return (desk_apps[idx].flags & DESK_APP_FLAG_HIDDEN) == 0;
}

static int desk_app_count_available(void) {
    int i, n = 0;
    for (i = 0; i < DESK_APP_COUNT; i++)
        if (desk_app_visible(i))
            n++;
    return n;
}

/* Порядковый номер доступной иконки/пункта меню (пропуская отсутствующие
 * и скрытые приложения). -1 — приложение не установлено/скрыто. */
static int desk_app_ordinal(int idx) {
    int i, ord = 0;
    if (!desk_app_visible(idx))
        return -1;
    for (i = 0; i < idx; i++)
        if (desk_app_visible(i))
            ord++;
    return ord;
}

/* ─── Панель задач (внизу экрана) ───────────────────────────────────────── */
#define DESK_TASKBAR_H    (gfx_cfg.taskbar_h)
#define DESK_START_X      (gfx_cfg.start_x)
#define DESK_START_MARGIN (gfx_cfg.start_margin)
#define DESK_START_W      (gfx_cfg.start_w)
#define DESK_START_H      (gfx_cfg.start_h)
#define DESK_TRAY_W       (gfx_cfg.tray_w)
#define DESK_TRAY_MARGIN  (gfx_cfg.tray_margin)
#define DESK_TASK_X       (gfx_cfg.task_x)
#define DESK_TASK_GAP     (gfx_cfg.task_gap)
#define DESK_TASK_MAX_W   (gfx_cfg.task_max_w)
#define DESK_TASK_Y_OFF   (gfx_cfg.task_y_off)
#define DESK_TASK_H       (gfx_cfg.task_h)

/* ─── Рабочий стол ──────────────────────────────────────────────────────── */
#define DESK_ICON_X     (gfx_cfg.icon_x)
#define DESK_ICON_Y     (gfx_cfg.icon_y)
#define DESK_ICON_W     (gfx_cfg.icon_w)
#define DESK_ICON_H     (gfx_cfg.icon_h)
#define DESK_ICON_PITCH (gfx_cfg.icon_pitch)

/* ─── Меню Пуск ─────────────────────────────────────────────────────────── */
#define DESK_MENU_W       (gfx_cfg.menu_w)
#define DESK_MENU_STRIP   (gfx_cfg.menu_strip)
#define DESK_MENU_PAD     (gfx_cfg.menu_pad)
#define DESK_MENU_ITEM_H  (gfx_cfg.menu_item_h)
#define DESK_MENU_SEP_H   (gfx_cfg.menu_sep_h)
#define DESK_MENU_POWER_COUNT 2
#define DESK_MENU_MIN_H   (gfx_cfg.menu_min_h)

/* Пункты питания внизу меню Start — не приложения, а команды оболочки. */
#define DESK_MENU_POWER_SHUTDOWN DESK_APP_COUNT
#define DESK_MENU_POWER_REBOOT   (DESK_APP_COUNT + 1)

static int desk_menu_height(void) {
    int raw = DESK_MENU_PAD * 2 +
              (desk_app_count_available() + DESK_MENU_POWER_COUNT) *
                  DESK_MENU_ITEM_H +
              DESK_MENU_SEP_H;
    return raw < DESK_MENU_MIN_H ? DESK_MENU_MIN_H : raw;
}
#define DESK_MENU_H (desk_menu_height())

/* ─── Кнопки заголовка окна ─────────────────────────────────────────────── */
#define WIN_BTN_W 16
#define WIN_BTN_H 14
#define WIN_BTN_RIGHT 2
#define WIN_BTN_GAP 2
#define WIN_BTN_X_CLOSE(win) ((win)->x + (int)(win)->w - WIN_BTN_RIGHT - WIN_BTN_W)
#define WIN_BTN_X_MAX(win)   (WIN_BTN_X_CLOSE(win) - (WIN_BTN_W + WIN_BTN_GAP))
#define WIN_BTN_X_MIN(win)   (WIN_BTN_X_MAX(win) - (WIN_BTN_W + WIN_BTN_GAP))
#define WIN_BTN_Y(win)       ((win)->y + (WIN_TITLE_H - WIN_BTN_H) / 2)

static int desk_win_open(const volatile struct gfx_win *w) {
    return w->magic == WIN_MAGIC && w->state != WIN_FREE;
}

static int desk_win_visible(const volatile struct gfx_win *w) {
    return desk_win_open(w) && (w->flags & WIN_VISIBLE) &&
           !(w->flags & WIN_MINIMIZED);
}

static int desk_taskbar_y(int screen_h) {
    return screen_h - DESK_TASKBAR_H;
}

static int desk_start_y(int screen_h) {
    return screen_h - DESK_TASKBAR_H + DESK_START_MARGIN;
}

#define DESK_TRAY_ICON_BOX 24
#define DESK_TRAY_POPUP_W 220
#define DESK_TRAY_POPUP_H 78
#define DESK_TRAY_SLIDER_X 14
#define DESK_TRAY_SLIDER_TRACK_Y 44
#define DESK_TRAY_SLIDER_TRACK_H 6
#define DESK_TRAY_SLIDER_HIT_Y 30
#define DESK_TRAY_SLIDER_HIT_H 32

static int desk_tray_icon_count(void) {
    int i, n = 0;
    for (i = 0; i < TRAY_MAX; i++)
        if (UI->tray[i].used)
            n++;
    return n;
}

static int desk_tray_icons_block_w(int n) {
    return n > 0 ? n * DESK_TRAY_ICON_BOX + 4 : 0;
}

static int desk_tray_w(void) {
    return (gfx_cfg.show_clock ? DESK_TRAY_W : 0) +
           desk_tray_icons_block_w(desk_tray_icon_count());
}

static int desk_clock_x_at(int icon_count, int screen_w) {
    return screen_w - DESK_TRAY_MARGIN - DESK_TRAY_W -
           desk_tray_icons_block_w(icon_count);
}

static int desk_tray_icons_x0_at(int icon_count, int screen_w) {
    return screen_w - DESK_TRAY_MARGIN -
           desk_tray_icons_block_w(icon_count) + 4;
}

static void desk_tray_icon_rect_at(int idx, int count, int screen_w,
                                   int screen_h, int *x, int *y,
                                   int *w, int *h) {
    *x = desk_tray_icons_x0_at(count, screen_w) + idx * DESK_TRAY_ICON_BOX;
    *y = desk_taskbar_y(screen_h) + DESK_TASK_Y_OFF;
    *w = DESK_TRAY_ICON_BOX;
    *h = DESK_TASK_H;
}

static int desk_tray_hit(int screen_w, int screen_h, int x, int y) {
    int i, idx = 0, n = desk_tray_icon_count();
    for (i = 0; i < TRAY_MAX; i++) {
        int bx, by, bw, bh;
        if (!UI->tray[i].used)
            continue;
        desk_tray_icon_rect_at(idx, n, screen_w, screen_h, &bx, &by, &bw, &bh);
        if (x >= bx && x < bx + bw && y >= by && y < by + bh)
            return i;
        idx++;
    }
    return -1;
}

static void desk_tray_popup_rect_at(int idx, int count, int screen_w,
                                    int screen_h, int *px, int *py) {
    int bx, by, bw, bh;
    desk_tray_icon_rect_at(idx, count, screen_w, screen_h, &bx, &by, &bw, &bh);
    *px = bx + bw / 2 - DESK_TRAY_POPUP_W / 2;
    if (*px < 4)
        *px = 4;
    if (*px + DESK_TRAY_POPUP_W > screen_w - 4)
        *px = screen_w - 4 - DESK_TRAY_POPUP_W;
    *py = desk_taskbar_y(screen_h) - DESK_TRAY_POPUP_H - 4;
    if (*py < 4)
        *py = 4;
}

static int desk_tray_slider_hit(int px, int py, int x, int y) {
    int tx = px + DESK_TRAY_SLIDER_X;
    int tw = DESK_TRAY_POPUP_W - 2 * DESK_TRAY_SLIDER_X;
    return x >= tx - 6 && x < tx + tw + 6 &&
           y >= py + DESK_TRAY_SLIDER_HIT_Y &&
           y < py + DESK_TRAY_SLIDER_HIT_Y + DESK_TRAY_SLIDER_HIT_H;
}

static int desk_tray_slider_value(int value_min, int value_max,
                                  int px, int x) {
    int tx = px + DESK_TRAY_SLIDER_X;
    int tw = DESK_TRAY_POPUP_W - 2 * DESK_TRAY_SLIDER_X;
    int span = tw - 1;
    int rel;
    if (value_max <= value_min)
        return value_min;
    if (span < 1)
        span = 1;
    rel = x - tx;
    if (rel < 0)
        rel = 0;
    if (rel > span)
        rel = span;
    return value_min + (value_max - value_min) * rel / span;
}

static int desk_task_btn_w(int n, int screen_w) {
    int avail = screen_w - DESK_TASK_X - desk_tray_w() - DESK_TRAY_MARGIN - 4;
    int fit;
    if (n <= 0)
        return DESK_TASK_MAX_W;
    fit = (avail - (n - 1) * DESK_TASK_GAP) / n;
    if (fit > DESK_TASK_MAX_W)
        fit = DESK_TASK_MAX_W;
    if (fit < 40)
        fit = 40;
    return fit;
}

static int desk_task_btn_x(int idx, int n, int screen_w) {
    return DESK_TASK_X + idx * (desk_task_btn_w(n, screen_w) + DESK_TASK_GAP);
}

static int desk_menu_x(void) {
    return DESK_START_X;
}

static int desk_menu_y(int screen_h) {
    return screen_h - DESK_TASKBAR_H - DESK_MENU_H;
}

static int desk_menu_item_y(int screen_h, int idx) {
    return desk_menu_y(screen_h) + DESK_MENU_PAD + idx * DESK_MENU_ITEM_H;
}

static int desk_menu_power_y(int screen_h, int pidx) {
    return desk_menu_y(screen_h) + DESK_MENU_H - DESK_MENU_PAD -
           DESK_MENU_POWER_COUNT * DESK_MENU_ITEM_H +
           pidx * DESK_MENU_ITEM_H;
}

static int desk_menu_sep_y(int screen_h) {
    return desk_menu_power_y(screen_h, 0) - DESK_MENU_SEP_H / 2;
}

static int desk_menu_hit(int screen_h, int x, int y) {
    int i, ord = 0, mx = desk_menu_x();
    if (x < mx + DESK_MENU_STRIP || x >= mx + DESK_MENU_W)
        return -1;
    for (i = 0; i < DESK_APP_COUNT; i++) {
        int iy;
        if (!desk_app_visible(i))
            continue;
        iy = desk_menu_item_y(screen_h, ord);
        ord++;
        if (y >= iy && y < iy + DESK_MENU_ITEM_H)
            return i;
    }
    for (i = 0; i < DESK_MENU_POWER_COUNT; i++) {
        int iy = desk_menu_power_y(screen_h, i);
        if (y >= iy && y < iy + DESK_MENU_ITEM_H)
            return DESK_MENU_POWER_SHUTDOWN + i;
    }
    return -1;
}

static int desk_icon_y(int ordinal) {
    return DESK_ICON_Y + ordinal * DESK_ICON_PITCH;
}

static int desk_icon_hit(int x, int y) {
    int i, ord = 0;
    if (!gfx_cfg.show_icons)
        return -1;
    for (i = 0; i < DESK_APP_COUNT; i++) {
        int iy;
        if (!desk_app_visible(i))
            continue;
        iy = desk_icon_y(ord);
        ord++;
        if (x >= DESK_ICON_X && x < DESK_ICON_X + DESK_ICON_W &&
            y >= iy && y < iy + DESK_ICON_H)
            return i;
    }
    return -1;
}

#endif /* VITA_DESK_H */
