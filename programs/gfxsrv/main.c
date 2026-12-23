/* programs/gfxsrv/main.c — графический сервер VitaminOS26.
 *
 * Композитор рабочего стола. Владеет экраном: заливает тёмно-зелёный фон,
 * рисует верхнюю панель, рамки/заголовки окон и копирует содержимое их
 * разделяемых поверхностей. Сами окна — отдельные процессы (терминал,
 * менеджер окон); сервер только показывает то, что они положили в память.
 *
 * Мышь читается из общей области, которую обновляет драйвер ядра. Курсор
 * рисуется поверх готового кадра с сохранением пикселей под ним, поэтому
 * движение мыши не требует полной перерисовки.
 *
 * Скорость и стабильность держатся на трёх вещах:
 *
 *  1. Клип-прямоугольник. Любая операция рисования пересекается с областью,
 *     которую мы сейчас обновляем, — поэтому кадр можно перерисовывать
 *     частично и не бояться вылезти за её границы.
 *  2. Повреждения (damage). При изменении раскладки (перетаскивание, фокус,
 *     открытие/закрытие) рисуется только объединение старого и нового
 *     положения изменившихся окна, а не весь экран 1280x800. Содержимое
 *     клиента блится по его собственному прямоугольнику изменений (dmg_*),
 *     поэтому набор текста обходится одной строкой поверхности.
 *  3. Сон только без работы: если за время кадра пришли новые события,
 *     следующий проход начинается сразу, не дожидаясь тика таймера.
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"

#define CURSOR_W 12
#define CURSOR_H 16
/* Тень рисуется на пиксель вокруг стрелки, поэтому сохранять надо шире. */
#define CURSOR_SW (CURSOR_W + 2)
#define CURSOR_SH (CURSOR_H + 2)

static int screen_w, screen_h;
static unsigned int cursor_save[CURSOR_SW * CURSOR_SH];
static int cursor_valid = 0;
/* Курсор надо нарисовать на этом проходе (после кадра или движения мыши).
 * Отдельный флаг от cursor_valid: если мышь ещё не опубликована, отрисовка
 * неудачна, но крутиться вхолостую всё равно нельзя. */
static int cursor_pending = 0;
static int cursor_x = -100, cursor_y = -100;

/* ─── Кадр ─────────────────────────────────────────────────────────────── */
static unsigned int *fb;
static int pitch_px;

/* ─── Клип ───────────────────────────────────────────────────────────────
 * Область экрана, которую мы сейчас перерисовываем: [x0,x1) x [y0,y1).
 * Задаётся на время compose_region и ограничивает все операции рисования,
 * включая текст и блит поверхностей. */
static int clip_x0, clip_y0, clip_x1, clip_y1;

static void clip_full(void) {
    clip_x0 = 0;
    clip_y0 = 0;
    clip_x1 = screen_w;
    clip_y1 = screen_h;
}

static int clip_hit(int x, int y, int w, int h) {
    return w > 0 && h > 0 && x < clip_x1 && x + w > clip_x0 &&
           y < clip_y1 && y + h > clip_y0;
}

static void cursor_restore(void);

static void px(int x, int y, unsigned int c) {
    if (x < clip_x0 || y < clip_y0 || x >= clip_x1 || y >= clip_y1)
        return;
    if (x < 0 || y < 0 || x >= screen_w || y >= screen_h)
        return;
    fb[(unsigned)y * pitch_px + (unsigned)x] = c;
}

static void fill(int x, int y, int w, int h, unsigned int c) {
    int yy, xx;
    if (w <= 0 || h <= 0)
        return;
    /* Пересечение с экраном и с областью кадра. */
    if (x < clip_x0) { w += clip_x0 - x; x = clip_x0; }
    if (y < clip_y0) { h += clip_y0 - y; y = clip_y0; }
    if (x + w > clip_x1) w = clip_x1 - x;
    if (y + h > clip_y1) h = clip_y1 - y;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > screen_w) w = screen_w - x;
    if (y + h > screen_h) h = screen_h - y;
    if (w <= 0 || h <= 0)
        return;
    for (yy = 0; yy < h; yy++) {
        unsigned int *row = fb + (unsigned)(y + yy) * pitch_px + (unsigned)x;
        for (xx = 0; xx < w; xx++)
            row[xx] = c;
    }
}

