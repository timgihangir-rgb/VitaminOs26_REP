/* programs/wm/main.c — менеджер окон VitaminOS26.
 *
 * Политика окон: кто в фокусе, кто выше, перетаскивание за заголовок,
 * закрытие по [x] и кнопка Terminal на верхней панели. Ничего не рисует —
 * кадр принадлежит композитору (/bin/gfxsrv): WM меняет общую таблицу окон,
 * а сервер перерисовывает её.
 *
 * Терминал — обычный клиент: WM создаёт ему запись в таблице и запускает
 * /bin/term, передав номер слота поверхности.
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"

#define MAX_TITLE 31

static int drag = -1;
static int drag_dx, drag_dy;
static unsigned int z_top = 10;
static unsigned int last_seq = 0;
static unsigned int prev_buttons = 0;

static int in(int x, int y, int rx, int ry, int rw, int rh) {
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void set_title(struct gfx_win *w, const char *s) {
    int i;
    for (i = 0; i < MAX_TITLE && s[i]; i++)
        w->title[i] = s[i];
    w->title[i] = 0;
}

static void focus(struct gfx_win *w) {
    int i;
    for (i = 0; i < MAX_WIN; i++)
        if (WINS[i].magic == WIN_MAGIC)
            WINS[i].flags &= ~WIN_FOCUSED;
    w->flags |= WIN_FOCUSED;
    w->z = ++z_top;
}

static int find_terminal(void) {
    int i;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        if (w->magic == WIN_MAGIC && w->state != WIN_FREE &&
            w->kind == WIN_KIND_TERM)
            return i;
    }
    return -1;
}

/* Свободный слот поверхности. */
static int free_slot(void) {
    int slot;
    for (slot = 0; slot < (int)POOL->slots; slot++) {
        int used = 0, i;
        for (i = 0; i < MAX_WIN; i++)
            if (WINS[i].magic == WIN_MAGIC && WINS[i].state != WIN_FREE &&
                WINS[i].slot == (unsigned int)slot)
                used = 1;
        if (!used)
            return slot;
    }
    return -1;
}

static void open_terminal(void) {
    int i, slot;
    struct gfx_win *w = 0;
    char slot_str[4];
    const char *args[3];
    int x, y, ww, wh;

    i = find_terminal();
    if (i >= 0) {
        focus(&WINS[i]);
        return;
    }

    slot = free_slot();
    if (slot < 0)
        return;
    for (i = 0; i < MAX_WIN; i++) {
        if (WINS[i].magic != WIN_MAGIC || WINS[i].state == WIN_FREE) {
            w = &WINS[i];
            break;
        }
    }
    if (!w)
        return;

    ww = 760;
    wh = 540;
    if (ww > (int)FBINFO->width - 40)
        ww = (int)FBINFO->width - 40;
    if (wh > (int)FBINFO->height - DESK_TOPBAR - 40)
        wh = (int)FBINFO->height - DESK_TOPBAR - 40;
    x = ((int)FBINFO->width - ww) / 2;
    y = DESK_TOPBAR + ((int)FBINFO->height - DESK_TOPBAR - wh) / 2;

    w->magic = WIN_MAGIC;
    w->kind = WIN_KIND_TERM;
    w->id = (unsigned int)(i + 1);
    w->x = x;
    w->y = y;
    w->w = (unsigned int)ww;
    w->h = (unsigned int)wh;
    w->z = ++z_top;
    w->pid = 0;
    w->slot = (unsigned int)slot;
    w->flags = WIN_VISIBLE | WIN_FOCUSED;
    w->dirty = 1;
    /* Прямоугольник повреждений чистый: слот мог принадлежать другому окну,
     * и его старый rect заставил бы композитор блитить не всё окно. */
    w->dmg_x = 0;
    w->dmg_y = 0;
    w->dmg_w = 0;
    w->dmg_h = 0;
    w->close_req = 0;
    w->state = WIN_READY;
    set_title(w, "Terminal");

    for (i = 0; i < MAX_WIN; i++)
        if (WINS[i].magic == WIN_MAGIC && &WINS[i] != w)
            WINS[i].flags &= ~WIN_FOCUSED;

    slot_str[0] = (char)('0' + (slot % 10));
    slot_str[1] = 0;
    args[0] = "term";
    args[1] = slot_str;
    args[2] = 0;
    if (abi_exec("term", 2, args) <= 0) {
        w->magic = 0;
        w->kind = 0;
        w->state = WIN_FREE;
        w->dirty++;
    }
}

