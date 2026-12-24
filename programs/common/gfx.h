/* programs/common/gfx.h — графика VitaminOS26 для ring 3.
 *
 * Ядро отображает кадровый буфер и пул поверхностей окон по общим для всех
 * задач адресам. Клиент рисует в свою поверхность обычными записями в память,
 * композитор (/bin/gfxsrv) копирует её в кадр. Системные вызовы нужны только
 * на старте — включить графический режим.
 *
 * Раскладка общей области (низкая память, видна всем процессам):
 *   0x8000  struct gfx_mouse  — состояние мыши (пишет драйвер ядра)
 *   0x8020  struct gfx_fb     — кадровый буфер (пишет ядро при enable)
 *   0x8038  unsigned long long — адрес шрифта 8x16 (пишет ядро)
 *   0x8040  struct gfx_pool   — пул поверхностей окон (пишет ядро)
 *   0x8100  struct gfx_win[8] — таблица окон (пишет WM/клиенты)
 */

#ifndef VITA_GFX_H
#define VITA_GFX_H

/* ─── Трамплины (src/progabi.rs) ────────────────────────────────────────── */
#define GFX_INFO_PTR   0x7900
#define GFX_ENABLE_PTR 0x7908
#define GETPID_PTR     0x7940
#define HOTKEY_PTR     0x7948
#define KBTRANSLATE_PTR 0x7950

typedef int (*fn_gfx_info)(void *);
typedef int (*fn_gfx_enable)(void);
typedef int (*fn_getpid)(void);
typedef int (*fn_hotkey)(unsigned int);
typedef unsigned int (*fn_kbtranslate)(unsigned int);

#define abi_gfx_info(i)    ((*(volatile fn_gfx_info *)GFX_INFO_PTR)((i)))
#define abi_gfx_enable()   ((*(volatile fn_gfx_enable *)GFX_ENABLE_PTR)())
#define abi_getpid()       ((*(volatile fn_getpid *)GETPID_PTR)())
#define abi_hotkey(k)      ((*(volatile fn_hotkey *)HOTKEY_PTR)((k)))
#define abi_kbtranslate(s) ((*(volatile fn_kbtranslate *)KBTRANSLATE_PTR)((s)))

/* Маска горячих клавиш, которые клавиатура забирает у строки ввода. */
#define HOTKEY_CTRL_C 1u
#define HOTKEY_DESK   2u

struct gfx_info {
    unsigned int width, height, bpp, active;
};

/* ─── Общая память ──────────────────────────────────────────────────────── */
#define GFX_SHARED 0x8000

#define MOUSE_MAGIC 0x564D4F53u /* 'VMOS' */
struct gfx_mouse {
    volatile unsigned int magic;
    volatile int x, y;
    volatile unsigned int buttons;
    volatile unsigned int seq;
    volatile unsigned int width, height;
    volatile unsigned int pad;
};
#define MOUSE ((struct gfx_mouse *)GFX_SHARED)
#define MOUSE_LEFT  1u
#define MOUSE_RIGHT 2u

struct gfx_fb {
    volatile unsigned long long va;
    volatile unsigned int pitch, width, height, bpp;
};
#define FBINFO ((struct gfx_fb *)(GFX_SHARED + 0x20))

#define POOL_MAGIC 0x4E495756u /* 'VWIN' */
struct gfx_pool {
    volatile unsigned int magic, slots, w, h, stride, reserved;
    volatile unsigned long long base;
    volatile unsigned long long slot_bytes;
};
#define POOL ((struct gfx_pool *)(GFX_SHARED + 0x40))

/* ─── Таблица окон ─────────────────────────────────────────────────────── */
#define MAX_WIN 8
#define WIN_MAGIC 0x4E49574Du /* 'MWIN' */

/* state */
#define WIN_FREE  0u
#define WIN_READY 1u

/* flags */
#define WIN_FOCUSED 1u
#define WIN_VISIBLE 2u

/* kind */
#define WIN_KIND_TERM 1u

/* Заголовок окна рисует композитор, клиент занимает остальную часть. */
#define WIN_TITLE_H 24
/* Верхняя панель рабочего стола (её же проверяет WM при перетаскивании). */
#define DESK_TOPBAR 28
/* Кнопка "Terminal" на панели: (x, y, w, h) — общая для WM и композитора. */
#define DESK_BTN_X 150
#define DESK_BTN_Y 4
#define DESK_BTN_W 120
#define DESK_BTN_H 20