static void hline(int x, int y, int w, unsigned int c) { fill(x, y, w, 1, c); }
static void vline(int x, int y, int h, unsigned int c) { fill(x, y, 1, h, c); }

/* Один глиф 8x16 в кадр с клипом: строка пишется по указателю целиком,
 * если целиком лежит в области, иначе — пиксель за пикселем с проверкой. */
static void glyph(int x, int y, unsigned char ch, unsigned int fg,
                  unsigned int bg) {
    int gx, gy;
    unsigned char bits;
    if (!clip_hit(x, y, 8, 16))
        return;
    if (!gfx_font_ready)
        gfx_font_load();
    for (gy = 0; gy < 16; gy++) {
        int dy = y + gy;
        unsigned int *row;
        if (dy < clip_y0 || dy >= clip_y1)
            continue;
        bits = gfx_font_ready ? gfx_font[(unsigned)ch * 16 + (unsigned)gy] : 0;
        row = fb + (unsigned)dy * pitch_px + (unsigned)x;
        if (x >= clip_x0 && x + 8 <= clip_x1) {
            for (gx = 0; gx < 8; gx++)
                row[gx] = ((bits >> (7 - gx)) & 1) ? fg : bg;
        } else {
            for (gx = 0; gx < 8; gx++) {
                int dx = x + gx;
                if (dx < clip_x0 || dx >= clip_x1)
                    continue;
                row[gx] = ((bits >> (7 - gx)) & 1) ? fg : bg;
            }
        }
    }
}

static void text(int x, int y, const char *s, unsigned int fg, unsigned int bg) {
    while (*s) {
        glyph(x, y, (unsigned char)*s, fg, bg);
        x += 8;
        s++;
    }
}

/* Копирование поверхности окна в кадр: только видимая часть и только то, что
 * попало в прямоугольник изменений (координаты поверхности слота).
 * rw/rh <= 0 — менять клиентскую область целиком. */
static void blit_window(struct gfx_win *w, int rx, int ry, int rw, int rh) {
    struct gfx_surface src = gfx_surface_for(w->slot);
    int body_h = (int)w->h - WIN_TITLE_H;
    int sx0, sy0, sx1, sy1, x0, y0, x1, y1, row;

    if (!src.px || body_h <= 0 || (int)w->w <= 0)
        return;
    if (rw <= 0 || rh <= 0) {
        rx = 0;
        ry = 0;
        rw = (int)w->w;
        rh = body_h;
    }
    sx0 = rx;
    sy0 = ry;
    sx1 = rx + rw;
    sy1 = ry + rh;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > src.w) sx1 = src.w;
    if (sy1 > src.h) sy1 = src.h;
    if (sx1 > (int)w->w) sx1 = (int)w->w;
    if (sy1 > body_h) sy1 = body_h;
    if (sx0 >= sx1 || sy0 >= sy1)
        return;

    /* Экранные координаты: поверхность лежит под заголовком окна. */
    x0 = w->x + sx0;
    y0 = w->y + WIN_TITLE_H + sy0;
    x1 = w->x + sx1;
    y1 = w->y + WIN_TITLE_H + sy1;
    if (x0 < clip_x0) x0 = clip_x0;
    if (y0 < clip_y0) y0 = clip_y0;
    if (x1 > clip_x1) x1 = clip_x1;
    if (y1 > clip_y1) y1 = clip_y1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > screen_w) x1 = screen_w;
    if (y1 > screen_h) y1 = screen_h;
    if (x0 >= x1 || y0 >= y1)
        return;

    for (row = y0; row < y1; row++) {
        unsigned int *dst = fb + (unsigned)row * pitch_px + (unsigned)x0;
        unsigned int *sp = src.px +
            (unsigned)(row - w->y - WIN_TITLE_H) * src.stride +
            (unsigned)(x0 - w->x);
        int n = x1 - x0;
        int i;
        for (i = 0; i < n; i++)
            dst[i] = sp[i];
    }
}