static void close_window(struct gfx_win *w) {
    if (w->pid > 0)
        abi_kill(w->pid);
    w->magic = 0;
    w->kind = 0;
    w->state = WIN_FREE;
    w->dmg_w = 0;
    w->dmg_h = 0;
    w->dirty++;
    drag = -1;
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

static void on_press(int x, int y) {
    int i;
    struct gfx_win *top = 0;

    /* Кнопка Terminal на панели. */
    if (in(x, y, DESK_BTN_X, DESK_BTN_Y, DESK_BTN_W, DESK_BTN_H)) {
        open_terminal();
        return;
    }

    /* Сверху вниз: первое окно под курсором и есть цель клика. */
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        if (w->magic != WIN_MAGIC || w->state == WIN_FREE)
            continue;
        if (!(w->flags & WIN_VISIBLE))
            continue;
        if (!in(x, y, w->x, w->y, (int)w->w, (int)w->h))
            continue;
        if (!top || w->z > top->z)
            top = w;
    }
    if (!top)
        return;

    focus(top);

    if (in(x, y, top->x + (int)top->w - 18, top->y + 7, 10, 10)) {
        close_window(top);
        return;
    }
    if (in(x, y, top->x, top->y, (int)top->w, WIN_TITLE_H)) {
        drag = (int)(top - WINS);
        drag_dx = x - top->x;
        drag_dy = y - top->y;
    }
}

static void drag_move(int x, int y) {
    struct gfx_win *w;
    int nx, ny, limit;
    if (drag < 0)
        return;
    w = &WINS[drag];
    if (w->magic != WIN_MAGIC || w->state == WIN_FREE) {
        drag = -1;
        return;
    }
    nx = x - drag_dx;
    ny = y - drag_dy;
    if (nx < 0) nx = 0;
    limit = (int)FBINFO->width - (int)w->w;
    if (nx > limit) nx = limit;
    if (ny < DESK_TOPBAR) ny = DESK_TOPBAR;
    limit = (int)FBINFO->height - (int)w->h;
    if (ny > limit) ny = limit;
    if (nx != w->x || ny != w->y) {
        w->x = nx;
        w->y = ny;
        w->dirty++;
    }
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    (void)argc; (void)argv; (void)vga_offset;

    /* Ждём, пока композитор и ядро подготовят общую область. */
    while (MOUSE->magic != MOUSE_MAGIC || FBINFO->width == 0)
        abi_sleep(abi_ticks() + 1);

    open_terminal();

    for (;;) {
        struct gfx_mouse *m = MOUSE;
        int i;

        if (m->magic == MOUSE_MAGIC && m->seq != last_seq) {
            unsigned int b = m->buttons;
            last_seq = m->seq;
            if ((b & MOUSE_LEFT) && !(prev_buttons & MOUSE_LEFT))
                on_press(m->x, m->y);
            if (b & MOUSE_LEFT) {
                if (drag >= 0)
                    drag_move(m->x, m->y);
            } else {
                drag = -1;
            }
            prev_buttons = b;
        }

        /* Клиент попросил закрыться сам (`exit` в терминале) или умер. */
        for (i = 0; i < MAX_WIN; i++) {
            struct gfx_win *w = &WINS[i];
            if (w->magic != WIN_MAGIC || w->state == WIN_FREE)
                continue;
            if (w->close_req) {
                close_window(w);
                continue;
            }
            if (w->pid && !alive(w->pid) && w->pid != (unsigned int)abi_getpid()) {
                abi_reap(w->pid);
                w->magic = 0;
                w->state = WIN_FREE;
                w->dmg_w = 0;
                w->dmg_h = 0;
                w->dirty++;
            }
        }
        abi_sleep(abi_ticks() + 1);
    }
}
