/* programs/gfxsrv/main.c — графический сервер VitaminOS26.
 *
 * Композитор рабочего стола в стиле Windows 98: бирюзовый фон, иконки
 * рабочего стола, серые объёмные окна с синим градиентным заголовком и
 * кнопками свернуть/развернуть/закрыть, нижняя панель задач с кнопкой
 * Start, кнопками окон, часами в трее и меню Пуск. Сами окна — отдельные
 * процессы (терминал, менеджер окон); сервер только показывает то, что они
 * положили в разделяемую память.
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
 *     открытие/закрытие, меню, часы) рисуется только объединение старого и
 *     нового положения изменившихся прямоугольников, а не весь экран
 *     1280x800. Содержимое клиента блится по его собственному прямоугольнику
 *     изменений (dmg_*), поэтому набор текста обходится одной строкой.
 *  3. Сон только без работы: если за время кадра пришли новые события,
 *     следующий проход начинается сразу, не дожидаясь тика таймера.
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/desk.h"
#include "../common/desktop.h"

/* Тема композитора берётся из /etc/gfx.conf (gfx_cfg). */
#undef C_DESK
#undef C_BTN_FACE
#undef C_BTN_LIGHT
#undef C_BTN_SHADOW
#undef C_BTN_DARK
#undef C_WHITE
#undef C_BLACK
#undef C_TITLE_ACT_L
#undef C_TITLE_ACT_R
#undef C_TITLE_INACT
#undef C_TITLE_TEXT
#undef C_TITLE_TEXT_OFF
#undef C_HILITE
#undef C_HILITE_TEXT
#define C_DESK           (gfx_cfg.desk_bg)
#define C_BTN_FACE       (gfx_cfg.btn_face)
#define C_BTN_LIGHT      (gfx_cfg.btn_light)
#define C_BTN_SHADOW     (gfx_cfg.btn_shadow)
#define C_BTN_DARK       (gfx_cfg.btn_dark)
#define C_WHITE          (gfx_cfg.white)
#define C_BLACK          (gfx_cfg.black)
#define C_TITLE_ACT_L    (gfx_cfg.title_act_l)
#define C_TITLE_ACT_R    (gfx_cfg.title_act_r)
#define C_TITLE_INACT    (gfx_cfg.title_inact)
#define C_TITLE_TEXT     (gfx_cfg.title_text)
#define C_TITLE_TEXT_OFF (gfx_cfg.title_text_off)
#define C_HILITE         (gfx_cfg.hilite_bg)
#define C_HILITE_TEXT    (gfx_cfg.hilite_text)

#define CURSOR_W 12
#define CURSOR_H 16
/* Тень рисуется на пиксель вокруг стрелки, поэтому сохранять надо шире. */
#define CURSOR_SW (CURSOR_W + 2)
#define MAX_TITLE 31
#define CURSOR_SH (CURSOR_H + 2)

static int screen_w, screen_h;
static unsigned int cursor_save[CURSOR_SW * CURSOR_SH];
static int cursor_valid = 0;
/* Курсор надо нарисовать на этом проходе (после кадра или движения мыши).
 * Отдельный флаг от cursor_valid: если мышь ещё не опубликована, отрисовка
 * неудачна, но крутиться вхолостую всё равно нельзя. */
static int cursor_pending = 0;
static int cursor_x = -100, cursor_y = -100;
static int cursor_shape = 0;

/* Снимок таблицы окон и состояния UI на один кадр (см. capture_frame). */
static struct gfx_win frame_wins[MAX_WIN];
static struct gfx_tray_icon frame_tray[TRAY_MAX];
static struct gfx_tray_icon prev_tray[TRAY_MAX];
static unsigned int frame_menu_open;
static int frame_menu_hover, frame_icon_sel;
static char clock_text[9] = {'-', '-', ':', '-', '-', ':', '-', '-', 0};
static char prev_clock[9] = {'-', '-', ':', '-', '-', ':', '-', '-', 0};
/* Окно, которое сейчас не рисуется в compose_region (быстрый drag сам
 * рисует его одним проходом после восстановления фона). */
static int skip_window = -1;

/* Кэш содержимого ~/Desktop. Пересканируется по desktop_reload и раз в
 * секунду; перерисовывается только при реальном изменении списка. */
static struct desk_item desk_items[DESK_MAX_ITEMS];
static struct desk_item desk_items_tmp[DESK_MAX_ITEMS];
static int desk_item_count = 0;
static unsigned int last_desktop_reload = 0;
static unsigned long long desk_check_tick = 0;
static char toast_text[160];
static unsigned int last_toast_seq = 0;
static unsigned long long toast_until = 0;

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

typedef unsigned long long u64a __attribute__((may_alias, aligned(1)));

static void fill(int x, int y, int w, int h, unsigned int c) {
    int yy, xx;
    if (w <= 0 || h <= 0)
        return;
    if (x < clip_x0) { w -= clip_x0 - x; x = clip_x0; }
    if (y < clip_y0) { h -= clip_y0 - y; y = clip_y0; }
    if (x + w > clip_x1) w = clip_x1 - x;
    if (y + h > clip_y1) h = clip_y1 - y;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > screen_w) w = screen_w - x;
    if (y + h > screen_h) h = screen_h - y;
    if (w <= 0 || h <= 0)
        return;
    {
        u64a v = ((u64a)c << 32) | (u64a)c;
        int q = w >> 1;
        for (yy = 0; yy < h; yy++) {
            unsigned int *row = fb + (unsigned)(y + yy) * pitch_px + (unsigned)x;
            if (q > 0) {
                u64a *p = (u64a *)row;
                for (xx = 0; xx < q; xx++)
                    p[xx] = v;
            }
            if (w & 1)
                row[w - 1] = c;
        }
    }
}

static void hline(int x, int y, int w, unsigned int c) { fill(x, y, w, 1, c); }
static void vline(int x, int y, int h, unsigned int c) { fill(x, y, 1, h, c); }

static void bevel_out(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0)
        return;
    hline(x, y, w, C_BTN_LIGHT);
    vline(x, y, h, C_BTN_LIGHT);
    hline(x, y + h - 1, w, C_BTN_DARK);
    vline(x + w - 1, y, h, C_BTN_DARK);
    if (w > 2 && h > 2) {
        hline(x + 1, y + 1, w - 2, C_WHITE);
        vline(x + 1, y + 1, h - 2, C_WHITE);
        hline(x + 1, y + h - 2, w - 2, C_BTN_SHADOW);
        vline(x + w - 2, y + 1, h - 2, C_BTN_SHADOW);
    }
}

static void bevel_in(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0)
        return;
    hline(x, y, w, C_BTN_SHADOW);
    vline(x, y, h, C_BTN_SHADOW);
    hline(x, y + h - 1, w, C_WHITE);
    vline(x + w - 1, y, h, C_WHITE);
    if (w > 2 && h > 2) {
        hline(x + 1, y + 1, w - 2, C_BTN_DARK);
        vline(x + 1, y + 1, h - 2, C_BTN_DARK);
        hline(x + 1, y + h - 2, w - 2, C_BTN_LIGHT);
        vline(x + w - 2, y + 1, h - 2, C_BTN_LIGHT);
    }
}

static void draw_button(int x, int y, int w, int h, int pressed) {
    fill(x, y, w, h, C_BTN_FACE);
    if (pressed)
        bevel_in(x, y, w, h);
    else
        bevel_out(x, y, w, h);
}

static unsigned int lerp_color(unsigned int c0, unsigned int c1, int t) {
    int r0 = (int)((c0 >> 16) & 0xFF), g0 = (int)((c0 >> 8) & 0xFF), b0 = (int)(c0 & 0xFF);
    int r1 = (int)((c1 >> 16) & 0xFF), g1 = (int)((c1 >> 8) & 0xFF), b1 = (int)(c1 & 0xFF);
    int r = r0 + ((r1 - r0) * t >> 8);
    int g = g0 + ((g1 - g0) * t >> 8);
    int b = b0 + ((b1 - b0) * t >> 8);
    return RGB(r, g, b);
}

static void gradient_h(int x, int y, int w, int h, unsigned int c0, unsigned int c1) {
    int xx, yy;
    int x0 = x, x1 = x + w;
    int y0 = y, y1 = y + h;
    if (w <= 0 || h <= 0)
        return;
    if (x0 < clip_x0) x0 = clip_x0;
    if (x1 > clip_x1) x1 = clip_x1;
    if (y0 < clip_y0) y0 = clip_y0;
    if (y1 > clip_y1) y1 = clip_y1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > screen_w) x1 = screen_w;
    if (y1 > screen_h) y1 = screen_h;
    if (x0 >= x1 || y0 >= y1)
        return;
    for (xx = x0; xx < x1; xx++) {
        int t = (w > 1) ? (xx - x) * 256 / (w - 1) : 0;
        unsigned int c = lerp_color(c0, c1, t);
        for (yy = y0; yy < y1; yy++)
            fb[(unsigned)yy * pitch_px + (unsigned)xx] = c;
    }
}

/* Один глиф 8x16 в кадр с клипом: строка пишется по указателю целиком,
 * если целиком лежит в области, иначе — пиксель за пикселем с проверкой. */
static void glyph_fg(int x, int y, unsigned char ch, unsigned int fg) {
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
        if (!bits)
            continue;
        row = fb + (unsigned)dy * pitch_px + (unsigned)x;
        if (x >= clip_x0 && x + 8 <= clip_x1) {
            for (gx = 0; gx < 8; gx++)
                if ((bits >> (7 - gx)) & 1)
                    row[gx] = fg;
        } else {
            for (gx = 0; gx < 8; gx++) {
                int dx = x + gx;
                if (dx < clip_x0 || dx >= clip_x1)
                    continue;
                if ((bits >> (7 - gx)) & 1)
                    row[gx] = fg;
            }
        }
    }
}

static void text_fg(int x, int y, const char *s, unsigned int fg) {
    while (*s) {
        glyph_fg(x, y, (unsigned char)*s, fg);
        x += 8;
        s++;
    }
}

static void text_fg_n(int x, int y, const char *s, int n, unsigned int fg) {
    int i;
    for (i = 0; i < n && s[i]; i++)
        glyph_fg(x + i * 8, y, (unsigned char)s[i], fg);
}

