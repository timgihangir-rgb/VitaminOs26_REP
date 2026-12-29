/* programs/term/main.c — графический терминал VitaminOS26.
 *
 * term — только терминальный эмулятор: он держит TTY-мастер, рисует байты
 * вывода через VT-парсер в свою поверхность окна и переводит сканкоды
 * клавиатуры в UTF-8 / escape-последовательности для TTY. Команды парсит
 * и исполняет ядерный шелл в отдельной TTY-сессии.
 */

#include "../common/gfx.h"
#include "../common/tty.h"
#include "../common/vitauser.h"
#include "../common/termconf.h"
#include "vt.h"

static struct vt vt;
static struct gfx_surface surf;
static struct gfx_win *win;

static int cols = 80;
static int rows = 24;
static int focused = 0;
static int was_focused = 0;
static int tty_id = -1;

static unsigned char in_buf[4096];
static unsigned char pending_input[512];
static int pending_len = 0;
static int pending_pos = 0;

static int ctrl_down = 0;
static int shift_down = 0;

static unsigned int last_mouse_wheel = 0;
static int wheel_lines = TERM_DEFAULT_WHEEL_LINES;

/* Помечает повреждённый прямоугольник поверхности: композитор перерисует
 * только его. Нулевой размер означает «всё окно». */
static void dmg_add(int x, int y, int w, int h) {
    int x1 = x + w, y1 = y + h;
    if (!win)
        return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (int)surf.w) x1 = (int)surf.w;
    if (y1 > (int)surf.h) y1 = (int)surf.h;
    if (x >= x1 || y >= y1) {
        win->dmg_w = 0;
        win->dmg_h = 0;
        return;
    }
    if (win->dmg_w == 0 || win->dmg_h == 0) {
        win->dmg_x = (unsigned int)x;
        win->dmg_y = (unsigned int)y;
        win->dmg_w = (unsigned int)(x1 - x);
        win->dmg_h = (unsigned int)(y1 - y);
        return;
    }
    {
        int rx0 = (int)win->dmg_x, ry0 = (int)win->dmg_y;
        int rx1 = rx0 + (int)win->dmg_w, ry1 = ry0 + (int)win->dmg_h;
        if (x < rx0) rx0 = x;
        if (y < ry0) ry0 = y;
        if (x1 > rx1) rx1 = x1;
        if (y1 > ry1) ry1 = y1;
        win->dmg_x = (unsigned int)rx0;
        win->dmg_y = (unsigned int)ry0;
        win->dmg_w = (unsigned int)(rx1 - rx0);
        win->dmg_h = (unsigned int)(ry1 - ry0);
    }
}

static void redraw(int full) {
    int r0 = 0, r1 = -1;
    if (full)
        vt_dirty_all(&vt);
    vt_render(&vt, &surf, focused, &r0, &r1);
    if (r1 >= r0) {
        dmg_add(0, r0 * 16, cols * 8, (r1 - r0 + 1) * 16);
        win->dirty++;
    }
}

/* Сетка символов может не совпадать с клиентской областью окна по ширине
 * или высоте. Заливаем оставшиеся поля фоном терминала, иначе на месте
 * старой поверхности слота остаются чужие пиксели от прошлого окна. */
static void clear_margins(void) {
    int bw = (int)win->w;
    int bh = (int)win->h - WIN_TITLE_H;
    int gw = cols * 8;
    int gh = rows * 16;
    if (!surf.px || bw <= 0 || bh <= 0)
        return;
    if (gw < bw)
        s_fill(&surf, gw, 0, bw - gw, bh, C_TERM_BG);
    if (gh < bh)
        s_fill(&surf, 0, gh, gw < bw ? gw : bw, bh - gh, C_TERM_BG);
    if (gw < bw || gh < bh)
        dmg_add(0, 0, bw, bh);
}

static void queue_input(const char *s, int n) {
    int i;
    if (vt.view_offset > 0)
        vt_scroll_view(&vt, -vt.view_offset);
    for (i = 0; i < n; i++) {
        if (pending_len >= (int)sizeof pending_input)
            break;
        pending_input[pending_len++] = (unsigned char)s[i];
    }
}

/* Неблокирующая досылка ввода в TTY с обработкой частичного приёма. */
static int flush_input(void) {
    int sent = 0;
    while (pending_pos < pending_len) {
        int n = abi_tty_write(tty_id, pending_input + pending_pos,
                              (unsigned int)(pending_len - pending_pos));
        if (n <= 0)
            return sent;
        pending_pos += n;
        sent = 1;
    }
    pending_len = 0;
    pending_pos = 0;
    return sent;
}

