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
 *   0x8500  struct gfx_ui     — состояние рабочего стола (меню Пуск, иконки)
 */

#ifndef VITA_GFX_H
#define VITA_GFX_H

#include "syscall.h"

typedef int (*fn_gfx_info)(void *);
typedef int (*fn_gfx_enable)(void);
typedef int (*fn_getpid)(void);
typedef int (*fn_hotkey)(unsigned int);
typedef unsigned int (*fn_kbtranslate)(unsigned int);

static inline int abi_gfx_info(void *i)
{
    return (int)vita_syscall1(VITA_SYS_GFX_INFO, (long)i);
}
static inline int abi_gfx_enable(void)
{
    return (int)vita_syscall0(VITA_SYS_GFX_ENABLE);
}
static inline int abi_getpid(void)
{
    return (int)vita_syscall0(VITA_SYS_GETPID);
}
static inline int abi_hotkey(unsigned int k)
{
    return (int)vita_syscall1(VITA_SYS_HOTKEY, (long)k);
}
static inline unsigned int abi_kbtranslate(unsigned int s)
{
    return (unsigned int)vita_syscall1(VITA_SYS_KBTRANSLATE, (long)s);
}
static inline unsigned int abi_kbtranslate_shift(unsigned int s, int sh)
{
    return (unsigned int)vita_syscall1(
        VITA_SYS_KBTRANSLATE, (long)(s | (sh ? 0x100u : 0u)));
}

/* Буквенная клавиша (сканкод set 1) -> строчная латинская буква. Нужна для
 * Ctrl-сочетаний: как и в обычном шелле, они привязаны к физической клавише
 * и не должны зависеть от активной раскладки. */
static char gfx_scancode_letter(unsigned int sc) {
    switch (sc & 0x7Fu) {
    case 0x10: return 'q'; case 0x11: return 'w'; case 0x12: return 'e';
    case 0x13: return 'r'; case 0x14: return 't'; case 0x15: return 'y';
    case 0x16: return 'u'; case 0x17: return 'i'; case 0x18: return 'o';
    case 0x19: return 'p';
    case 0x1E: return 'a'; case 0x1F: return 's'; case 0x20: return 'd';
    case 0x21: return 'f'; case 0x22: return 'g'; case 0x23: return 'h';
    case 0x24: return 'j'; case 0x25: return 'k'; case 0x26: return 'l';
    case 0x2C: return 'z'; case 0x2D: return 'x'; case 0x2E: return 'c';
    case 0x2F: return 'v'; case 0x30: return 'b'; case 0x31: return 'n';
    case 0x32: return 'm';
    default: return 0;
    }
}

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
    volatile int wheel;   /* накопленная прокрутка колёсика, + = вверх */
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
#define WIN_FOCUSED   1u
#define WIN_VISIBLE   2u
#define WIN_MAXIMIZED 4u
#define WIN_MINIMIZED 8u

/* kind: идентификатор приложения (см. programs/common/desk.h). */
#define WIN_KIND_TERM   1u
#define WIN_KIND_FILES  2u
#define WIN_KIND_EDITOR 3u
#define WIN_KIND_DOOM   4u
#define WIN_KIND_SETTINGS 5u
#define WIN_KIND_SHORTCUTS 6u
#define WIN_KIND_VIEWER 7u
#define WIN_KIND_OPENTESTER 8u
#define WIN_KIND_OPENWITH 9u
#define WIN_KIND_BROWSER 10u
#define WIN_KIND_PLAYER  11u
/* Иконки, которых нет среди окон приложений: значок трея по умолчанию. */
#define WIN_ICON_AUDIO      12u
#define WIN_ICON_TRAY       13u
#define WIN_ICON_BROWSER    14u
#define WIN_ICON_PLAYER     15u