static void draw_topbar(void) {
    int i, term_focused = 0;
    unsigned int btn_bg, btn_fg;
    fill(0, 0, screen_w, DESK_TOPBAR, C_PANEL);
    hline(0, DESK_TOPBAR - 1, screen_w, C_ACCENT_D);
    /* Точка-индикатор и название системы. */
    fill(10, 10, 8, 8, C_ACCENT);
    text(26, 6, "VITAMIN OS 26", C_TEXT, C_PANEL);

    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        if (w->magic != WIN_MAGIC || w->state == WIN_FREE)
            continue;
        if (w->kind == WIN_KIND_TERM && (w->flags & WIN_FOCUSED))
            term_focused = 1;
    }
    /* Кнопка Terminal рисуется всегда, даже когда окно закрыто: иначе
     * закрытие единственного терминала делало рабочий стол тупиковым. */
    btn_bg = term_focused ? C_ACCENT_D : C_PANEL2;
    btn_fg = term_focused ? C_TEXT : C_DIM;
    fill(DESK_BTN_X, DESK_BTN_Y, DESK_BTN_W, DESK_BTN_H, btn_bg);
    text(DESK_BTN_X + 8, DESK_BTN_Y + 2, "Terminal", btn_fg, btn_bg);

    text(screen_w - 170, 6, "desktop session", C_DIM, C_PANEL);
}

static void draw_close_button(struct gfx_win *w) {
    int x = w->x + (int)w->w - 18;
    int y = w->y + 7;
    unsigned int c = (w->flags & WIN_FOCUSED) ? C_TEXT : C_DIM;
    int i;
    fill(x, y, 10, 10, (w->flags & WIN_FOCUSED) ? C_ACCENT_D : C_TITLE);
    for (i = 0; i < 5; i++) {
        px(x + 2 + i, y + 2 + i, c);
        px(x + 6 - i, y + 2 + i, c);
    }
}

static void draw_window(struct gfx_win *w) {
    unsigned int border = (w->flags & WIN_FOCUSED) ? C_ACCENT : C_BORDER;
    unsigned int title = (w->flags & WIN_FOCUSED) ? C_TITLE_A : C_TITLE;

    /* Тень: два слоя, чтобы окна читались на тёмном фоне. Заливаются только
     * видимые полосы — окно всё равно закрывает остальное, а полная заливка
     * двух прямоугольников на каждую перерисовку стоила дороже всего кадра.
     * Всё, что вне текущей области кадра, fill() отбрасывает сам. */
    fill(w->x + 6, w->y + (int)w->h, (int)w->w, 6, C_DESK_D);
    fill(w->x + (int)w->w, w->y + 6, 6, (int)w->h, C_DESK_D);
    fill(w->x + 3, w->y + (int)w->h, (int)w->w, 3, C_BLACK);
    fill(w->x + (int)w->w, w->y + 3, 3, (int)w->h, C_BLACK);

    /* Заголовок и рамка. Рамка рисуется четырьмя полосами, а не заливкой
     * всей площади: иначе на медленной перерисовке окно успевает мигнуть
     * сплошным светло-зелёным прямоугольником. */
    fill(w->x - 1, w->y - 1, (int)w->w + 2, 1, border);
    fill(w->x - 1, w->y + (int)w->h, (int)w->w + 2, 1, border);
    fill(w->x - 1, w->y, 1, (int)w->h, border);
    fill(w->x + (int)w->w, w->y, 1, (int)w->h, border);
    fill(w->x, w->y, (int)w->w, WIN_TITLE_H, title);
    hline(w->x, w->y + WIN_TITLE_H - 1, (int)w->w,
          (w->flags & WIN_FOCUSED) ? C_ACCENT_D : C_BORDER);

    {
        char t[32];
        int n = 0;
        while (n < 31 && w->title[n]) {
            t[n] = w->title[n];
            n++;
        }
        t[n] = 0;
        text(w->x + 10, w->y + 4, t,
             (w->flags & WIN_FOCUSED) ? C_TEXT : C_DIM, title);
    }
    draw_close_button(w);

    blit_window(w, 0, 0, 0, 0);
}