static void queue_utf8(unsigned int cp) {
    char u[4];
    int n = 0;
    if (cp < 0x80) {
        u[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        u[0] = (char)(0xC0 | (cp >> 6));
        u[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        u[0] = (char)(0xE0 | (cp >> 12));
        u[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        u[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        u[0] = (char)(0xF0 | (cp >> 18));
        u[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        u[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        u[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    queue_input(u, n);
}

static void drain_keys(void) {
    while (abi_kbhit())
        abi_kbread();
}

static void handle_scancode(unsigned int sc, int e0) {
    int base = (int)(sc & 0x7F);
    unsigned int c;

    /* Ctrl+C обрабатывается через hotkey ядра всегда, в любом режиме. */
    if (e0 && base == 0x49) { /* PgUp */
        if (shift_down) {
            vt_scroll_view(&vt, rows - 1);
            redraw(0);
        } else {
            queue_input("\x1b[5~", 4);
        }
        return;
    }
    if (e0 && base == 0x51) { /* PgDn */
        if (shift_down) {
            vt_scroll_view(&vt, -(rows - 1));
            redraw(0);
        } else {
            queue_input("\x1b[6~", 4);
        }
        return;
    }
    if (e0 && base == 0x52) { queue_input("\x1b[2~", 4); return; } /* Insert */
    if (e0 && base == 0x53) { queue_input("\x1b[3~", 4); return; } /* Delete */

    switch (base) {
    case 0x1C: queue_input("\r", 1); return;                 /* Enter */
    case 0x0E: queue_input("\x7f", 1); return;                /* Backspace */
    case 0x0F: queue_input("\t", 1); return;                  /* Tab */
    case 0x01: queue_input("\x1b", 1); return;                /* Esc */
    case 0x47: queue_input("\x1b[H", 3); return;              /* Home */
    case 0x4F: queue_input("\x1b[F", 3); return;              /* End */
    case 0x48:
        queue_input(vt.app_cursor_keys ? "\x1bOA" : "\x1b[A", 3);
        return;
    case 0x50:
        queue_input(vt.app_cursor_keys ? "\x1bOB" : "\x1b[B", 3);
        return;
    case 0x4B:
        queue_input(vt.app_cursor_keys ? "\x1bOD" : "\x1b[D", 3);
        return;
    case 0x4D:
        queue_input(vt.app_cursor_keys ? "\x1bOC" : "\x1b[C", 3);
        return;
    default:
        break;
    }

    /* Ctrl+буква — по физической клавише и в любой раскладке, как в обычном
     * шелле: иначе в ЙЦУКЕН Ctrl+A/E/U/K/W превращались бы в кириллицу. */
    if (ctrl_down) {
        char letter = gfx_scancode_letter((unsigned int)base);
        if (letter) {
            char cc = (char)(letter & 0x1F);
            queue_input(&cc, 1);
            return;
        }
    }

    c = abi_kbtranslate_shift((unsigned int)base, shift_down);
    if (c == 0 || c > 0x10FFFF)
        return;
    queue_utf8(c);
}

static void poll_keyboard(void) {
    int e0 = 0;
    if (abi_hotkey(HOTKEY_CTRL_C))
        queue_input("\x03", 1);
    if (abi_hotkey(HOTKEY_DESK))
        (void)0;

    while (abi_kbhit()) {
        unsigned int sc = (unsigned int)abi_kbread();
        int base = (int)(sc & 0x7F);
        int release = (sc & 0x80) != 0;
        if (sc == 0xE0) {
            e0 = 1;
            continue;
        }
        if (release) {
            if (base == 0x1D) ctrl_down = 0;
            if (base == 0x2A || base == 0x36) shift_down = 0;
            e0 = 0;
            continue;
        }
        if (base == 0x1D) { ctrl_down = 1; e0 = 0; continue; }
        if (base == 0x2A || base == 0x36) { shift_down = 1; e0 = 0; continue; }
        if (base == 0x38) { e0 = 0; continue; }
        handle_scancode(sc, e0);
        e0 = 0;
    }
}

/* Прокрутка истории колёсиком мыши. Событие принимается только когда окно
 * терминала в фокусе и курсор находится над его рабочей областью; счётчик
 * колеса всё равно читается на каждой итерации, чтобы не накопить старые
 * события, пока окно было неактивно. */
static int poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    int delta;
    if (m->magic != MOUSE_MAGIC)
        return 0;
    delta = (int)m->wheel - (int)last_mouse_wheel;
    last_mouse_wheel = (unsigned int)m->wheel;
    if (delta == 0 || !focused || !win || win->magic != WIN_MAGIC)
        return 0;
    if (m->x < (int)win->x || m->x >= (int)(win->x + win->w) ||
        m->y < (int)win->y + WIN_TITLE_H || m->y >= (int)(win->y + win->h))
        return 0;
    if (vt.alt_active)
        return 0;
    vt_scroll_view(&vt, delta * wheel_lines);
    return 1;
}

static int compute_grid(void) {
    int c = (int)win->w / 8;
    int r = ((int)win->h - WIN_TITLE_H) / 16;
    if (c < 8) c = 8;
    if (r < 2) r = 2;
    if (c > VT_MAX_COLS) c = VT_MAX_COLS;
    if (r > VT_MAX_ROWS) r = VT_MAX_ROWS;
    return (c << 16) | (r & 0xFFFF);
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int slot = 0;
    unsigned int i;
    (void)vga_offset;

    if (argc > 1 && argv[1][0] >= '0' && argv[1][0] <= '9')
        slot = (unsigned int)(argv[1][0] - '0');

    if (gfx_begin() != 0)
        return;

    win = 0;
    for (;;) {
        for (i = 0; i < MAX_WIN; i++) {
            if (WINS[i].magic == WIN_MAGIC && WINS[i].state != WIN_FREE &&
                WINS[i].slot == slot) {
                win = &WINS[i];
                break;
            }
        }
        if (win)
            break;
        abi_sleep(abi_ticks() + 1);
    }

    surf = gfx_surface_for(slot);
    if (!surf.px)
        return;

    win->pid = (unsigned int)abi_getpid();
    {
        int grid = compute_grid();
        cols = (grid >> 16) & 0xFFFF;
        rows = grid & 0xFFFF;
    }

    tty_id = abi_tty_open();
    if (tty_id < 0) {
        win->close_req = 1;
        win->dirty++;
        return;
    }
    abi_tty_ioctl(tty_id, TTY_IOCTL_SET_WINSIZE,
                  (unsigned int)(cols | (rows << 16)));
    term_conf_load();
    wheel_lines = term_cfg.wheel_lines;
    vt_init(&vt, cols, rows);
    vt_set_scroll_limit(&vt, term_cfg.scroll_lines);
    if (MOUSE->magic == MOUSE_MAGIC)
        last_mouse_wheel = MOUSE->wheel;
    clear_margins();
    redraw(1);

    /* Необязательная стартовая команда (например, из Files: открыть
     * ярлык/папку в терминале): вводим её в TTY-шелл как набранную. */
    if (argc > 2 && argv[2] && argv[2][0]) {
        int l = 0;
        while (argv[2][l])
            l++;
        queue_input(argv[2], l);
        queue_input("\n", 1);
    }

    for (;;) {
        int active = 0;
        int now_focused;
        int k, n;

        if (win->close_req || win->magic != WIN_MAGIC)
            break;

        now_focused = (win->flags & WIN_FOCUSED) != 0;
        if (now_focused != focused) {
            focused = now_focused;
            drain_keys();
            ctrl_down = 0;
            shift_down = 0;
            redraw(1);
            active = 1;
        }
        was_focused = focused;
        (void)was_focused;

        if (focused) {
            poll_keyboard();
            if (flush_input())
                active = 1;
        }
        if (poll_mouse())
            active = 1;

        /* Забираем порцию вывода TTY (не более 8 читаний за итерацию,
         * чтобы клавиатура оставалась отзывчивой при длинном cat). */
        for (k = 0; k < 8; k++) {
            n = abi_tty_read(tty_id, in_buf, sizeof in_buf);
            if (n <= 0)
                break;
            vt_feed(&vt, in_buf, n);
            active = 1;
        }
        if (vt.reply_len > 0) {
            queue_input((const char *)vt.reply, vt.reply_len);
            vt.reply_len = 0;
            if (flush_input())
                active = 1;
        }

        {
            int grid = compute_grid();
            int ncols = (grid >> 16) & 0xFFFF;
            int nrows = grid & 0xFFFF;
            if (ncols != cols || nrows != rows) {
                cols = ncols;
                rows = nrows;
                vt_resize(&vt, cols, rows);
                abi_tty_ioctl(tty_id, TTY_IOCTL_SET_WINSIZE,
                              (unsigned int)(cols | (rows << 16)));
                clear_margins();
                redraw(1);
                active = 1;
            }
        }

        redraw(0);
        if (abi_tty_poll(tty_id) & TTY_POLL_HUP) {
            break;
        }
        if (!active)
            abi_sleep(abi_ticks() + 1);
    }

    abi_tty_close(tty_id);
    win->close_req = 1;
    win->dirty++;
}