/* Повёрнутый на 90 градусов глиф (16x8) для вертикальной надписи в меню. */
static void glyph_rot(int x, int y, unsigned char ch, unsigned int fg,
                      unsigned int bg) {
    int dx, dy;
    if (!clip_hit(x, y, 16, 8))
        return;
    if (!gfx_font_ready)
        gfx_font_load();
    for (dx = 0; dx < 16; dx++) {
        unsigned char bits = gfx_font_ready ?
            gfx_font[(unsigned)ch * 16 + (unsigned)dx] : 0;
        for (dy = 0; dy < 8; dy++)
            px(x + dx, y + dy, ((bits >> dy) & 1) ? fg : bg);
    }
}

/* ─── Иконки приложений (рисуются примитивами, без BMP) ─────────────────── */
static const char *app_icon16[16] = {
    "................",
    "..llllllllllll..",
    "..l##########d..",
    "..l#cccccccc#d..",
    "..l#cGccGccc#d..",
    "..l#cccccccc#d..",
    "..l##########d..",
    "..l#bbbbbbbb#d..",
    "..l#bbgwwbbb#d..",
    "..l#bbgbbbbb#d..",
    "..l#bbbbbbbb#d..",
    "..l#bbbbbbbb#d..",
    "..l#bbbbbbbb#d..",
    "..l#bbbbbbbb#d..",
    "..dddddddddddd..",
    "................",
};

static const char *folder_icon16[16] = {
    "................",
    "................",
    "..dddd..........",
    "..dYYYd.........",
    "..dYYYYdddddd...",
    "..dYYYYYYYYYYd..",
    "..dYYYYYYYYYYd..",
    "..dYYYYYYYYYYd..",
    "..dYYYYYYYYYYd..",
    "..dYYYYYYYYYYd..",
    "..dYYYYYYYYYYd..",
    "..dYYYYYYYYYYd..",
    "..dYYYYYYYYYYd..",
    "..dddddddddddd..",
    "................",
    "................",
};

static const char *shutdown_icon16[16] = {
    "................",
    "................",
    ".....rrrrrr.....",
    "....rrrrrrrr....",
    "...rrrrrrrrrr...",
    "...rrrrwwrrrr...",
    "..rrrrrwwrrrrr..",
    "..rrrrrwwrrrrr..",
    "..rrrrrwwrrrrr..",
    "..rrrrrrrrrrrr..",
    "...rrrrrrrrrr...",
    "....rrrrrrrr....",
    ".....rrrrrr.....",
    "................",
    "................",
    "................",
};

static const char *reboot_icon16[16] = {
    "................",
    "................",
    "....gggggggg....",
    "...gggggggggg...",
    "..gggggggggggg..",
    "..ggggwwwwgggg..",
    "..gggwwwwwwggg..",
    "..gggwwwgggggg..",
    "..gggwwggggggg..",
    "..ggggwggggggg..",
    "..gggggggggggg..",
    "...gggggggggg...",
    "....gggggggg....",
    "................",
    "................",
    "................",
};

static const char *doom_icon16[16] = {
    "................",
    "..rrrrrrrrrrrr..",
    ".rbbbbbbbbbbbbr.",
    ".rbwwbbbbbbwwbr.",
    ".rbwbbbbbbbbwbr.",
    ".rbbbbbbbbbbbbr.",
    ".rbbwwwwwwwwbbr.",
    ".rbwwwwwwwwwwbr.",
    ".rbwwbbbbbbwwbr.",
    ".rbwwbbbbbbwwbr.",
    ".rbwwbbbbbbwwbr.",
    "..rbbwwwwwwbbr..",
    "...rbbbbbbbbr...",
    "....rbbbbbr.....",
    ".....rrrrr......",
    "................",
};