/* Заголовок окна рисует композитор, клиент занимает остальную часть. */
#define WIN_TITLE_H 20
/* Зона захвата рамки окна для изменения размера и минимальный размер. */
#define WIN_RESIZE_MARGIN 5
#define WIN_RESIZE_INSIDE 2
#define WIN_MIN_W 200
#define WIN_MIN_H 160
#define WIN_RESIZE_L 1
#define WIN_RESIZE_R 2
#define WIN_RESIZE_T 4
#define WIN_RESIZE_B 8
#define UI_DRAG_NONE   0
#define UI_DRAG_MOVE   1
#define UI_DRAG_RESIZE 2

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
    volatile unsigned int kind;      /* идентификатор приложения */
    /* Геометрия до разворачивания — для кнопки restore и перетаскивания
     * развёрнутого окна. Запись по-прежнему 128 байт. */
    volatile int restore_x, restore_y;
    volatile unsigned int restore_w, restore_h;
    volatile unsigned int icon;
    volatile unsigned int pad;
};
#define WINS ((struct gfx_win *)(GFX_SHARED + 0x100))

/* ─── Состояние рабочего стола ─────────────────────────────────────────────
 * WM пишет, композитор читает. Лежит сразу за таблицей окон (0x8500). */
#define UI_MAGIC 0x5549574Eu /* 'UIWN' */
#define UI_OPEN_PATH_MAX 256
#define UI_OPEN_EXE_MAX 32
#define UI_OPEN_EDITOR 0u
#define UI_OPEN_FILES  1u
/* Универсальный запрос окна приложения по имени бинарника из DESK_APPS.
 * WM создаёт окно и возвращает слот в open_slot, но процесс не запускает:
 * вызывающий (ядро из run_program, files или другой клиент) запускает
 * бинарник сам и передаёт ему номер слота аргументом. */
#define UI_OPEN_APP    2u
/* Открыть файл-ярлык *.shortcut как исполняемый: WM читает ярлык,
 * проверяет цель по DESK_APPS и запускает приложение с его args. */
#define UI_OPEN_SHORTCUT 3u
/* ─── Иконки в трее ───────────────────────────────────────────────────────
 * Приложение регистрирует запись в UI->tray (gfx_tray_register) и получает
 * иконку в правой части панели задач правее часов. Клик по иконке WM
 * увеличивает click_seq; приложение опрашивает его и выполняет действие.
 * Для TRAY_MENU_SLIDER композитор рисует всплывающее меню с ползунком:
 * WM меняет value/value_seq, а владелец иконки применяет значение. */
#define TRAY_MAX 8
#define TRAY_TITLE_MAX 24
#define TRAY_MENU_NONE 0
#define TRAY_MENU_SLIDER 1

struct gfx_tray_icon {
    volatile unsigned int used;
    volatile unsigned int pid;
    volatile unsigned int icon;
    volatile unsigned int pad;
    volatile char title[TRAY_TITLE_MAX];
    volatile unsigned int click_seq;
    volatile unsigned int menu_open;
    volatile unsigned int menu_kind;
    volatile int value;
    volatile int value_min;
    volatile int value_max;
    volatile unsigned int value_seq;
};