struct gfx_win {
    volatile unsigned int magic;
    volatile unsigned int id;
    volatile int x, y;
    volatile unsigned int w, h;
    volatile unsigned int z;
    volatile unsigned int pid;
    volatile unsigned int slot;
    volatile unsigned int flags;
    volatile unsigned int dirty;     /* клиент ++ при изменении поверхности */
    volatile unsigned int close_req; /* WM ставит 1 по клику на [x] */
    volatile unsigned int state;
    volatile char title[32];
    /* Прямоугольник изменений клиентской области — координаты поверхности
     * слота, а не экрана. Клиент расширяет его объединением на каждую
     * перерисовку (см. dmg_add в term), композитор читает и очищает после
     * блита. dmg_w == 0 || dmg_h == 0 — прямоугольник неизвестен, менялось
     * всё окно: блится целиком. Благодаря ему набор текста в терминале
     * перерисовывает одну строку, а не всю поверхность 760x516. */
    volatile unsigned int dmg_x, dmg_y, dmg_w, dmg_h;
    volatile unsigned int kind;      /* WIN_KIND_TERM для окна терминала */
    volatile unsigned int pad[6];    /* до 128 байт на запись */
};
#define WINS ((struct gfx_win *)(GFX_SHARED + 0x100))

/* ─── Цвета: 0x00RRGGBB ─────────────────────────────────────────────────── */
#define RGB(r, g, b) ((unsigned int)(((r) << 16) | ((g) << 8) | (b)))

#define C_DESK      RGB(0x07, 0x1A, 0x0F)
#define C_DESK_D    RGB(0x05, 0x14, 0x0B)
#define C_PANEL     RGB(0x05, 0x16, 0x0D)
#define C_PANEL2    RGB(0x0A, 0x2A, 0x18)
#define C_TITLE     RGB(0x0B, 0x24, 0x16)
#define C_TITLE_A   RGB(0x12, 0x46, 0x2A)
#define C_BORDER    RGB(0x1A, 0x4C, 0x2E)
#define C_ACCENT    RGB(0x4A, 0xDE, 0x80)
#define C_ACCENT_D  RGB(0x1F, 0x7A, 0x45)
#define C_TEXT      RGB(0xC9, 0xF7, 0xD8)
#define C_DIM       RGB(0x70, 0xAE, 0x88)
#define C_BLACK     RGB(0x00, 0x00, 0x00)
/* Терминал: обычный чёрный экран и светло-серый текст — тот же вид, что у
 * программ, пишущих в текстовую тень с атрибутом 0x07. */
#define C_TERM_BG   RGB(0x00, 0x00, 0x00)
#define C_TERM_FG   RGB(0xAA, 0xAA, 0xAA)
#define C_TERM_DIM  RGB(0x70, 0x70, 0x70)

/* ─── Шрифт 8x16 ────────────────────────────────────────────────────────── */
static unsigned char gfx_font[4096];
static int gfx_font_ready = 0;

static void gfx_font_load(void) {
    unsigned long long p = *(volatile unsigned long long *)(GFX_SHARED + 0x38);
    if (!p)
        return;
    unsigned int i;
    for (i = 0; i < 4096; i++)
        gfx_font[i] = *(volatile unsigned char *)(p + i);
    gfx_font_ready = 1;
}

/* ─── Поверхность ────────────────────────────────────────────────────────
 * stride — в пикселях, не в байтах. */
struct gfx_surface {
    unsigned int *px;
    int w, h, stride;
};

static struct gfx_surface gfx_surface_for(unsigned int slot) {
    struct gfx_surface s;
    s.px = 0;
    s.w = s.h = s.stride = 0;
    if (!POOL->magic || slot >= POOL->slots)
        return s;
    s.px = (unsigned int *)(unsigned long long)(POOL->base +
                                                 (unsigned long long)slot * POOL->slot_bytes);
    s.w = (int)POOL->w;
    s.h = (int)POOL->h;
    s.stride = (int)(POOL->stride / 4);
    return s;
}

static void s_px(struct gfx_surface *s, int x, int y, unsigned int c) {
    if (!s->px || x < 0 || y < 0 || x >= s->w || y >= s->h)
        return;
    s->px[(unsigned)y * s->stride + (unsigned)x] = c;
}