static const char *editor_icon16[16] = {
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

static const char *settings_icon16[16] = {
    "................",
    "..dddddddddddd..",
    "..d##########d..",
    "..d#bbbbbbbb#d..",
    "..d#bbGGGGbb#d..",
    "..d#bbGGGGbb#d..",
    "..d#bbbbbbbb#d..",
    "..d#GGbbbbGG#d..",
    "..d#GGbbbbGG#d..",
    "..d#bbbbbbbb#d..",
    "..d#bbGGbbbb#d..",
    "..d#bbGGbbbb#d..",
    "..d#bbbbbbbb#d..",
    "..d##########d..",
    "..dddddddddddd..",
    "................",
};

static const char *file_icon16[16] = {
    "................",
    "..llllllllllll..",
    "..l##########d..",
    "..l#wwwwwwww#d..",
    "..l#wwwwwwww#d..",
    "..l#wwwwwwww#d..",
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

static const char *viewer_icon16[16] = {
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

static const char *player_icon16[16] = {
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

static const char *opentester_icon16[16] = {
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

static const char *openwith_icon16[16] = {
    "................",
    "..llllllllllll..",
    "..l##########d..",
    "..l#wwwwwwww#d..",
    "..l#wbbbbbbw#d..",
    "..l#wbbbbbbw#d..",
    "..l#wwwwwwww#d..",
    "..l#bbbbbbbb#d..",
    "..l#bggggggb#d..",
    "..l#bggggggb#d..",
    "..l#bggggggb#d..",
    "..l#bggggggb#d..",
    "..l#bbbbbbbb#d..",
    "..l##########d..",
    "..dddddddddddd..",
    "................",
};

static const char *shortcuts_icon16[16] = {
    "................",
    "..dddddddddddd..",
    "..d##########d..",
    "..d#bbbbbbbb#d..",
    "..d#bbbbbGGb#d..",
    "..d#bbbbGGbb#d..",
    "..d#bbbGGbbb#d..",
    "..d#bbGGbbbb#d..",
    "..d#bGGbbbbb#d..",
    "..d#bbbbbbbb#d..",
    "..d#bbbbbbbb#d..",
    "..d#GGbbbbbb#d..",
    "..d#GGGGGGGG#d..",
    "..d##########d..",
    "..dddddddddddd..",
    "................",
};

static const char *audio_icon16[16] = {
    "................",
    "................",
    ".....bb.........",
    "....bbb.........",
    "...bbbb...b.....",
    "..bbbbb..b.b....",
    ".bbbbbb.b...b...",
    ".bbbbbb.b...b...",
    ".bbbbbb.b...b...",
    ".bbbbbb.b...b...",
    "..bbbbb..b.b....",
    "...bbbb...b.....",
    "....bbb.........",
    ".....bb.........",
    "................",
    "................",
};

static const char *browser_icon16[16] = {
    "................",
    "....cccccc......",
    "..ccCCCCCCcc....",
    ".cCCwwwwwwCCc...",
    ".cCwwggggwwCc...",
    "cCwwggggggwwCc..",
    "cCwgggwwgggwCc..",
    "cCwggwwwwggwCc..",
    "cCwggwwwwggwCc..",
    "cCwgggwwgggwCc..",
    "cCwwggggggwwCc..",
    ".cCwwggggwwCc...",
    ".cCCwwwwwwCCc...",
    "..ccCCCCCCcc....",
    "....cccccc......",
    "................",
};

static unsigned int icon_pixel(char ch) {
    switch (ch) {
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
    case 'y': return RGB(0xC0, 0x90, 0x00);
    case 'r': return RGB(0xC0, 0x00, 0x00);
    default: return 0;
    }
}

static void draw_icon(unsigned int icon, int x, int y, int size) {
    int scale = size / 16;
    int ix, iy, sx, sy;
    const char **pat = app_icon16;
    if (icon == WIN_ICON_FILES)
        pat = folder_icon16;
    else if (icon == WIN_ICON_EDITOR)
        pat = editor_icon16;
    else if (icon == WIN_ICON_DOOM)
        pat = doom_icon16;
    else if (icon == WIN_ICON_SETTINGS)
        pat = settings_icon16;
    else if (icon == WIN_ICON_SHORTCUTS)
        pat = shortcuts_icon16;
    else if (icon == WIN_ICON_VIEWER)
        pat = viewer_icon16;
    else if (icon == WIN_ICON_PLAYER)
        pat = player_icon16;
    else if (icon == WIN_ICON_OPENTESTER)
        pat = opentester_icon16;
    else if (icon == WIN_ICON_OPENWITH)
        pat = openwith_icon16;
    else if (icon == WIN_ICON_AUDIO)
        pat = audio_icon16;
    else if (icon == WIN_ICON_TRAY)
        pat = app_icon16;
    else if (icon == WIN_ICON_BROWSER)
        pat = browser_icon16;
    else if (icon == 0)
        pat = file_icon16;
    else if (icon == WIN_ICON_SHUTDOWN)
        pat = shutdown_icon16;
    else if (icon == WIN_ICON_REBOOT)
        pat = reboot_icon16;
    if (scale < 1)
        scale = 1;
    if (!clip_hit(x, y, size, size))
        return;
    for (iy = 0; iy < 16; iy++) {
        for (ix = 0; ix < 16; ix++) {
            char ch = pat[iy][ix];
            unsigned int c;
            if (ch == '.' || ch == 0)
                continue;
            c = icon_pixel(ch);
            for (sy = 0; sy < scale; sy++)
                for (sx = 0; sx < scale; sx++)
                    px(x + ix * scale + sx, y + iy * scale + sy, c);
        }
    }
}

/* Быстрое копирование строки кадра: 64-битными парами пикселей, с
 * разворотом цикла. На TCG это вдвое дешевле, чем цикл по одному
 * unsigned int (именно блит окна при перетаскивании — самый горячий путь). */
static void copy_pixels(unsigned int *dst, const unsigned int *src, int n) {
    int q, i;
    if (n <= 0)
        return;
    q = n >> 1;
    if (q > 0) {
        u64a *d = (u64a *)dst;
        const u64a *s = (const u64a *)src;
        for (i = 0; i + 3 < q; i += 4) {
            d[i] = s[i];
            d[i + 1] = s[i + 1];
            d[i + 2] = s[i + 2];
            d[i + 3] = s[i + 3];
        }
        for (; i < q; i++)
            d[i] = s[i];
        dst += q * 2;
        src += q * 2;
    }
    if (n & 1)
        dst[0] = src[0];
}

/* Копирование поверхности окна в кадр: только видимая часть и только то, что
 * попало в прямоугольник изменений (координаты поверхности слота).
 * rw/rh <= 0 — менять клиентскую область целиком. */
static void blit_window_at(unsigned int slot, int wx, int wy, int ww, int wh,
                           int rx, int ry, int rw, int rh) {
    struct gfx_surface src = gfx_surface_for(slot);
    int body_h = wh - WIN_TITLE_H;
    int sx0, sy0, sx1, sy1, x0, y0, x1, y1, row;

    if (!src.px || body_h <= 0 || ww <= 0)
        return;
    if (rw <= 0 || rh <= 0) {
        rx = 0;
        ry = 0;
        rw = ww;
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
    if (sx1 > ww) sx1 = ww;
    if (sy1 > body_h) sy1 = body_h;
    if (sx0 >= sx1 || sy0 >= sy1)
        return;

    x0 = wx + sx0;
    y0 = wy + WIN_TITLE_H + sy0;
    x1 = wx + sx1;
    y1 = wy + WIN_TITLE_H + sy1;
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
    {
        int sc = x0 - wx;
        int n = x1 - x0;
        if (sc < 0)
            return;
        if (sc + n > src.w) n = src.w - sc;
        if (sc + n > ww) n = ww - sc;
        if (n <= 0)
            return;
        for (row = y0; row < y1; row++) {
            int sr = row - wy - WIN_TITLE_H;
            unsigned int *dst;
            unsigned int *sp;
            if (sr < 0 || sr >= src.h)
                continue;
            dst = fb + (unsigned)row * pitch_px + (unsigned)x0;
            sp = src.px + (unsigned)sr * src.stride + (unsigned)sc;
            copy_pixels(dst, sp, n);
        }
    }
}

static void blit_window(struct gfx_win *w, int rx, int ry, int rw, int rh) {
    blit_window_at(w->slot, w->x, w->y, (int)w->w, (int)w->h,
                   rx, ry, rw, rh);
}

/* ─── Рабочий стол ─────────────────────────────────────────────────────── */
static void draw_desktop_item(int idx, int selected) {
    struct desk_item *it = &desk_items[idx];
    int x, y, w, h;
    int icon = 0;
    int icon_size;
    int len = 0, lx, ly, i;

    if (!desktop_item_rect(idx, screen_w, screen_h, &x, &y, &w, &h))
        return;
    if (it->kind == DESK_ITEM_DIR) {
        icon = WIN_ICON_FILES;
    } else if (it->kind == DESK_ITEM_TEXT) {
        icon = WIN_ICON_EDITOR;
    } else if (it->kind == DESK_ITEM_SHORTCUT) {
        if (it->app_index >= 0 && it->app_index < DESK_APP_COUNT)
            icon = desk_apps[it->app_index].icon;
        else
            icon = WIN_ICON_SHORTCUTS;
    } else if (it->kind == DESK_ITEM_IMAGE) {
        icon = WIN_ICON_VIEWER;
    } else if (it->kind == DESK_ITEM_AUDIO) {
        icon = WIN_ICON_PLAYER;
    } else {
        icon = 0;
    }
    icon_size = (w < h ? w : h) / 2;
    if (icon_size > 64)
        icon_size = 64;
    if (icon_size < 16)
        icon_size = 16;
    draw_icon((unsigned int)icon, x + (w - icon_size) / 2,
              y + (gfx_cfg.icon_labels ? 4 : (h - icon_size) / 2), icon_size);
    if (!gfx_cfg.icon_labels)
        return;
    while (it->label[len] && len < 18)
        len++;
    lx = x + (w - len * 8) / 2;
    if (lx < x)
        lx = x;
    ly = y + h - 24;
    if (selected) {
        fill(lx - 2, ly - 1, len * 8 + 4, 18, gfx_cfg.icon_sel_bg);
        text_fg(lx, ly, it->label, gfx_cfg.icon_sel_text);
    } else {
        for (i = 0; i < len; i++)
            glyph_fg(lx + i * 8 + 1, ly + 1, (unsigned char)it->label[i],
                     gfx_cfg.icon_shadow);
        text_fg(lx, ly, it->label, gfx_cfg.icon_text);
    }
}

static void draw_desktop(void) {
    int i;
    if (!gfx_cfg.show_icons)
        return;
    for (i = 0; i < desk_item_count; i++)
        draw_desktop_item(i, i == frame_icon_sel);
}

static void draw_toast(void) {
    int len = 0, tw, x, y;
    if (!toast_text[0])
        return;
    while (toast_text[len])
        len++;
    tw = len * 8 + 24;
    x = (screen_w - tw) / 2;
    if (x < 0) x = 0;
    y = desk_taskbar_y(screen_h) - 42;
    if (y < 0) y = 0;
    fill(x + 3, y + 3, tw, 28, C_BLACK);
    fill(x, y, tw, 28, C_BTN_FACE);
    bevel_out(x, y, tw, 28);
    text_fg(x + 12, y + 6, toast_text, C_BTN_DARK);
}

/* ─── Меню Пуск ────────────────────────────────────────────────────────── */
static void draw_start_menu(void) {
    const char *side = gfx_cfg.menu_title;
    int mx = desk_menu_x();
    int mw = DESK_MENU_W;
    int mh = DESK_MENU_H;
    int my = desk_menu_y(screen_h);
    int len = 0, i, y0, x0;
    int ix, iw;

    if (!clip_hit(mx - 2, my - 2, mw + 8, mh + 8))
        return;

    fill(mx + 3, my + 3, mw, mh, C_BLACK);
    fill(mx, my, mw, mh, gfx_cfg.menu_bg);
    bevel_out(mx, my, mw, mh);
    fill(mx + 2, my + 2, DESK_MENU_STRIP - 2, mh - 4, gfx_cfg.menu_strip_bg);

    while (side[len] && len < (mh - 16) / 8)
        len++;
    y0 = my + (mh - len * 8) / 2;
    x0 = mx + 2 + (DESK_MENU_STRIP - 2 - 16) / 2;
    for (i = 0; i < len; i++)
        glyph_rot(x0, y0 + (len - 1 - i) * 8,
                  (unsigned char)side[i], gfx_cfg.menu_strip_text,
                  gfx_cfg.menu_strip_bg);

    ix = mx + DESK_MENU_STRIP;
    iw = mw - DESK_MENU_STRIP - 4;
    {
        int ord = 0;
        for (i = 0; i < DESK_APP_COUNT; i++) {
            int iy;
            const struct desk_app *a = &desk_apps[i];
            int sel;
            if (!desk_app_visible(i))
                continue;
            iy = desk_menu_item_y(screen_h, ord++);
            sel = (i == frame_menu_hover);
            if (sel) {
                fill(ix, iy, iw, DESK_MENU_ITEM_H, gfx_cfg.menu_hilite_bg);
                draw_icon(a->icon, ix + 8, iy + 7, 16);
                text_fg(ix + 30, iy + 7, a->name, gfx_cfg.menu_hilite_text);
            } else {
                draw_icon(a->icon, ix + 8, iy + 7, 16);
                text_fg(ix + 30, iy + 7, a->name, gfx_cfg.menu_text);
            }
        }
    }
    {
        int sep = desk_menu_sep_y(screen_h);
        fill(ix, sep, iw, 1, gfx_cfg.menu_sep_dark);
        fill(ix, sep + 1, iw, 1, gfx_cfg.menu_sep_light);
        for (i = 0; i < DESK_MENU_POWER_COUNT; i++) {
            int id = DESK_MENU_POWER_SHUTDOWN + i;
            int iy = desk_menu_power_y(screen_h, i);
            const char *label = (i == 0) ? gfx_cfg.shutdown_label
                                         : gfx_cfg.reboot_label;
            unsigned int icon = (i == 0) ? WIN_ICON_SHUTDOWN : WIN_ICON_REBOOT;
            int sel = (id == frame_menu_hover);
            if (sel) {
                fill(ix, iy, iw, DESK_MENU_ITEM_H, gfx_cfg.menu_hilite_bg);
                draw_icon(icon, ix + 8, iy + 7, 16);
                text_fg(ix + 30, iy + 7, label, gfx_cfg.menu_hilite_text);
            } else {
                draw_icon(icon, ix + 8, iy + 7, 16);
                text_fg(ix + 30, iy + 7, label, gfx_cfg.menu_text);
            }
        }
    }
}

/* ─── Трей: иконки, всплывающее меню и ползунок ───────────────────────── */
static unsigned int tray_title_hash(const struct gfx_tray_icon *t) {
    unsigned int h = 2166136261u;
    int i;
    for (i = 0; i < TRAY_TITLE_MAX && t->title[i]; i++) {
        h ^= (unsigned int)(unsigned char)t->title[i];
        h *= 16777619u;
    }
    return h;
}

static int tray_popup_find(const struct gfx_tray_icon *tray, int *out_slot,
                           int *px, int *py) {
    int i, count = 0, idx = 0;
    for (i = 0; i < TRAY_MAX; i++)
        if (tray[i].used)
            count++;
    for (i = 0; i < TRAY_MAX; i++) {
        if (!tray[i].used)
            continue;
        if (tray[i].menu_open && tray[i].menu_kind == TRAY_MENU_SLIDER) {
            desk_tray_popup_rect_at(idx, count, screen_w, screen_h, px, py);
            *out_slot = i;
            return 1;
        }
        idx++;
    }
    return 0;
}

static void draw_tray_popup(void) {
    int slot = -1, px = 0, py = 0;
    int tx, tw, ty, th, lo, hi, val, span, wfill, kx;
    int tlen, plen;
    char title[TRAY_TITLE_MAX];
    char pct[8];
    int i;
    if (!tray_popup_find(frame_tray, &slot, &px, &py))
        return;
    fill(px + 3, py + 3, DESK_TRAY_POPUP_W, DESK_TRAY_POPUP_H, C_BTN_SHADOW);
    fill(px, py, DESK_TRAY_POPUP_W, DESK_TRAY_POPUP_H, C_BTN_FACE);
    bevel_out(px, py, DESK_TRAY_POPUP_W, DESK_TRAY_POPUP_H);

    tlen = 0;
    while (tlen < TRAY_TITLE_MAX - 1 && tlen < 18 && frame_tray[slot].title[tlen]) {
        title[tlen] = frame_tray[slot].title[tlen];
        tlen++;
    }
    title[tlen] = 0;
    if (tlen > 0)
        text_fg(px + 12, py + 10, title, C_BLACK);

    lo = frame_tray[slot].value_min;
    hi = frame_tray[slot].value_max;
    val = frame_tray[slot].value;
    if (val < lo) val = lo;
    if (val > hi) val = hi;
    {
        int v = val;
        char *p = pct;
        if (hi <= lo) v = 0;
        if (v < 0) { *p++ = '-'; v = -v; }
        if (v >= 100) {
            *p++ = (char)('0' + (v / 100) % 10);
            *p++ = (char)('0' + (v / 10) % 10);
            *p++ = (char)('0' + v % 10);
        } else if (v >= 10) {
            *p++ = (char)('0' + v / 10);
            *p++ = (char)('0' + v % 10);
        } else {
            *p++ = (char)('0' + v);
        }
        if (lo == 0 && hi == 100)
            *p++ = '%';
        plen = (int)(p - pct);
        text_fg(px + DESK_TRAY_POPUP_W - 12 - plen * 8, py + 10, pct, C_BLACK);
    }

    tx = px + DESK_TRAY_SLIDER_X;
    tw = DESK_TRAY_POPUP_W - 2 * DESK_TRAY_SLIDER_X;
    ty = py + DESK_TRAY_SLIDER_TRACK_Y;
    th = DESK_TRAY_SLIDER_TRACK_H;
    fill(tx, ty, tw, th, C_WHITE);
    hline(tx, ty, tw, C_BTN_SHADOW);
    vline(tx, ty, th, C_BTN_SHADOW);
    hline(tx, ty + th - 1, tw, C_BTN_LIGHT);
    vline(tx + tw - 1, ty, th, C_BTN_LIGHT);
    if (hi > lo) {
        span = hi - lo;
        wfill = (val - lo) * (tw - 2) / span;
        if (wfill < 0) wfill = 0;
        if (wfill > tw - 2) wfill = tw - 2;
    } else {
        span = 1;
        wfill = 0;
    }
    if (wfill > 0)
        fill(tx + 1, ty + 1, wfill, th - 2, C_HILITE);
    kx = tx + (hi > lo ? (val - lo) * (tw - 1) / (hi - lo) : 0) - 5;
    if (kx < tx - 5) kx = tx - 5;
    if (kx > tx + tw - 5) kx = tx + tw - 5;
    draw_button(kx, ty - 7, 10, th + 14, 0);
    (void)i;
    (void)span;
}

/* ─── Панель задач ─────────────────────────────────────────────────────── */
static void draw_taskbar(void) {
    int by = desk_taskbar_y(screen_h);
    int sx = DESK_START_X;
    int sy = desk_start_y(screen_h);
    int pressed = frame_menu_open ? 1 : 0;
    int lx, ly, tx, ty, n, tw, idx, i;
    int maxch;
    char t[32];

    if (!clip_hit(0, by, screen_w, DESK_TASKBAR_H))
        return;

    fill(0, by, screen_w, DESK_TASKBAR_H, gfx_cfg.taskbar_bg);
    hline(0, by, screen_w, gfx_cfg.taskbar_light);
    hline(0, by + 1, screen_w, C_WHITE);

    draw_button(sx, sy, DESK_START_W, DESK_START_H, pressed);
    lx = sx + 8 + pressed;
    ly = sy + 7 + pressed;
    fill(lx, ly, 5, 5, gfx_cfg.start_logo_a);
    fill(lx + 6, ly, 5, 5, gfx_cfg.start_logo_b);
    fill(lx, ly + 6, 5, 5, gfx_cfg.start_logo_c);
    fill(lx + 6, ly + 6, 5, 5, gfx_cfg.start_logo_d);
    text_fg(sx + 24 + pressed, sy + 5 + pressed, gfx_cfg.start_label,
            gfx_cfg.btn_text);

    n = 0;
    for (i = 0; i < MAX_WIN; i++)
        if (desk_win_open(&frame_wins[i]))
            n++;
    tw = desk_task_btn_w(n, screen_w);
    idx = 0;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &frame_wins[i];
        int bx, byy, active, tl;
        if (!desk_win_open(w))
            continue;
        bx = desk_task_btn_x(idx, n, screen_w);
        byy = by + DESK_TASK_Y_OFF;
        active = (w->flags & WIN_FOCUSED) && !(w->flags & WIN_MINIMIZED);
        draw_button(bx, byy, tw, DESK_TASK_H, active);
        draw_icon(w->icon, bx + 4, byy + 4, 16);
        tl = 0;
        while (tl < MAX_TITLE && w->title[tl]) {
            t[tl] = w->title[tl];
            tl++;
        }
        t[tl] = 0;
        maxch = (tw - 24 - 4) / 8;
        if (maxch < 0)
            maxch = 0;
        if (tl > maxch) {
            tl = maxch;
            t[tl] = 0;
        }
        text_fg_n(bx + 23 + active, byy + 4 + active, t, tl,
                  gfx_cfg.taskbar_text);
        idx++;
    }

    {
        int tray_n = 0, ci = 0, tray_total_w, ttx;
        ty = by + DESK_TASK_Y_OFF;
        for (i = 0; i < TRAY_MAX; i++)
            if (frame_tray[i].used)
                tray_n++;
        tray_total_w = (gfx_cfg.show_clock ? DESK_TRAY_W : 0) +
                       desk_tray_icons_block_w(tray_n);
        if (tray_total_w > 0) {
            ttx = screen_w - DESK_TRAY_MARGIN - tray_total_w;
            fill(ttx, ty, tray_total_w, DESK_TASK_H, gfx_cfg.tray_bg);
            bevel_in(ttx, ty, tray_total_w, DESK_TASK_H);
        }
        if (gfx_cfg.show_clock) {
            int cx;
            tx = desk_clock_x_at(tray_n, screen_w);
            cx = tx + (DESK_TRAY_W - 64) / 2;
            if (cx < tx + 2)
                cx = tx + 2;
            text_fg(cx, ty + 4, clock_text, gfx_cfg.taskbar_text);
        }
        for (i = 0; i < TRAY_MAX; i++) {
            int bx, byy, bw, bh, open;
            unsigned int ic;
            if (!frame_tray[i].used)
                continue;
            desk_tray_icon_rect_at(ci, tray_n, screen_w, screen_h,
                                   &bx, &byy, &bw, &bh);
            open = frame_tray[i].menu_open &&
                   frame_tray[i].menu_kind == TRAY_MENU_SLIDER;
            fill(bx + 1, byy + 1, bw - 2, bh - 2, gfx_cfg.tray_bg);
            if (open)
                bevel_in(bx, byy, bw, bh);
            ic = frame_tray[i].icon ? frame_tray[i].icon : WIN_ICON_TRAY;
            draw_icon(ic, bx + (bw - 16) / 2, byy + (bh - 16) / 2, 16);
            ci++;
        }
    }
}

/* ─── Окна ─────────────────────────────────────────────────────────────── */
static void draw_caption_button(int x, int y, int type) {
    int i;
    unsigned int ink = gfx_cfg.btn_text;
    draw_button(x, y, WIN_BTN_W, WIN_BTN_H, 0);
    if (type == 0) {
        fill(x + 4, y + 9, 8, 2, ink);
    } else if (type == 1) {
        hline(x + 4, y + 3, 8, ink);
        hline(x + 4, y + 4, 8, ink);
        hline(x + 4, y + 9, 8, ink);
        vline(x + 4, y + 3, 7, ink);
        vline(x + 11, y + 3, 7, ink);
    } else if (type == 2) {
        hline(x + 4, y + 3, 7, ink);
        vline(x + 4, y + 3, 6, ink);
        vline(x + 10, y + 3, 6, ink);
        hline(x + 4, y + 8, 7, ink);
        fill(x + 6, y + 5, 7, 5, C_BTN_FACE);
        hline(x + 6, y + 5, 7, ink);
        hline(x + 6, y + 10, 7, ink);
        vline(x + 6, y + 5, 6, ink);
        vline(x + 12, y + 5, 6, ink);
    } else {
        for (i = 0; i < 7; i++) {
            px(x + 4 + i, y + 4 + i, ink);
            px(x + 10 - i, y + 4 + i, ink);
        }
    }
}

static void draw_window(struct gfx_win *w) {
    int x = w->x, y = w->y;
    int ww = (int)w->w, wh = (int)w->h;
    unsigned int flags = w->flags;
    unsigned int slot = w->slot;
    int active = (flags & WIN_FOCUSED) != 0;
    char t[32];
    int n = 0, maxch, bxp, byp;

    if (ww <= 0 || wh <= 0)
        return;
    if (!clip_hit(x - 3, y - 3, ww + 8, wh + 8))
        return;
    while (n < MAX_TITLE && w->title[n]) {
        t[n] = w->title[n];
        n++;
    }
    t[n] = 0;

    /* Тень и объёмная рамка окна. */
    fill(x + 4, y + wh + 1, ww, 3, gfx_cfg.win_shadow);
    fill(x + ww + 1, y + 4, 3, wh, gfx_cfg.win_shadow);
    hline(x - 2, y - 2, ww + 4, gfx_cfg.win_border_light);
    vline(x - 2, y - 2, wh + 4, gfx_cfg.win_border_light);
    hline(x - 2, y + wh + 1, ww + 4, gfx_cfg.win_border_dark);
    vline(x + ww + 1, y - 2, wh + 4, gfx_cfg.win_border_dark);
    hline(x - 1, y - 1, ww + 2, gfx_cfg.win_border_white);
    vline(x - 1, y - 1, wh + 2, gfx_cfg.win_border_white);
    hline(x - 1, y + wh, ww + 2, gfx_cfg.win_border_shadow);
    vline(x + ww, y - 1, wh + 2, gfx_cfg.win_border_shadow);

    if (active)
        gradient_h(x, y, ww, WIN_TITLE_H, gfx_cfg.title_act_l,
                   gfx_cfg.title_act_r);
    else
        fill(x, y, ww, WIN_TITLE_H, gfx_cfg.title_inact);

    maxch = (ww - (3 * (WIN_BTN_W + WIN_BTN_GAP) + WIN_BTN_RIGHT) - 12) / 8;
    if (maxch < 0)
        maxch = 0;
    if (n > maxch)
        n = maxch;
    text_fg_n(x + 4, y + 2, t, n,
              active ? gfx_cfg.title_text : gfx_cfg.title_text_off);

    byp = y + (WIN_TITLE_H - WIN_BTN_H) / 2;
    bxp = x + ww - WIN_BTN_RIGHT - WIN_BTN_W;
    draw_caption_button(bxp, byp, 3);
    bxp -= WIN_BTN_W + WIN_BTN_GAP;
    draw_caption_button(bxp, byp, (flags & WIN_MAXIMIZED) ? 2 : 1);
    bxp -= WIN_BTN_W + WIN_BTN_GAP;
    draw_caption_button(bxp, byp, 0);

    blit_window_at(slot, x, y, ww, wh, 0, 0, 0, 0);
}

/* Порядок отрисовки: по z, меньшие — ниже. */
static int visible_order(int *order) {
    int n = 0, i, j;

    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &frame_wins[i];
        if (desk_win_visible(w))
            order[n++] = i;
    }
    for (i = 1; i < n; i++) {
        int v = order[i];
        j = i - 1;
        while (j >= 0 && frame_wins[order[j]].z > frame_wins[v].z) {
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
    for (i = 0; i < n; i++) {
        if (order[i] == skip_window)
            continue;
        draw_window(&frame_wins[order[i]]);
    }
}

/* Перерисовывает ровно прямоугольник (x, y, w, h): заливает его фоном и
 * заново рисует все слои — рабочий стол, окна, меню и панель задач — уже в
 * границах этой области. */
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
    draw_desktop();
    draw_windows();
    if (frame_menu_open)
        draw_start_menu();
    draw_taskbar();
    draw_tray_popup();
    draw_toast();

    clip_full();
    cursor_valid = 0;
    cursor_pending = 1;
}

static void compose(void) {
    compose_region(0, 0, screen_w, screen_h);
}

/* ─── Повреждения от смены раскладки ───────────────────────────────────── */
struct prev_win {
    unsigned int magic, state, z, flags, close_req, slot, kind, icon;
    int x, y;
    unsigned int w, h;
    unsigned int title_hash;
};

static unsigned int title_hash_of(const char *title) {
    unsigned int h = 2166136261u;
    int i;
    for (i = 0; i < 32 && title[i]; i++) {
        h ^= (unsigned int)(unsigned char)title[i];
        h *= 16777619u;
    }
    return h;
}

static struct prev_win prev[MAX_WIN];
static unsigned int prev_menu_open;
static int prev_menu_hover, prev_icon_sel;

/* Снимок таблицы окон на один кадр. WM двигает окно из другого процесса,
 * и если читать WINS[i].x/y отдельно при расчёте damage, при отрисовке и при
 * обновлении prev, окно между этими чтениями успевает сдвинуться. Поэтому
 * все чтения геометрии за кадр идут из frame_wins. */
static void capture_frame(void) {
    int i;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        frame_wins[i].magic = w->magic;
        frame_wins[i].id = w->id;
        frame_wins[i].x = w->x;
        frame_wins[i].y = w->y;
        frame_wins[i].w = w->w;
        frame_wins[i].h = w->h;
        frame_wins[i].z = w->z;
        frame_wins[i].pid = w->pid;
        frame_wins[i].slot = w->slot;
        frame_wins[i].flags = w->flags;
        frame_wins[i].dirty = w->dirty;
        frame_wins[i].close_req = w->close_req;
        frame_wins[i].state = w->state;
        frame_wins[i].dmg_x = w->dmg_x;
        frame_wins[i].dmg_y = w->dmg_y;
        frame_wins[i].dmg_w = w->dmg_w;
        frame_wins[i].dmg_h = w->dmg_h;
        frame_wins[i].kind = w->kind;
        frame_wins[i].icon = w->icon;
        for (int j = 0; j < 32; j++)
            frame_wins[i].title[j] = w->title[j];
    }
    frame_menu_open = UI->menu_open;
    frame_menu_hover = UI->menu_hover;
    frame_icon_sel = UI->icon_sel;
    for (i = 0; i < TRAY_MAX; i++) {
        struct gfx_tray_icon *t = &frame_tray[i];
        volatile struct gfx_tray_icon *u = &UI->tray[i];
        t->used = u->used;
        t->pid = u->pid;
        t->icon = u->icon;
        t->pad = u->pad;
        t->click_seq = u->click_seq;
        t->menu_open = u->menu_open;
        t->menu_kind = u->menu_kind;
        t->value = u->value;
        t->value_min = u->value_min;
        t->value_max = u->value_max;
        t->value_seq = u->value_seq;
        for (int j = 0; j < TRAY_TITLE_MAX; j++)
            t->title[j] = u->title[j];
    }
}

static void snapshot_prev(void) {
    int i;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &frame_wins[i];
        prev[i].magic = w->magic;
        prev[i].state = w->state;
        prev[i].z = w->z;
        prev[i].flags = w->flags;
        prev[i].close_req = w->close_req;
        prev[i].slot = w->slot;
        prev[i].kind = w->kind;
        prev[i].icon = w->icon;
        prev[i].x = w->x;
        prev[i].y = w->y;
        prev[i].w = w->w;
        prev[i].h = w->h;
        prev[i].title_hash = title_hash_of(w->title);
    }
    prev_menu_open = frame_menu_open;
    prev_menu_hover = frame_menu_hover;
    prev_icon_sel = frame_icon_sel;
    for (i = 0; i < 8; i++)
        prev_clock[i] = clock_text[i];
    for (i = 0; i < TRAY_MAX; i++) {
        prev_tray[i].used = frame_tray[i].used;
        prev_tray[i].pid = frame_tray[i].pid;
        prev_tray[i].icon = frame_tray[i].icon;
        prev_tray[i].menu_open = frame_tray[i].menu_open;
        prev_tray[i].menu_kind = frame_tray[i].menu_kind;
        prev_tray[i].value = frame_tray[i].value;
        prev_tray[i].value_min = frame_tray[i].value_min;
        prev_tray[i].value_max = frame_tray[i].value_max;
        for (int j = 0; j < TRAY_TITLE_MAX; j++)
            prev_tray[i].title[j] = frame_tray[i].title[j];
    }
}

static int tray_visual_changed(void) {
    int i;
    for (i = 0; i < TRAY_MAX; i++) {
        const struct gfx_tray_icon *a = &prev_tray[i];
        const struct gfx_tray_icon *b = &frame_tray[i];
        if (a->used != b->used || a->pid != b->pid ||
            a->icon != b->icon || a->menu_kind != b->menu_kind ||
            a->menu_open != b->menu_open || a->value != b->value ||
            a->value_min != b->value_min || a->value_max != b->value_max ||
            tray_title_hash(a) != tray_title_hash(b))
            return 1;
    }
    return 0;
}

#define MAX_DAMAGE 64

static int add_damage(int rects[][4], int n, int x, int y, int w, int h) {
    if (n >= MAX_DAMAGE || w <= 0 || h <= 0)
        return n;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > screen_w) w = screen_w - x;
    if (y + h > screen_h) h = screen_h - y;
    if (w <= 0 || h <= 0)
        return n;
    rects[n][0] = x;
    rects[n][1] = y;
    rects[n][2] = w;
    rects[n][3] = h;
    return n + 1;
}

/* Область, которую надо перерисовать из-за изменения раскладки. */
static int damage_from_prev(int rects[][4]) {
    int n = 0;
    int bar_changed = 0;
    int i;

    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &frame_wins[i];
        struct prev_win *p = &prev[i];
        int title_changed = p->title_hash != title_hash_of(w->title);
        int changed = (p->magic != w->magic) || (p->state != w->state) ||
                      (p->x != w->x) || (p->y != w->y) ||
                      (p->w != w->w) || (p->h != w->h) ||
                      (p->z != w->z) || (p->flags != w->flags) ||
                      (p->close_req != w->close_req) || (p->slot != w->slot) ||
                      (p->kind != w->kind) || (p->icon != w->icon) ||
                      title_changed;
        int old_vis, new_vis;
        int ox, oy, ow, oh, nx, ny, nw, nh;

        if ((p->magic != w->magic) || (p->state != w->state) ||
            (p->flags != w->flags) || (p->kind != w->kind) ||
            (p->icon != w->icon) || title_changed)
            bar_changed = 1;
        if (!changed)
            continue;

        old_vis = p->magic == WIN_MAGIC && p->state != WIN_FREE &&
                  (p->flags & WIN_VISIBLE) && !(p->flags & WIN_MINIMIZED);
        new_vis = w->magic == WIN_MAGIC && w->state != WIN_FREE &&
                  (w->flags & WIN_VISIBLE) && !(w->flags & WIN_MINIMIZED);
        ox = p->x - 8; oy = p->y - 8;
        ow = (int)p->w + 16; oh = (int)p->h + 16;
        nx = w->x - 8; ny = w->y - 8;
        nw = (int)w->w + 16; nh = (int)w->h + 16;

        if (!new_vis) {
            if (old_vis)
                n = add_damage(rects, n, ox, oy, ow, oh);
            continue;
        }
        if (!old_vis) {
            n = add_damage(rects, n, nx, ny, nw, nh);
            continue;
        }
        {
            /* Одна общая область старого и нового положения: так меньше
             * вызовов compose_region, и клиентская область нового окна
             * целиком попадает в damage (её dirty не приходится блитить
             * второй раз). */
            int ux0 = ox < nx ? ox : nx;
            int uy0 = oy < ny ? oy : ny;
            int ux1 = (ox + ow) > (nx + nw) ? (ox + ow) : (nx + nw);
            int uy1 = (oy + oh) > (ny + nh) ? (oy + oh) : (ny + nh);
            n = add_damage(rects, n, ux0, uy0, ux1 - ux0, uy1 - uy0);
        }
    }
    if (bar_changed)
        n = add_damage(rects, n, 0, desk_taskbar_y(screen_h),
                       screen_w, DESK_TASKBAR_H);

    if (prev_menu_open != frame_menu_open ||
        (frame_menu_open && prev_menu_hover != frame_menu_hover)) {
        n = add_damage(rects, n, desk_menu_x() - 3,
                       desk_menu_y(screen_h) - 3,
                       DESK_MENU_W + 8, DESK_MENU_H + 8);
    }
    if (prev_icon_sel != frame_icon_sel && gfx_cfg.show_icons) {
        int rx, ry, rw, rh;
        if (prev_icon_sel >= 0 &&
            desktop_item_rect(prev_icon_sel, screen_w, screen_h,
                              &rx, &ry, &rw, &rh))
            n = add_damage(rects, n, rx - 4, ry - 4, rw + 8, rh + 8);
        if (frame_icon_sel >= 0 &&
            desktop_item_rect(frame_icon_sel, screen_w, screen_h,
                              &rx, &ry, &rw, &rh))
            n = add_damage(rects, n, rx - 4, ry - 4, rw + 8, rh + 8);
    }
    if (tray_visual_changed()) {
        int px, py, slot;
        n = add_damage(rects, n, 0, desk_taskbar_y(screen_h),
                       screen_w, DESK_TASKBAR_H);
        if (tray_popup_find(prev_tray, &slot, &px, &py))
            n = add_damage(rects, n, px - 4, py - 4,
                           DESK_TRAY_POPUP_W + 10, DESK_TRAY_POPUP_H + 10);
        if (tray_popup_find(frame_tray, &slot, &px, &py))
            n = add_damage(rects, n, px - 4, py - 4,
                           DESK_TRAY_POPUP_W + 10, DESK_TRAY_POPUP_H + 10);
    }
    if (gfx_cfg.show_clock) {
        for (i = 0; i < 8; i++) {
            if (prev_clock[i] != clock_text[i]) {
                int tray_n = 0;
                int tx, ty;
                for (int k = 0; k < TRAY_MAX; k++)
                    if (frame_tray[k].used)
                        tray_n++;
                tx = desk_clock_x_at(tray_n, screen_w);
                ty = desk_taskbar_y(screen_h) + DESK_TASK_Y_OFF;
                n = add_damage(rects, n, tx - 2, ty - 2,
                               DESK_TRAY_W + 4, DESK_TASK_H + 4);
                break;
            }
        }
    }
    return n;
}

/* Клиентская область окна целиком внутри хотя бы одного прямоугольника? */
static int body_inside_any(struct gfx_win *w, int rects[][4], int nrects) {
    int x = w->x;
    int y = w->y + WIN_TITLE_H;
    int ww = (int)w->w;
    int hh = (int)w->h - WIN_TITLE_H;
    int k;
    if (ww <= 0 || hh <= 0)
        return 0;
    for (k = 0; k < nrects; k++) {
        if (x >= rects[k][0] && y >= rects[k][1] &&
            x + ww <= rects[k][0] + rects[k][2] &&
            y + hh <= rects[k][1] + rects[k][3])
            return 1;
    }
    return 0;
}

/* Разность двух прямоугольников: до четырёх полос `old` вне `new`. */
static int subtract_rect(int ox, int oy, int ow, int oh,
                         int nx, int ny, int nw, int nh, int out[][4]) {
    int n = 0;
    int ix0 = ox > nx ? ox : nx;
    int iy0 = oy > ny ? oy : ny;
    int ix1 = (ox + ow) < (nx + nw) ? (ox + ow) : (nx + nw);
    int iy1 = (oy + oh) < (ny + nh) ? (oy + oh) : (ny + nh);
    if (ix0 >= ix1 || iy0 >= iy1) {
        out[0][0] = ox; out[0][1] = oy;
        out[0][2] = ow; out[0][3] = oh;
        return 1;
    }
    if (iy0 > oy) {
        out[n][0] = ox; out[n][1] = oy;
        out[n][2] = ow; out[n][3] = iy0 - oy;
        n++;
    }
    if (iy1 < oy + oh) {
        out[n][0] = ox; out[n][1] = iy1;
        out[n][2] = ow; out[n][3] = oy + oh - iy1;
        n++;
    }
    if (ix0 > ox) {
        out[n][0] = ox; out[n][1] = iy0;
        out[n][2] = ix0 - ox; out[n][3] = iy1 - iy0;
        n++;
    }
    if (ix1 < ox + ow) {
        out[n][0] = ix1; out[n][1] = iy0;
        out[n][2] = ox + ow - ix1; out[n][3] = iy1 - iy0;
        n++;
    }
    return n;
}

/* Быстрая перерисовка одного перетаскиваемого окна: вместо полного
 * compose_region по всей площади окна восстанавливаем только старые полосы
 * вне нового положения, узкую рамку/тень вокруг новой клиентской области
 * (чтобы не оставалось старых пикселей в прозрачных углах), и один раз
 * блитим само окно. */
static void redraw_drag(int idx) {
    struct gfx_win *w = &frame_wins[idx];
    int ox = prev[idx].x - 2, oy = prev[idx].y - 2;
    int ow = (int)prev[idx].w + 6, oh = (int)prev[idx].h + 6;
    int nx = w->x - 2, ny = w->y - 2;
    int nw = (int)w->w + 6, nh = (int)w->h + 6;
    int bx = w->x, by = w->y, bw = (int)w->w, bh = (int)w->h;
    int strips[4][4];
    int ns, k;

    clip_full();
    cursor_restore();

    skip_window = idx;
    ns = subtract_rect(ox, oy, ow, oh, nx, ny, nw, nh, strips);
    for (k = 0; k < ns; k++)
        compose_region(strips[k][0], strips[k][1], strips[k][2], strips[k][3]);

    /* Рамка/тень вокруг нового тела окна: верх 2, низ 4, бока 2/4. */
    compose_region(nx, ny, nw, 2);
    compose_region(nx, by, 2, bh);
    compose_region(bx + bw, by, 4, bh);
    compose_region(nx, by + bh, nw, 4);
    skip_window = -1;

    clip_x0 = nx;
    clip_y0 = ny;
    clip_x1 = nx + nw;
    clip_y1 = ny + nh;
    draw_window(w);
    clip_full();
    cursor_valid = 0;
    cursor_pending = 1;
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
        struct gfx_win *o = &frame_wins[i];
        if (o == w || !desk_win_visible(o) || o->z <= w->z)
            continue;
        if (rect_hit(o->x, o->y, (int)o->w, (int)o->h,
                     w->x, w->y + WIN_TITLE_H, (int)w->w,
                     (int)w->h - WIN_TITLE_H))
            return 1;
    }
    return 0;
}