struct gfx_ui {
    volatile unsigned int magic;
    volatile unsigned int menu_open;
    volatile int menu_hover;
    volatile int icon_sel;
    /* Запрос приложению-менеджеру открыть окно. Вызывающий пишет тип,
     * путь и/или имя бинарника и увеличивает open_req; WM читает запрос и
     * выставляет open_done = open_req после создания окна (и запуска). */
    volatile unsigned int open_req;
    volatile unsigned int open_done;
    volatile char open_path[UI_OPEN_PATH_MAX];
    volatile unsigned int open_kind;
    volatile unsigned int open_slot;
    volatile char open_exe[UI_OPEN_EXE_MAX];
    /* Состояние перетаскивания окна. WM заполняет его при захвате заголовка,
     * а композитор сам двигает окно по мыши — без лишнего круга через WM. */
    volatile int drag_win;   /* индекс в WINS или -1 */
    volatile int drag_dx, drag_dy;
    volatile int drag_ox, drag_oy;
    volatile int drag_mode;  /* UI_DRAG_NONE / MOVE / RESIZE */
    volatile int drag_edges; /* маска WIN_RESIZE_* для resize */
    volatile int drag_x0, drag_y0, drag_w0, drag_h0;
    /* Счётчик запросов на перечитывание gfx.conf: его увеличивает Settings
     * после сохранения, а gfxsrv/wm применяют новый конфиг на лету. */
    volatile unsigned int cfg_reload;
    /* Перерисовка рабочего стола после изменения ~/Desktop (ярлыки,
     * файлы): Shortcuts/Files увеличивают счётчик, gfxsrv/WM перечитывают. */
    volatile unsigned int desktop_reload;
    /* Короткое всплывающее сообщение (например, «бинарник нельзя запустить
     * напрямую»). WM увеличивает toast_seq, gfxsrv показывает текст. */
    volatile char toast[160];
    volatile unsigned int toast_seq;
    volatile unsigned int tray_seq;
    volatile int tray_drag_idx;
    volatile struct gfx_tray_icon tray[TRAY_MAX];
};
#define UI ((struct gfx_ui *)(GFX_SHARED + 0x500))

static volatile struct gfx_tray_icon *gfx_tray_register(
    unsigned int icon, const char *title, unsigned int menu_kind,
    int value, int value_min, int value_max) {
    int i, k;
    if (UI->magic != UI_MAGIC)
        return 0;
    if (value_max < value_min) {
        int t = value_min;
        value_min = value_max;
        value_max = t;
    }
    if (value < value_min) value = value_min;
    if (value > value_max) value = value_max;
    for (i = 0; i < TRAY_MAX; i++) {
        volatile struct gfx_tray_icon *t = &UI->tray[i];
        if (t->used)
            continue;
        t->used = 0;
        t->pid = (unsigned int)abi_getpid();
        t->icon = icon;
        t->pad = 0;
        for (k = 0; k < TRAY_TITLE_MAX - 1 && title && title[k]; k++)
            t->title[k] = title[k];
        t->title[k] = 0;
        t->click_seq = 0;
        t->menu_open = 0;
        t->menu_kind = menu_kind;
        t->value = value;
        t->value_min = value_min;
        t->value_max = value_max;
        t->value_seq = 0;
        t->used = 1;
        UI->tray_seq = UI->tray_seq + 1;
        return t;
    }
    return 0;
}

static void gfx_tray_unregister(volatile struct gfx_tray_icon *t) {
    if (!t || !t->used)
        return;
    t->used = 0;
    t->menu_open = 0;
    t->pid = 0;
    UI->tray_seq = UI->tray_seq + 1;
}

/* ─── Цвета: 0x00RRGGBB, классическая палитра Windows 98 ───────────────── */
#define RGB(r, g, b) ((unsigned int)(((r) << 16) | ((g) << 8) | (b)))

#define C_DESK           RGB(0x00, 0x80, 0x80)
#define C_BTN_FACE       RGB(0xC0, 0xC0, 0xC0)
#define C_BTN_LIGHT      RGB(0xDF, 0xDF, 0xDF)
#define C_BTN_SHADOW     RGB(0x80, 0x80, 0x80)
#define C_BTN_DARK       RGB(0x40, 0x40, 0x40)
#define C_WHITE          RGB(0xFF, 0xFF, 0xFF)
#define C_TITLE_ACT_L    RGB(0x00, 0x00, 0x80)
#define C_TITLE_ACT_R    RGB(0x10, 0x84, 0xD0)
#define C_TITLE_INACT    RGB(0x80, 0x80, 0x80)
#define C_TITLE_TEXT     RGB(0xFF, 0xFF, 0xFF)
#define C_TITLE_TEXT_OFF RGB(0xDF, 0xDF, 0xDF)
#define C_HILITE         RGB(0x00, 0x00, 0x80)
#define C_HILITE_TEXT    RGB(0xFF, 0xFF, 0xFF)
#define C_BLACK          RGB(0x00, 0x00, 0x00)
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