static void s_fill(struct gfx_surface *s, int x, int y, int w, int h, unsigned int c) {
    int yy, xx;
    if (!s->px || w <= 0 || h <= 0)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > s->w) w = s->w - x;
    if (y + h > s->h) h = s->h - y;
    for (yy = 0; yy < h; yy++)
        for (xx = 0; xx < w; xx++)
            s->px[(unsigned)(y + yy) * s->stride + (unsigned)(x + xx)] = c;
}

static void s_hline(struct gfx_surface *s, int x, int y, int w, unsigned int c) {
    s_fill(s, x, y, w, 1, c);
}
static void s_vline(struct gfx_surface *s, int x, int y, int h, unsigned int c) {
    s_fill(s, x, y, 1, h, c);
}
static void s_frame(struct gfx_surface *s, int x, int y, int w, int h, unsigned int c) {
    s_hline(s, x, y, w, c);
    s_hline(s, x, y + h - 1, w, c);
    s_vline(s, x, y, h, c);
    s_vline(s, x + w - 1, y, h, c);
}

static void s_glyph(struct gfx_surface *s, int x, int y, unsigned char ch,
                    unsigned int fg, unsigned int bg) {
    int gx, gy;
    if (!gfx_font_ready)
        gfx_font_load();
    /* Обычный случай — глиф целиком внутри поверхности. Тогда проверки
     * границ не нужны на каждый пиксель: строка глифа пишется по указателю. */
    if (s->px && x >= 0 && y >= 0 && x + 8 <= s->w && y + 16 <= s->h) {
        for (gy = 0; gy < 16; gy++) {
            unsigned char bits = gfx_font_ready ? gfx_font[(unsigned)ch * 16 + (unsigned)gy] : 0;
            unsigned int *row = s->px + (unsigned)(y + gy) * s->stride + (unsigned)x;
            for (gx = 0; gx < 8; gx++)
                row[gx] = ((bits >> (7 - gx)) & 1) ? fg : bg;
        }
        return;
    }
    for (gy = 0; gy < 16; gy++) {
        unsigned char bits = gfx_font_ready ? gfx_font[(unsigned)ch * 16 + (unsigned)gy] : 0;
        for (gx = 0; gx < 8; gx++)
            s_px(s, x + gx, y + gy, (bits >> (7 - gx)) & 1 ? fg : bg);
    }
}

static void s_text(struct gfx_surface *s, int x, int y, const char *str,
                   unsigned int fg, unsigned int bg) {
    while (*str) {
        s_glyph(s, x, y, (unsigned char)*str, fg, bg);
        x += 8;
        str++;
    }
}

static void s_text_n(struct gfx_surface *s, int x, int y, const char *str, int n,
                     unsigned int fg, unsigned int bg) {
    int i;
    for (i = 0; i < n; i++)
        s_glyph(s, x + i * 8, y, (unsigned char)str[i], fg, bg);
}

/* VGA-палитра: вывод дочерних программ приходит из текстовой тени с
 * атрибутами, и терминал показывает его теми же цветами. */
static const unsigned int gfx_vga[16] = {
    RGB(0x00, 0x00, 0x00), RGB(0x00, 0x00, 0xAA), RGB(0x00, 0xAA, 0x00),
    RGB(0x00, 0xAA, 0xAA), RGB(0xAA, 0x00, 0x00), RGB(0xAA, 0x00, 0xAA),
    RGB(0xAA, 0x55, 0x00), RGB(0xAA, 0xAA, 0xAA), RGB(0x55, 0x55, 0x55),
    RGB(0x55, 0x55, 0xFF), RGB(0x55, 0xFF, 0x55), RGB(0x55, 0xFF, 0xFF),
    RGB(0xFF, 0x55, 0x55), RGB(0xFF, 0x55, 0xFF), RGB(0xFF, 0xFF, 0x55),
    RGB(0xFF, 0xFF, 0xFF),
};

static void s_vga_cell(struct gfx_surface *s, int x, int y, unsigned char ch,
                       unsigned char attr) {
    unsigned int fg = gfx_vga[attr & 0x0F];
    unsigned int bg = gfx_vga[(attr >> 4) & 0x0F];
    s_glyph(s, x, y, ch, fg, bg);
}

/* ─── Старт ─────────────────────────────────────────────────────────────── */
static int gfx_begin(void) {
    if (abi_gfx_enable() != 0)
        return -1;
    if (!gfx_font_ready)
        gfx_font_load();
    return (POOL->magic == POOL_MAGIC) ? 0 : -1;
}

#endif /* VITA_GFX_H */