/* Порядок отрисовки: по z, меньшие — ниже. */
static int visible_order(int *order) {
    int n = 0, i, j;

    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        if (w->magic == WIN_MAGIC && w->state != WIN_FREE &&
            (w->flags & WIN_VISIBLE))
            order[n++] = i;
    }
    for (i = 1; i < n; i++) {
        int v = order[i];
        j = i - 1;
        while (j >= 0 && WINS[order[j]].z > WINS[v].z) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = v;
    }
    return n;
}

static void draw_windows(void) {
    int order[MAX_WIN];
    int n = visible_order(order);
    int i;
    for (i = 0; i < n; i++)
        draw_window(&WINS[order[i]]);
}

/* Перерисовывает ровно прямоугольник (x, y, w, h): заливает его фоном и
 * заново рисует поверх панель и все окна — уже в границах этой области.
 * Так старое положение перетаскиваемого окна стирается, а новое и соседние
 * окна под ним перекрываются в правильном порядке z. */
static void compose_region(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > screen_w) w = screen_w - x;
    if (y + h > screen_h) h = screen_h - y;
    if (w <= 0 || h <= 0)
        return;

    /* Стираем нарисованный курсор ДО сужения области: его пиксели лежат
     * там, где мы сейчас перерисовываем, и без восстановления под ним
     * остался бы призрак. После кадра курсор рисуется заново. */
    clip_full();
    cursor_restore();

    clip_x0 = x;
    clip_y0 = y;
    clip_x1 = x + w;
    clip_y1 = y + h;

    fill(x, y, w, h, C_DESK);
    draw_topbar();
    draw_windows();

    clip_full();
    cursor_valid = 0;
    cursor_pending = 1;
}

static void compose(void) {
    compose_region(0, 0, screen_w, screen_h);
}

/* ─── Повреждения от смены раскладки ───────────────────────────────────── */

/* Снимок полей, по которым считается layout_sig: по ним же определяется,
 * какие окна изменились и куда рисовать. */
struct prev_win {
    unsigned int magic, state, z, flags, close_req, slot;
    int x, y;
    unsigned int w, h;
    unsigned char t0, t1;
};

static struct prev_win prev[MAX_WIN];

static void snapshot_prev(void) {
    int i;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        prev[i].magic = w->magic;
        prev[i].state = w->state;
        prev[i].z = w->z;
        prev[i].flags = w->flags;
        prev[i].close_req = w->close_req;
        prev[i].slot = w->slot;
        prev[i].x = w->x;
        prev[i].y = w->y;
        prev[i].w = w->w;
        prev[i].h = w->h;
        prev[i].t0 = (unsigned char)w->title[0];
        prev[i].t1 = (unsigned char)w->title[1];
    }
}

static void union_rect(int *x0, int *y0, int *x1, int *y1,
                       int x, int y, int w, int h) {
    if (w <= 0 || h <= 0)
        return;
    if (x < *x0) *x0 = x;
    if (y < *y0) *y0 = y;
    if (x + w > *x1) *x1 = x + w;
    if (y + h > *y1) *y1 = y + h;
}

/* Область, которую надо перерисовать из-за изменения раскладки: верхняя
 * панель (кнопка и подсветка фокуса) плюс старое и новое положение каждого
 * изменившегося окна — с запасом 8 пикселей на рамку и тень. */