/* ─── Перетаскивание окна (быстрый путь без круга через WM) ────────────── */
static void drag_window_update(struct gfx_mouse *m) {
    int idx = UI->drag_win;
    int x, y, dx, dy, nx, ny, maxx, maxy, work_h;
    struct gfx_win *w;

    if (idx < 0 || idx >= MAX_WIN || m->magic != MOUSE_MAGIC ||
        !(m->buttons & MOUSE_LEFT))
        return;
    w = &WINS[idx];
    if (!desk_win_visible(w))
        return;
    x = m->x;
    y = m->y;
    dx = UI->drag_dx;
    dy = UI->drag_dy;
    work_h = desk_taskbar_y(screen_h);

    if (w->flags & WIN_MAXIMIZED) {
        int rw = (int)w->restore_w, rh = (int)w->restore_h;
        int rx, ry, mdx, mdy;
        mdx = x - UI->drag_ox;
        if (mdx < 0) mdx = -mdx;
        mdy = y - UI->drag_oy;
        if (mdy < 0) mdy = -mdy;
        if (mdx < gfx_cfg.drag_threshold && mdy < gfx_cfg.drag_threshold)
            return;
        if (rw <= 0 || rh <= 0) {
            rw = 760;
            rh = 540;
        }
        if (rw > screen_w) rw = screen_w;
        if (rh > work_h) rh = work_h;
        if (rw > (int)POOL->w) rw = (int)POOL->w;
        if (rh > (int)POOL->h) rh = (int)POOL->h;
        rx = dx * rw / (int)w->w;
        ry = dy;
        if (ry > rh - WIN_TITLE_H)
            ry = rh - WIN_TITLE_H;
        if (ry < 0) ry = 0;
        w->flags &= ~WIN_MAXIMIZED;
        w->w = (unsigned int)rw;
        w->h = (unsigned int)rh;
        dx = rx;
        dy = ry;
        UI->drag_dx = dx;
        UI->drag_dy = dy;
        w->dirty++;
    }

    nx = x - dx;
    ny = y - dy;
    if (nx < 0) nx = 0;
    maxx = screen_w - (int)w->w;
    if (maxx < 0) maxx = 0;
    if (nx > maxx) nx = maxx;
    if (ny < 0) ny = 0;
    maxy = work_h - (int)w->h;
    if (maxy < 0) maxy = 0;
    if (ny > maxy) ny = maxy;
    if (nx != w->x || ny != w->y) {
        w->x = nx;
        w->y = ny;
        w->dirty++;
    }
}