static void damage_from_prev(int *d) {
    int x0 = 0, y0 = 0, x1 = screen_w, y1 = DESK_TOPBAR;
    int i;

    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        struct prev_win *p = &prev[i];
        int changed = (p->magic != w->magic) || (p->state != w->state) ||
                      (p->x != w->x) || (p->y != w->y) ||
                      (p->w != w->w) || (p->h != w->h) ||
                      (p->z != w->z) || (p->flags != w->flags) ||
                      (p->close_req != w->close_req) || (p->slot != w->slot) ||
                      (p->t0 != (unsigned char)w->title[0]) ||
                      (p->t1 != (unsigned char)w->title[1]);
        if (!changed)
            continue;
        if (p->magic == WIN_MAGIC && p->state != WIN_FREE)
            union_rect(&x0, &y0, &x1, &y1, p->x - 8, p->y - 8,
                       (int)p->w + 16, (int)p->h + 16);
        if (w->magic == WIN_MAGIC && w->state != WIN_FREE)
            union_rect(&x0, &y0, &x1, &y1, w->x - 8, w->y - 8,
                       (int)w->w + 16, (int)w->h + 16);
    }
    d[0] = x0;
    d[1] = y0;
    d[2] = x1 - x0;
    d[3] = y1 - y0;
}

/* Клиентская область окна целиком внутри прямоугольника? Тогда блит из
 * compose_region её уже обновил и флаг dirty можно погасить. */
static int body_inside(struct gfx_win *w, const int *r) {
    int x = w->x;
    int y = w->y + WIN_TITLE_H;
    int ww = (int)w->w;
    int hh = (int)w->h - WIN_TITLE_H;
    if (ww <= 0 || hh <= 0)
        return 0;
    return x >= r[0] && y >= r[1] && x + ww <= r[0] + r[2] &&
           y + hh <= r[1] + r[3];
}

/* Перекрывает ли окно `o` прямоугольник (x, y, w, h). */
static int rect_hit(int x, int y, int w, int h,
                    int rx, int ry, int rw, int rh) {
    return x < rx + rw && x + w > rx && y < ry + rh && y + h > ry;
}

/* Есть ли видимое окно выше `w`, закрывающее его клиентскую область. */
static int covered_above(struct gfx_win *w) {
    int i;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *o = &WINS[i];
        if (o == w || o->magic != WIN_MAGIC || o->state == WIN_FREE ||
            !(o->flags & WIN_VISIBLE) || o->z <= w->z)
            continue;
        if (rect_hit(o->x, o->y, (int)o->w, (int)o->h,
                     w->x, w->y + WIN_TITLE_H, (int)w->w,
                     (int)w->h - WIN_TITLE_H))
            return 1;
    }
    return 0;
}

/* ─── Курсор ───────────────────────────────────────────────────────────── */
static const char *arrow[CURSOR_H] = {
    "#...........",
    "##..........",
    "###.........",
    "####........",
    "#####.......",
    "######......",
    "#######.....",
    "########....",
    "#########...",
    "##########..",
    "###########",
    "############",
    "#########...",
    "#####.##....",
    "####...##...",
    "###.....##..",
};

static void cursor_restore(void) {
    int x, y;
    if (!cursor_valid)
        return;
    for (y = 0; y < CURSOR_SH; y++)
        for (x = 0; x < CURSOR_SW; x++)
            px(cursor_x - 1 + x, cursor_y - 1 + y,
               cursor_save[y * CURSOR_SW + x]);
    cursor_valid = 0;
}

static void cursor_draw(void) {
    struct gfx_mouse *m = MOUSE;
    int x, y, mx, my;
    if (m->magic != MOUSE_MAGIC)
        return;
    x = m->x;
    y = m->y;
    if (x == cursor_x && y == cursor_y && cursor_valid)
        return;
    cursor_restore();
    if (x < 0 || y < 0 || x >= screen_w || y >= screen_h)
        return;

    for (my = 0; my < CURSOR_SH; my++)
        for (mx = 0; mx < CURSOR_SW; mx++) {
            int sx = x - 1 + mx, sy = y - 1 + my;
            if (sx >= 0 && sy >= 0 && sx < screen_w && sy < screen_h)
                cursor_save[my * CURSOR_SW + mx] = fb[(unsigned)sy * pitch_px + (unsigned)sx];
            else
                cursor_save[my * CURSOR_SW + mx] = 0;
        }

    for (my = 0; my < CURSOR_H; my++) {
        for (mx = 0; mx < CURSOR_W; mx++) {
            if (arrow[my][mx] != '#')
                continue;
            px(x + mx - 1, y + my - 1, C_BLACK);
            px(x + mx + 1, y + my - 1, C_BLACK);
            px(x + mx - 1, y + my + 1, C_BLACK);
            px(x + mx + 1, y + my + 1, C_BLACK);
        }
    }
    for (my = 0; my < CURSOR_H; my++)
        for (mx = 0; mx < CURSOR_W; mx++)
            if (arrow[my][mx] == '#')
                px(x + mx, y + my, C_TEXT);
    cursor_x = x;
    cursor_y = y;
    cursor_valid = 1;
}

/* ─── Служебное ────────────────────────────────────────────────────────── */
static unsigned int mix(unsigned int h, unsigned int v) {
    h ^= v;
    h *= 16777619u;
    return h;
}

static unsigned int layout_sig(void) {
    unsigned int h = 2166136261u;
    int i;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        h = mix(h, w->magic);
        h = mix(h, w->state);
        h = mix(h, (unsigned int)w->x);
        h = mix(h, (unsigned int)w->y);
        h = mix(h, w->w);
        h = mix(h, w->h);
        h = mix(h, w->z);
        h = mix(h, w->flags);
        h = mix(h, w->close_req);
        h = mix(h, w->slot);
        h = mix(h, (unsigned int)w->title[0]);
        h = mix(h, (unsigned int)w->title[1]);
    }
    return h;
}