static void resize_window_update(struct gfx_mouse *m) {
    int idx = UI->drag_win;
    int edges = UI->drag_edges;
    int x0, y0, w0, h0, dx, dy, nx, ny, nw, nh;
    int max_w, max_h, work_h;
    struct gfx_win *w;

    if (idx < 0 || idx >= MAX_WIN || m->magic != MOUSE_MAGIC ||
        !(m->buttons & MOUSE_LEFT) || edges == 0)
        return;
    w = &WINS[idx];
    if (!desk_win_visible(w) || (w->flags & WIN_MAXIMIZED))
        return;

    x0 = UI->drag_x0;
    y0 = UI->drag_y0;
    w0 = UI->drag_w0;
    h0 = UI->drag_h0;
    dx = m->x - UI->drag_ox;
    dy = m->y - UI->drag_oy;
    nx = x0;
    ny = y0;
    nw = w0;
    nh = h0;
    max_w = screen_w;
    if ((int)POOL->w < max_w)
        max_w = (int)POOL->w;
    work_h = desk_taskbar_y(screen_h);
    max_h = work_h;
    if ((int)POOL->h < max_h)
        max_h = (int)POOL->h;

    if (edges & WIN_RESIZE_L) {
        nx = x0 + dx;
        if (nx < 0)
            nx = 0;
        nw = x0 + w0 - nx;
        if (nw < WIN_MIN_W) {
            nw = WIN_MIN_W;
            nx = x0 + w0 - nw;
            if (nx < 0) {
                nx = 0;
                nw = x0 + w0;
            }
        }
        if (nw > max_w) {
            nw = max_w;
            nx = x0 + w0 - nw;
            if (nx < 0) {
                nx = 0;
                nw = x0 + w0;
            }
        }
    }
    if (edges & WIN_RESIZE_R) {
        nw = w0 + dx;
        if (nw < WIN_MIN_W)
            nw = WIN_MIN_W;
        if (nx + nw > max_w)
            nw = max_w - nx;
        if (nw < WIN_MIN_W)
            nw = WIN_MIN_W;
    }
    if (edges & WIN_RESIZE_T) {
        ny = y0 + dy;
        if (ny < 0)
            ny = 0;
        nh = y0 + h0 - ny;
        if (nh < WIN_MIN_H) {
            nh = WIN_MIN_H;
            ny = y0 + h0 - nh;
            if (ny < 0) {
                ny = 0;
                nh = y0 + h0;
            }
        }
        if (nh > max_h) {
            nh = max_h;
            ny = y0 + h0 - nh;
            if (ny < 0) {
                ny = 0;
                nh = y0 + h0;
            }
        }
    }
    if (edges & WIN_RESIZE_B) {
        nh = h0 + dy;
        if (nh < WIN_MIN_H)
            nh = WIN_MIN_H;
        if (ny + nh > max_h)
            nh = max_h - ny;
        if (nh < WIN_MIN_H)
            nh = WIN_MIN_H;
    }
    if (nx != w->x || ny != w->y ||
        nw != (int)w->w || nh != (int)w->h) {
        w->x = nx;
        w->y = ny;
        w->w = (unsigned int)nw;
        w->h = (unsigned int)nh;
        w->dirty++;
    }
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
static const char *cursor_h[16] = {
    "............",
    "............",
    "............",
    "............",
    "............",
    "............",
    "..#......#..",
    ".##......##.",
    "############",
    "############",
    ".##......##.",
    "..#......#..",
    "............",
    "............",
    "............",
    "............",
};
static const char *cursor_v[16] = {
    "............",
    "............",
    ".....##.....",
    "....####....",
    "...##..##...",
    "..#......#..",
    "............",
    "............",
    "............",
    "............",
    "..#......#..",
    "...##..##...",
    "....####....",
    ".....##.....",
    "............",
    "............",
};
static const char *cursor_d1[16] = {
    "............",
    ".##.........",
    "####........",
    ".###........",
    "..###.......",
    "...###......",
    "....###.....",
    ".....###....",
    "......###...",
    ".......###..",
    "........###.",
    "........####",
    ".........###",
    "............",
    "............",
    "............",
};
static const char *cursor_d2[16] = {
    "............",
    ".........##.",
    "........####",
    "........###.",
    ".......###..",
    "......###...",
    ".....###....",
    "....###.....",
    "...###......",
    "..###.......",
    ".###........",
    "####........",
    "###.........",
    "............",
    "............",
    "............",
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

static int cursor_edges_at(int x, int y) {
    int i, best = -1;
    unsigned int bz = 0;
    if (UI->drag_mode == UI_DRAG_RESIZE)
        return UI->drag_edges;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &WINS[i];
        int m = WIN_RESIZE_MARGIN;
        if (!desk_win_visible(w) || (w->flags & WIN_MAXIMIZED))
            continue;
        if (x < w->x - m || x >= w->x + (int)w->w + m ||
            y < w->y - m || y >= w->y + (int)w->h + m)
            continue;
        if (best < 0 || w->z > bz) {
            best = i;
            bz = w->z;
        }
    }
    if (best < 0)
        return 0;
    {
        struct gfx_win *w = &WINS[best];
        int ww = (int)w->w, wh = (int)w->h;
        int e = 0;
        if (x < w->x + WIN_RESIZE_INSIDE) e |= WIN_RESIZE_L;
        if (x >= w->x + ww - WIN_RESIZE_INSIDE) e |= WIN_RESIZE_R;
        if (y < w->y + WIN_RESIZE_INSIDE) e |= WIN_RESIZE_T;
        if (y >= w->y + wh - WIN_RESIZE_INSIDE) e |= WIN_RESIZE_B;
        return e;
    }
}

static int cursor_shape_for(int x, int y) {
    int e = cursor_edges_at(x, y);
    if ((e & (WIN_RESIZE_L | WIN_RESIZE_R)) &&
        (e & (WIN_RESIZE_T | WIN_RESIZE_B))) {
        if ((e & WIN_RESIZE_L) && (e & WIN_RESIZE_T))
            return 3;
        if ((e & WIN_RESIZE_R) && (e & WIN_RESIZE_B))
            return 3;
        return 4;
    }
    if (e & (WIN_RESIZE_L | WIN_RESIZE_R))
        return 1;
    if (e & (WIN_RESIZE_T | WIN_RESIZE_B))
        return 2;
    return 0;
}

static void cursor_draw(void) {
    struct gfx_mouse *m = MOUSE;
    int x, y, mx, my, shape;
    const char **pat;
    if (!gfx_cfg.cursor_enabled || m->magic != MOUSE_MAGIC)
        return;
    x = m->x;
    y = m->y;
    shape = cursor_shape_for(x, y);
    if (x == cursor_x && y == cursor_y && cursor_valid &&
        shape == cursor_shape)
        return;
    cursor_restore();
    if (x < 0 || y < 0 || x >= screen_w || y >= screen_h)
        return;
    pat = arrow;
    if (shape == 1)
        pat = cursor_h;
    else if (shape == 2)
        pat = cursor_v;
    else if (shape == 3)
        pat = cursor_d1;
    else if (shape == 4)
        pat = cursor_d2;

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
            if (pat[my][mx] != '#')
                continue;
            px(x + mx - 1, y + my - 1, gfx_cfg.cursor_outline);
            px(x + mx + 1, y + my - 1, gfx_cfg.cursor_outline);
            px(x + mx - 1, y + my + 1, gfx_cfg.cursor_outline);
            px(x + mx + 1, y + my + 1, gfx_cfg.cursor_outline);
        }
    }
    for (my = 0; my < CURSOR_H; my++)
        for (mx = 0; mx < CURSOR_W; mx++)
            if (pat[my][mx] == '#')
                px(x + mx, y + my, gfx_cfg.cursor_fill);
    cursor_x = x;
    cursor_y = y;
    cursor_shape = shape;
    cursor_valid = 1;
}

/* ─── Часы в трее (читают /tmp/clock.log, который пишет /bin/clock) ─────── */
static unsigned long long last_clock_read = 0;

static void update_clock(void) {
    static char buf[2048];
    static unsigned long long next_tick = 0;
    unsigned long long now = abi_ticks();
    int len, end, start, sp, i;
    char nw[9];
    char path[64];

    if (!gfx_cfg.show_clock)
        return;
    if (now < next_tick)
        return;
    next_tick = now + (unsigned long long)gfx_cfg.clock_poll_ms;

    {
        char *p = path;
        const char *pre = "/tmp/clock-";
        const char *suf = ".log";
        char num[24];
        int k = 0, v = abi_getuid();
        if (v == 0)
            num[k++] = '0';
        while (v > 0 && k < (int)sizeof(num)) {
            num[k++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (*pre && p < path + (int)sizeof(path) - 2)
            *p++ = *pre++;
        while (k > 0 && p < path + (int)sizeof(path) - 2)
            *p++ = num[--k];
        while (*suf && p < path + (int)sizeof(path) - 1)
            *p++ = *suf++;
        *p = 0;
    }
    last_clock_read = now;
    len = abi_vfs_read(path, buf, sizeof(buf) - 1);
    if (len <= 0)
        len = abi_vfs_read("/tmp/clock.log", buf, sizeof(buf) - 1);
    if (len <= 0)
        return;
    buf[len] = 0;

    end = len;
    while (end > 0 && (buf[end - 1] == '\n' || buf[end - 1] == '\r' ||
                       buf[end - 1] == 0))
        end--;
    start = end;
    while (start > 0 && buf[start - 1] != '\n')
        start--;
    if (start >= end)
        return;
    sp = -1;
    for (i = start; i < end; i++)
        if (buf[i] == ' ')
            sp = i;
    if (sp < 0 || sp + 9 > end)
        return;
    {
        char *t = buf + sp + 1;
        if (t[0] < '0' || t[0] > '9' || t[1] < '0' || t[1] > '9' ||
            t[2] != ':' ||
            t[3] < '0' || t[3] > '9' || t[4] < '0' || t[4] > '9' ||
            t[5] != ':' ||
            t[6] < '0' || t[6] > '9' || t[7] < '0' || t[7] > '9')
            return;
        nw[0] = t[0];
        nw[1] = t[1];
        nw[2] = ':';
        nw[3] = t[3];
        nw[4] = t[4];
        nw[5] = ':';
        nw[6] = t[6];
        nw[7] = t[7];
        nw[8] = 0;
    }
    for (i = 0; i < 8; i++) {
        if (nw[i] != clock_text[i]) {
            for (int k = 0; k < 9; k++)
                clock_text[k] = nw[k];
            break;
        }
    }
}

/* ─── Служебное ────────────────────────────────────────────────────────── */
static unsigned int mix(unsigned int h, unsigned int v) {
    h ^= v;
    h *= 16777619u;
    return h;
}

static unsigned int layout_sig_of(struct gfx_win *wins, unsigned int menu_open,
                                  int menu_hover, int icon_sel,
                                  const char *clk) {
    unsigned int h = 2166136261u;
    int i;
    for (i = 0; i < MAX_WIN; i++) {
        struct gfx_win *w = &wins[i];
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
        h = mix(h, w->kind);
        h = mix(h, w->icon);
        h = mix(h, title_hash_of(w->title));
    }
    h = mix(h, menu_open);
    h = mix(h, (unsigned int)menu_hover);
    h = mix(h, (unsigned int)icon_sel);
    for (i = 0; i < 8; i++)
        h = mix(h, (unsigned int)(unsigned char)clk[i]);
    for (i = 0; i < TRAY_MAX; i++) {
        const struct gfx_tray_icon *t = &frame_tray[i];
        h = mix(h, t->used);
        h = mix(h, t->icon);
        h = mix(h, t->menu_open);
        h = mix(h, t->menu_kind);
        h = mix(h, (unsigned int)t->value);
        h = mix(h, (unsigned int)t->value_min);
        h = mix(h, (unsigned int)t->value_max);
        h = mix(h, tray_title_hash(t));
    }
    return h;
}

static unsigned int layout_sig(void) {
    return layout_sig_of(WINS, UI->menu_open, UI->menu_hover, UI->icon_sel,
                         clock_text);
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
    unsigned int last_cfg_reload = 0;
    unsigned long long mouse_idle_tick = 0;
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
    gfx_conf_load();
    if (POOL->magic != POOL_MAGIC)
        return;
    fb = (unsigned int *)(unsigned long long)FBINFO->va;
    pitch_px = (int)(FBINFO->pitch / 4);
    screen_w = (int)FBINFO->width;
    screen_h = (int)FBINFO->height;
    if (!fb || !screen_w || !screen_h)
        return;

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
    UI->desktop_reload = 0;
    UI->toast[0] = 0;
    UI->toast_seq = 0;
    UI->tray_seq = 0;
    UI->tray_drag_idx = -1;
    for (i = 0; i < TRAY_MAX; i++) {
        UI->tray[i].used = 0;
        UI->tray[i].pid = 0;
        UI->tray[i].icon = 0;
        UI->tray[i].title[0] = 0;
        UI->tray[i].click_seq = 0;
        UI->tray[i].menu_open = 0;
        UI->tray[i].menu_kind = TRAY_MENU_NONE;
        UI->tray[i].value = 0;
        UI->tray[i].value_min = 0;
        UI->tray[i].value_max = 0;
        UI->tray[i].value_seq = 0;
    }

    last_cfg_reload = UI->cfg_reload;
    last_desktop_reload = UI->desktop_reload;
    desk_item_count = desktop_scan(desk_items, DESK_MAX_ITEMS, 0, 0);
    desk_check_tick = abi_ticks();
    last_toast_seq = UI->toast_seq;
    toast_text[0] = 0;
    toast_until = 0;
    cursor_x = cursor_y = -100;
    cursor_valid = 0;
    clip_full();
    update_clock();
    capture_frame();
    for (i = 0; i < MAX_WIN; i++)
        last_dirty[i] = frame_wins[i].dirty;
    snapshot_prev();
    last_sig = layout_sig_of(frame_wins, frame_menu_open, frame_menu_hover,
                             frame_icon_sel, clock_text);
    compose();

    /* Менеджер окон сам создаёт терминал и запускает его. Без WM
     * графический стол неработоспособен — уходим, чтобы main откатился
     * в текстовый шелл. */
    if (spawn("wm") <= 0)
        return;

    for (;;) {
        unsigned int sig;
        struct gfx_mouse *m = MOUSE;
        int dirty[MAX_WIN];
        unsigned int snap_dirty[MAX_WIN];
        int rect[MAX_WIN][4];
        int any_dirty = 0;
        int changed;
        int deferred = 0;
        int fast_drag = -1;
        int mouse_moved = 0;
        unsigned long long now_tick = abi_ticks();

        if (UI->cfg_reload != last_cfg_reload) {
            last_cfg_reload = UI->cfg_reload;
            gfx_conf_load();
            capture_frame();
            snapshot_prev();
            last_sig = layout_sig_of(frame_wins, frame_menu_open,
                                     frame_menu_hover, frame_icon_sel,
                                     clock_text);
            for (i = 0; i < MAX_WIN; i++)
                last_dirty[i] = frame_wins[i].dirty;
            clip_full();
            compose();
            cursor_valid = 0;
            cursor_pending = 1;
            continue;
        }

        {
            int need_full = 0;
            unsigned long long now_t = abi_ticks();
            if (UI->toast_seq != last_toast_seq) {
                int k;
                last_toast_seq = UI->toast_seq;
                for (k = 0; k < (int)sizeof(toast_text) - 1 &&
                            UI->toast[k]; k++)
                    toast_text[k] = UI->toast[k];
                toast_text[k] = 0;
                toast_until = now_t + 2500;
                need_full = 1;
            }
            if (toast_until && now_t >= toast_until) {
                toast_text[0] = 0;
                toast_until = 0;
                need_full = 1;
            }
            if (UI->desktop_reload != last_desktop_reload ||
                now_t >= desk_check_tick + 1000) {
                int new_count, k, changed = 0;
                last_desktop_reload = UI->desktop_reload;
                desk_check_tick = now_t;
                new_count = desktop_scan(desk_items_tmp, DESK_MAX_ITEMS, 0, 0);
                if (new_count != desk_item_count) {
                    changed = 1;
                } else {
                    for (k = 0; k < new_count; k++) {
                        if (!desktop_items_equal(&desk_items[k],
                                                 &desk_items_tmp[k])) {
                            changed = 1;
                            break;
                        }
                    }
                }
                if (changed) {
                    for (k = 0; k < new_count; k++)
                        desktop_item_copy(&desk_items[k], &desk_items_tmp[k]);
                    desk_item_count = new_count;
                    if (frame_icon_sel >= desk_item_count)
                        UI->icon_sel = -1;
                    need_full = 1;
                }
            }
            if (need_full) {
                capture_frame();
                snapshot_prev();
                last_sig = layout_sig_of(frame_wins, frame_menu_open,
                                         frame_menu_hover, frame_icon_sel,
                                         clock_text);
                for (i = 0; i < MAX_WIN; i++)
                    last_dirty[i] = frame_wins[i].dirty;
                clip_full();
                compose();
                cursor_valid = 0;
                cursor_pending = 1;
                continue;
            }
        }

        if (m->magic == MOUSE_MAGIC && m->seq != last_mouse) {
            last_mouse = m->seq;
            mouse_moved = 1;
            cursor_pending = 1;
            mouse_idle_tick = now_tick;
        }
        if (UI->drag_mode == UI_DRAG_MOVE)
            drag_window_update(m);
        else if (UI->drag_mode == UI_DRAG_RESIZE)
            resize_window_update(m);
        /* Чтение /tmp/clock.log берёт VFS_LOCK и может подождать другую
         * задачу. Пока мышь в движении, не блокируем кадр этим чтением:
         * часы обновятся, как только курсор остановится. */
        if (now_tick >= mouse_idle_tick +
                        (unsigned long long)gfx_cfg.clock_idle_ms ||
            now_tick >= last_clock_read + 1000)
            update_clock();
        capture_frame();
        sig = layout_sig_of(frame_wins, frame_menu_open, frame_menu_hover,
                            frame_icon_sel, clock_text);
        for (i = 0; i < MAX_WIN; i++) {
            snap_dirty[i] = frame_wins[i].dirty;
            dirty[i] = snap_dirty[i] != last_dirty[i];
            if (dirty[i]) {
                any_dirty = 1;
                rect[i][0] = frame_wins[i].dmg_x;
                rect[i][1] = frame_wins[i].dmg_y;
                rect[i][2] = frame_wins[i].dmg_w;
                rect[i][3] = frame_wins[i].dmg_h;
            }
        }

        /* Быстрый путь перетаскивания: изменилось только положение одного
         * видимого верхнего окна (размер, z, флаги, меню, часы — прежние). */
        if (sig != last_sig) {
            int ok = 1, moved = -1, moved_count = 0;
            if (prev_menu_open != frame_menu_open ||
                prev_menu_hover != frame_menu_hover ||
                prev_icon_sel != frame_icon_sel ||
                tray_visual_changed())
                ok = 0;
            for (i = 0; i < 8; i++)
                if (prev_clock[i] != clock_text[i])
                    ok = 0;
            for (i = 0; i < MAX_WIN; i++) {
                struct gfx_win *w = &frame_wins[i];
                struct prev_win *p = &prev[i];
                int same_meta = p->magic == w->magic &&
                    p->state == w->state && p->z == w->z &&
                    p->flags == w->flags && p->close_req == w->close_req &&
                    p->slot == w->slot && p->kind == w->kind &&
                    p->icon == w->icon &&
                    p->title_hash == title_hash_of(w->title);
                if (!same_meta) {
                    ok = 0;
                    continue;
                }
                if (p->x != w->x || p->y != w->y ||
                    p->w != w->w || p->h != w->h) {
                    moved_count++;
                    moved = i;
                }
            }
            if (ok && moved_count == 1 && moved >= 0) {
                struct gfx_win *w = &frame_wins[moved];
                struct prev_win *p = &prev[moved];
                int old_vis = p->magic == WIN_MAGIC && p->state != WIN_FREE &&
                    (p->flags & WIN_VISIBLE) && !(p->flags & WIN_MINIMIZED);
                int new_vis = desk_win_visible(w);
                if (old_vis && new_vis) {
                    int blocked = 0;
                    for (i = 0; i < MAX_WIN; i++) {
                        if (i == moved)
                            continue;
                        if (dirty[i])
                            blocked = 1;
                        if (desk_win_visible(&frame_wins[i]) &&
                            frame_wins[i].z > w->z)
                            blocked = 1;
                    }
                    if (!blocked)
                        fast_drag = moved;
                }
            }
        }

        if (sig != last_sig) {
            if (fast_drag >= 0) {
                /* Перерисовываем сразу на каждое новое положение: задержка
                 * кадра больше не добавляется, а лишние промежуточные кадры
                 * отсекает сам рендер (следующий проход берёт актуальную
                 * позицию мыши). */
                WINS[fast_drag].dmg_w = 0;
                WINS[fast_drag].dmg_h = 0;
                redraw_drag(fast_drag);
                last_sig = sig;
                snapshot_prev();
                last_dirty[fast_drag] = snap_dirty[fast_drag];
                dirty[fast_drag] = 0;
                any_dirty = 0;
                for (i = 0; i < MAX_WIN; i++)
                    if (dirty[i])
                        any_dirty = 1;
            } else {
                int dmg[MAX_DAMAGE][4];
                int ndmg, k;
                for (i = 0; i < MAX_WIN; i++) {
                    if (dirty[i]) {
                        WINS[i].dmg_w = 0;
                        WINS[i].dmg_h = 0;
                    }
                }
                last_sig = sig;
                ndmg = damage_from_prev(dmg);
                for (k = 0; k < ndmg; k++)
                    compose_region(dmg[k][0], dmg[k][1], dmg[k][2], dmg[k][3]);
                snapshot_prev();
                for (i = 0; i < MAX_WIN; i++) {
                    if (!dirty[i])
                        continue;
                    if (!desk_win_visible(&frame_wins[i]) ||
                        body_inside_any(&frame_wins[i], dmg, ndmg)) {
                        last_dirty[i] = snap_dirty[i];
                        dirty[i] = 0;
                    }
                }
                any_dirty = 0;
                for (i = 0; i < MAX_WIN; i++)
                    if (dirty[i])
                        any_dirty = 1;
            }
        }

        if (any_dirty && !deferred) {
            int order[MAX_WIN];
            int n, k, need_full = 0;
            for (i = 0; i < MAX_WIN; i++) {
                if (dirty[i]) {
                    WINS[i].dmg_w = 0;
                    WINS[i].dmg_h = 0;
                }
            }
            cursor_restore();
            n = visible_order(order);
            for (k = 0; k < n; k++) {
                if (dirty[order[k]] && covered_above(&frame_wins[order[k]])) {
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
                    blit_window(&frame_wins[idx], rect[idx][0], rect[idx][1],
                                rect[idx][2], rect[idx][3]);
                    last_dirty[idx] = snap_dirty[idx];
                }
                for (i = 0; i < MAX_WIN; i++)
                    if (dirty[i])
                        last_dirty[i] = snap_dirty[i];
            }
            cursor_valid = 0;
            cursor_pending = 1;
        }

        if (cursor_pending) {
            clip_full();
            cursor_draw();
            cursor_pending = 0;
        }

        changed = (layout_sig() != last_sig);
        for (i = 0; i < MAX_WIN && !changed; i++)
            if (WINS[i].dirty != last_dirty[i])
                changed = 1;
        /* Пока мышь движется, не спим: обрабатываем новые пакеты сразу,
         * пока планировщик не забрал квант. В покое — сон на заданный в
         * конфиге интервал. */
        if (!mouse_moved && (deferred || !changed) &&
            gfx_cfg.idle_sleep_ms > 0)
            abi_sleep(abi_ticks() + (unsigned long long)gfx_cfg.idle_sleep_ms);
    }
}