static int spawn(const char *name) {
    const char *argv[2];
    argv[0] = name;
    argv[1] = 0;
    return abi_exec(name, 1, argv);
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int last_sig = 0;
    unsigned int last_mouse = 0;
    unsigned int last_dirty[MAX_WIN];
    int i;
    (void)argc; (void)argv; (void)vga_offset;

    /* Пул поверхностей обязан быть готов до включения графики: иначе
     * текстовая тень снимается с кадра, а окна блитить нечего. */
    if (POOL->magic != POOL_MAGIC)
        return;
    if (gfx_begin() != 0) {
        /* Нет линейного кадра — графическую сессию поднимать не на чем. */
        return;
    }
    if (POOL->magic != POOL_MAGIC)
        return;
    fb = (unsigned int *)(unsigned long long)FBINFO->va;
    pitch_px = (int)(FBINFO->pitch / 4);
    screen_w = (int)FBINFO->width;
    screen_h = (int)FBINFO->height;
    if (!fb || !screen_w || !screen_h)
        return;

    cursor_x = cursor_y = -100;
    cursor_valid = 0;
    clip_full();
    for (i = 0; i < MAX_WIN; i++)
        last_dirty[i] = WINS[i].dirty;
    snapshot_prev();
    compose();

    /* Менеджер окон сам создаёт терминал и запускает его. Без WM
     * графический стол неработоспособен — уходим, чтобы main откатился
     * в текстовый шелл. */
    if (spawn("wm") <= 0)
        return;

    for (;;) {
        unsigned int sig = layout_sig();
        struct gfx_mouse *m = MOUSE;
        int dirty[MAX_WIN];
        unsigned int snap_dirty[MAX_WIN];
        int rect[MAX_WIN][4];
        int any_dirty = 0;
        int changed;

        for (i = 0; i < MAX_WIN; i++) {
            snap_dirty[i] = WINS[i].dirty;
            dirty[i] = snap_dirty[i] != last_dirty[i];
            if (dirty[i]) {
                any_dirty = 1;
                /* Прямоугольник снимаем и сразу обнуляем: клиент объединяет
                 * в него новые повреждения, а без сброса набор текста
                 * раздувал бы его до всей поверхности. Если клиент успел
                 * дописать прямоугольник между чтением и сбросом — его
                 * потеря перекрывается следующим dirty++ (тогда rect == 0,
                 * и сервер блитит окно целиком). */
                rect[i][0] = WINS[i].dmg_x;
                rect[i][1] = WINS[i].dmg_y;
                rect[i][2] = WINS[i].dmg_w;
                rect[i][3] = WINS[i].dmg_h;
                WINS[i].dmg_w = 0;
                WINS[i].dmg_h = 0;
            }
        }

        if (sig != last_sig) {
            /* Поменялась геометрия/порядок окон. Рисуем только повреждённую
             * область — старое и новое положение изменившихся окон, — а не
             * весь кадр: полная перерисовка 1280x800 на каждый шаг мыши и
             * была той «прострелкой» кадра. */
            int dmg[4];
            last_sig = sig;
            damage_from_prev(dmg);
            compose_region(dmg[0], dmg[1], dmg[2], dmg[3]);
            snapshot_prev();
            for (i = 0; i < MAX_WIN; i++) {
                if (!dirty[i])
                    continue;
                if (!(WINS[i].flags & WIN_VISIBLE) || body_inside(&WINS[i], dmg)) {
                    last_dirty[i] = snap_dirty[i];
                    dirty[i] = 0;
                }
            }
            any_dirty = 0;
            for (i = 0; i < MAX_WIN; i++)
                if (dirty[i])
                    any_dirty = 1;
        }

        if (any_dirty) {
            /* Изменилось только содержимое клиента (набор текста в
             * терминале). Перерисовываем повреждённый прямоугольник окна,
             * а не весь экран и не всю поверхность. */
            int order[MAX_WIN];
            int n, k, need_full = 0;
            cursor_restore();
            n = visible_order(order);
            for (k = 0; k < n; k++) {
                if (dirty[order[k]] && covered_above(&WINS[order[k]])) {
                    need_full = 1;
                    break;
                }
            }
            if (need_full) {
                compose();
                snapshot_prev();
                for (i = 0; i < MAX_WIN; i++)
                    last_dirty[i] = snap_dirty[i];
            } else {
                for (k = 0; k < n; k++) {
                    int idx = order[k];
                    if (!dirty[idx])
                        continue;
                    blit_window(&WINS[idx], rect[idx][0], rect[idx][1],
                                rect[idx][2], rect[idx][3]);
                    last_dirty[idx] = snap_dirty[idx];
                }
                /* Невидимые окна блитить нечего — иначе их флаг остался бы
                 * непогашенным и композитор крутился бы вхолостую. */
                for (i = 0; i < MAX_WIN; i++)
                    if (dirty[i])
                        last_dirty[i] = snap_dirty[i];
            }
            cursor_valid = 0;
            cursor_pending = 1;
        }

        if (m->magic == MOUSE_MAGIC && m->seq != last_mouse) {
            last_mouse = m->seq;
            cursor_pending = 1;
        }
        if (cursor_pending) {
            cursor_draw();
            cursor_pending = 0;
        }

        /* Новая работа могла появиться прямо во время кадра: в этом случае
         * спать не уходим, а сразу рисуем следующий. Сон по тику остался
         * только для полностью пустого экрана. */
        changed = (layout_sig() != last_sig);
        for (i = 0; i < MAX_WIN && !changed; i++)
            if (WINS[i].dirty != last_dirty[i])
                changed = 1;
        if (!changed && m->magic == MOUSE_MAGIC && m->seq != last_mouse)
            changed = 1;
        if (!changed && cursor_pending)
            changed = 1;
        if (!changed)
            abi_sleep(abi_ticks() + 1);
    }
}
