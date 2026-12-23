/* programs/term/main.c — графический терминал VitaminOS26.
 *
 * Окно ring 3 рисует собственный текстовый буфер в разделяемую поверхность
 * своего слота, а композитор (/bin/gfxsrv) показывает её на экране.
 *
 * Терминал — это не отдельный «урезанный» шелл. Вbuilt-in команды (ls, cd,
 * cat, echo, ps, ...) выполняются тем же кодом ядра, что и команды обычного
 * текстового терминала: SYS_SHELL передаёт набранную строку в shell.rs,
 * ядро печатает вывод в текстовую тень 0xB8000, а term переносит её в своё
 * окно. Программы из /bin запускаются напрямую через SYS_EXEC; пока они
 * работают, term зеркалит их сетку в окно, а после завершения забирает вывод
 * в прокручиваемый буфер.
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"

#define TB_LINES 512
#define TB_COLS  256
#define INPUT_MAX 192
#define HIST_MAX 32
#define PROMPT_MAX 192

#define VGA ((volatile unsigned short *)0xB8000)

/* Ячейка хранит не только символ, но и атрибут VGA: так цвет вывода программ
 * и цветного приглашения сохраняется и в прокручиваемом буфере. */
struct cell {
    char ch;
    unsigned char attr;
};

static struct cell tbuf[TB_LINES][TB_COLS];
static int head = 0;
static int used = 1;
static int cx = 0;
static unsigned char cur_attr = 0x07;

static int cols = 80;
static int rows = 25;
static struct gfx_surface surf;
static struct gfx_win *win;

static int focused = 0;
static int was_focused = 0;
static int child_mode = 0;

static char input[INPUT_MAX];
static int input_len = 0;
static int input_pos = 0;

static char hist[HIST_MAX][INPUT_MAX];
static int hist_count = 0;
static int hist_next = 0;
static int hist_pos = 0;

/* Приглашение и его цвета приходят от ядерного шелла (пары символ/атрибут). */
static char prompt[PROMPT_MAX];
static unsigned char prompt_attr[PROMPT_MAX];
static int prompt_len = 5;

static int str_eq(const char *a, const char *b);

/* ─── Буфер терминала ──────────────────────────────────────────────────── */
static struct cell *line_at(int rel) {
    int idx = (head + rel) % TB_LINES;
    if (idx < 0)
        idx += TB_LINES;
    return tbuf[idx];
}

static void line_clear(int rel) {
    struct cell *p = line_at(rel);
    int i;
    for (i = 0; i < TB_COLS; i++) {
        p[i].ch = ' ';
        p[i].attr = 0x07;
    }
}

static void new_line(void) {
    if (used < TB_LINES) {
        used++;
    } else {
        head = (head + 1) % TB_LINES;
    }
    line_clear(used - 1);
    cx = 0;
}

static void twrite(const char *s);

static void tput(char ch) {
    struct cell *line;
    if (ch == '\n') {
        new_line();
        return;
    }
    if (ch == '\r') {
        cx = 0;
        return;
    }
    if (ch == '\b') {
        if (cx > 0) cx--;
        return;
    }
    if (ch == '\t') {
        int next = (cx + 8) & ~7;
        while (cx < next)
            tput(' ');
        return;
    }
    if (cx >= cols) {
        new_line();
    }
    line = line_at(used - 1);
    line[cx].ch = ch;
    line[cx].attr = cur_attr;
    cx++;
}

static void twrite(const char *s) {
    while (*s)
        tput(*s++);
}

static void tclear(void) {
    int i;
    for (i = 0; i < TB_LINES; i++)
        line_clear(i);
    head = 0;
    used = 1;
    cx = 0;
}

/* ─── Отрисовка ────────────────────────────────────────────────────────── */
static void draw_cursor_cell(int row, int col) {
    struct cell *line = line_at(used - 1);
    unsigned char attr = line[col].attr;
    /* Инверсия атрибута — обычный курсор в текстовом терминале. */
    unsigned char inv = (unsigned char)(((attr & 0xF0) >> 4) | ((attr & 0x0F) << 4));
    s_vga_cell(&surf, col * 8, row * 16, (unsigned char)line[col].ch, inv);
}

static void draw_screen_line(int rel, int row) {
    struct cell *line = line_at(rel);
    int c;
    s_fill(&surf, 0, row * 16, cols * 8, 16, C_TERM_BG);
    for (c = 0; c < cols; c++) {
        unsigned char ch = (unsigned char)line[c].ch;
        if (ch == 0)
            ch = ' ';
        s_vga_cell(&surf, c * 8, row * 16, ch, line[c].attr);
    }
}

/* Помечает повреждённый прямоугольник поверхности: композитор (gfxsrv)
 * перерисует только его, а не всю поверхность окна. Прямоугольники
 * объединяются, пока сервер не заберёт их (см. struct gfx_win::dmg_*).
 * Нулевой размер означает «менялось всё окно» — сервер блитит целиком. */
static void dmg_add(int x, int y, int w, int h) {
    int x1, y1;
    if (!win)
        return;
    x1 = x + w;
    y1 = y + h;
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

static void render(void) {
    int r, start;
    if (!surf.px || !win)
        return;

    s_fill(&surf, 0, 0, cols * 8, rows * 16, C_TERM_BG);

    start = used > rows ? used - rows : 0;
    for (r = 0; r < rows; r++)
        draw_screen_line(start + r, r);

    if (focused && !child_mode) {
        int row = used - 1 - start;
        if (row >= 0 && row < rows && cx >= 0 && cx < cols)
            draw_cursor_cell(row, cx);
    }

    dmg_add(0, 0, cols * 8, rows * 16);
    win->dirty++;
}

/* Нажатие клавиши меняет только последнюю строку: перерисовываем её одну,
 * а не весь экран. Полный кадр нужен лишь после вывода программы/прокрутки. */
static void render_last_line(void) {
    int start, row;
    if (!surf.px || !win)
        return;
    start = used > rows ? used - rows : 0;
    row = used - 1 - start;
    if (row < 0 || row >= rows) {
        render();
        return;
    }
    draw_screen_line(used - 1, row);
    if (focused && !child_mode && cx >= 0 && cx < cols)
        draw_cursor_cell(row, cx);
    dmg_add(0, row * 16, cols * 8, 16);
    win->dirty++;
}

/* ─── Вывод программ и команд шелла ────────────────────────────────────── */
static unsigned int child_hash(void) {
    unsigned int gc = *(volatile unsigned int *)GRID_COLS_P;
    unsigned int gr = *(volatile unsigned int *)GRID_ROWS_P;
    unsigned int h = 2166136261u;
    unsigned int r, c;
    if (gc < 16 || gc > 512) gc = 80;
    if (gr < 4 || gr > 200) gr = 25;
    for (r = 0; r < gr && r < (unsigned)rows; r++) {
        for (c = 0; c < gc && c < (unsigned)cols; c++) {
            unsigned short v = VGA[r * gc + c];
            h = (h ^ (v & 0xFF)) * 16777619u;
            h = (h ^ (v >> 8)) * 16777619u;
        }
    }
    return h;
}

static void render_child(unsigned int hash) {
    unsigned int gc = *(volatile unsigned int *)GRID_COLS_P;
    unsigned int gr = *(volatile unsigned int *)GRID_ROWS_P;
    unsigned int r, c;
    (void)hash;
    if (!surf.px)
        return;
    if (gc < 16 || gc > 512) gc = 80;
    if (gr < 4 || gr > 200) gr = 25;

    s_fill(&surf, 0, 0, surf.w, surf.h, C_TERM_BG);
    for (r = 0; r < gr && (int)r < rows; r++) {
        for (c = 0; c < gc && (int)c < cols; c++) {
            unsigned short v = VGA[r * gc + c];
            s_vga_cell(&surf, (int)c * 8, (int)r * 16,
                       (unsigned char)(v & 0xFF), (unsigned char)(v >> 8));
        }
    }
    dmg_add(0, 0, (int)surf.w, (int)surf.h);
    win->dirty++;
}

static void child_clear(void) {
    unsigned int gc = *(volatile unsigned int *)GRID_COLS_P;
    unsigned int gr = *(volatile unsigned int *)GRID_ROWS_P;
    unsigned int i;
    if (gc < 16 || gc > 512) gc = 80;
    if (gr < 4 || gr > 200) gr = 25;
    for (i = 0; i < gc * gr; i++)
        VGA[i] = 0x0700 | ' ';
}

static void child_collect(void) {
    unsigned int gc = *(volatile unsigned int *)GRID_COLS_P;
    unsigned int gr = *(volatile unsigned int *)GRID_ROWS_P;
    unsigned int r, c;
    int last = -1;
    if (gc < 16 || gc > 512) gc = 80;
    if (gr < 4 || gr > 200) gr = 25;

    for (r = 0; r < gr; r++) {
        unsigned int any = 0;
        for (c = 0; c < gc; c++) {
            unsigned char ch = (unsigned char)(VGA[r * gc + c] & 0xFF);
            if (ch != ' ' && ch != 0) {
                any = 1;
                break;
            }
        }
        if (any)
            last = (int)r;
    }
    if (last < 0)
        return;
    for (r = 0; r <= (unsigned)last; r++) {
        unsigned int end = gc;
        while (end > 0 && ((VGA[r * gc + end - 1] & 0xFF) == ' '))
            end--;
        for (c = 0; c < end; c++) {
            unsigned short v = VGA[r * gc + c];
            unsigned char ch = (unsigned char)(v & 0xFF);
            if (ch < 32 || ch == 127)
                ch = ' ';
            /* Атрибут из textual shadow сохраняем вместе с символом. */
            cur_attr = (unsigned char)(v >> 8);
            tput((char)ch);
        }
        cur_attr = 0x07;
        tput('\n');
    }
}

/* ─── Приглашение настоящего шелла ─────────────────────────────────────── */
static unsigned char unicode_cp(unsigned int c) {
    if (c >= 0x410 && c <= 0x44F)
        return (unsigned char)(c - 0x410 + 0xC0);
    if (c == 0x401)
        return 0xA8;
    if (c == 0x451)
        return 0xB8;
    if (c >= 0x20 && c <= 0x7E)
        return (unsigned char)c;
    if (c >= 0xA0 && c <= 0xFF)
        return (unsigned char)c;
    return '?';
}

/* Ядро отдаёт приглашение парами (символ CP1251, атрибут VGA) — так же,
 * как обычный шелл печатает его цветами в текстовом терминале. */
static void set_prompt(const char *s, int n) {
    int k = 0, i;
    for (i = 0; i + 1 < n && k < PROMPT_MAX - 1; i += 2) {
        prompt[k] = s[i];
        prompt_attr[k] = (unsigned char)s[i + 1];
        k++;
    }
    prompt[k] = 0;
    prompt_len = k;
}

static void update_prompt(void) {
    char buf[PROMPT_MAX * 2];
    int n = abi_shell(2, 0, buf, (unsigned int)(sizeof(buf) - 1));
    if (n > 0)
        set_prompt(buf, n);
}

/* ─── Запуск команд ────────────────────────────────────────────────────── */
static void drain_keys(void) {
    while (abi_kbhit())
        abi_kbread();
    abi_hotkey(0xFF);
}

static int proc_alive(int pid) {
    struct vu_proc procs[64];
    int n, i;
    n = abi_proc_list(procs, 64);
    if (n <= 0)
        return 0;
    for (i = 0; i < n && i < 64; i++) {
        if ((int)procs[i].pid == pid)
            return procs[i].state != 3;
    }
    return 0;
}

static void prompt_line(void) {
    int i;
    struct cell *line = line_at(used - 1);
    for (i = 0; i < cols; i++) {
        line[i].ch = ' ';
        line[i].attr = 0x07;
    }
    for (i = 0; i < prompt_len && i < cols; i++) {
        line[i].ch = prompt[i];
        line[i].attr = prompt_attr[i];
    }
    for (i = 0; i < input_len && prompt_len + i < cols; i++) {
        line[prompt_len + i].ch = input[i];
        line[prompt_len + i].attr = 0x07;
    }
    cx = prompt_len + input_pos;
    if (cx >= cols)
        cx = cols - 1;
}

/* Встроенные команды ядерного шелла. Всё остальное — программы из /bin. */
static int is_builtin(const char *s) {
    static const char *const names[] = {
        "version", "ls", "pwd", "cd", "mkdir", "rmdir", "touch", "rm",
        "cp", "mv", "find", "echo", "cat", "history", "ps", "init",
        "config", "whoami", "id", "chown", "chmod", "chroot", "ioctl",
        "disks", "kill", "ping", "bg", "sudo", "su", "reboot",
        "shutdown", "poweroff",
    };
    unsigned int i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (str_eq(s, names[i]))
            return 1;
    return 0;
}

static void run_shell_line(const char *cmd) {
    child_clear();
    abi_shell(0, cmd, 0, 0);
    child_collect();
    update_prompt();
    prompt_line();
    render();
}

static void run_program(char **argv, int argc) {
    const char *args[12];
    int i, pid;
    unsigned int last_hash = 0;

    if (argc <= 0)
        return;
    if (argc > 12)
        argc = 12;
    for (i = 0; i < argc; i++)
        args[i] = argv[i];

    child_clear();
    pid = abi_exec(argv[0], (unsigned int)argc, args);
    if (pid <= 0) {
        cur_attr = 0x0C;
        twrite(argv[0]);
        twrite(": command not found\n");
        cur_attr = 0x07;
        update_prompt();
        prompt_line();
        render();
        return;
    }

    child_mode = 1;
    win->dirty++;
    for (;;) {
        unsigned int h = child_hash();
        if (abi_hotkey(HOTKEY_CTRL_C)) {
            abi_kill(pid);
            break;
        }
        if (h != last_hash) {
            last_hash = h;
            render_child(h);
        }
        if (!proc_alive(pid))
            break;
        abi_sleep(abi_ticks() + 1);
    }
    child_mode = 0;
    abi_reap(pid);
    child_collect();
    drain_keys();
    update_prompt();
    prompt_line();
    render();
}

/* ─── Разбор команд ────────────────────────────────────────────────────── */
static void join_argv(char *out, int max, char **argv, int argc) {
    int n = 0, i, j;
    for (i = 0; i < argc; i++) {
        if (i) {
            if (n + 1 >= max) break;
            out[n++] = ' ';
        }
        for (j = 0; argv[i][j] && n + 1 < max; j++)
            out[n++] = argv[i][j];
    }
    out[n] = 0;
}

static void command_run(const char *raw) {
    char buf[INPUT_MAX];
    char cmd[INPUT_MAX];
    char *argv[12];
    int argc = 0, i = 0, n = 0;

    while (raw[i] == ' ' || raw[i] == '\t')
        i++;
    while (raw[i] && n < INPUT_MAX - 1) {
        if (raw[i] == ' ' || raw[i] == '\t') {
            buf[n++] = 0;
            i++;
            while (raw[i] == ' ' || raw[i] == '\t')
                i++;
        } else {
            buf[n++] = raw[i++];
        }
    }
    buf[n] = 0;

    i = 0;
    while (i < n && argc < 12) {
        while (i < n && buf[i] == 0)
            i++;
        if (i >= n)
            break;
        argv[argc++] = &buf[i];
        while (i < n && buf[i])
            i++;
    }

    if (argc == 0) {
        prompt_line();
        render();
        return;
    }

    /* `run NAME` — совместимость; работает как обычный запуск NAME. */
    if (str_eq(argv[0], "run") && argc > 1) {
        int j;
        for (j = 1; j < argc; j++)
            argv[j - 1] = argv[j];
        argc--;
    }

    if (str_eq(argv[0], "exit")) {
        win->close_req = 1;
        win->dirty++;
        return;
    }
    if (str_eq(argv[0], "clear")) {
        tclear();
        prompt_line();
        render();
        return;
    }

    /* `install` в hex-шелле — фронтенд /bin/installer. */
    if (str_eq(argv[0], "install"))
        argv[0] = "installer";

    join_argv(cmd, INPUT_MAX, argv, argc);
    if (is_builtin(argv[0]))
        run_shell_line(cmd);
    else
        run_program(argv, argc);
}

/* ─── Ввод ─────────────────────────────────────────────────────────────── */
static int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int input_add_history(const char *s) {
    int i;
    if (!s[0])
        return 0;
    for (i = 0; i < hist_count; i++) {
        int idx = (hist_next - 1 - i + HIST_MAX * 2) % HIST_MAX;
        if (str_eq(hist[idx], s))
            return 0;
    }
    for (i = 0; i < INPUT_MAX - 1 && s[i]; i++)
        hist[hist_next][i] = s[i];
    hist[hist_next][i] = 0;
    hist_next = (hist_next + 1) % HIST_MAX;
    if (hist_count < HIST_MAX)
        hist_count++;
    return 1;
}

static void input_set(const char *s) {
    int i;
    for (i = 0; s[i] && i < INPUT_MAX - 1; i++)
        input[i] = s[i];
    input[i] = 0;
    input_len = i;
    input_pos = i;
}

static void input_redraw(void) {
    prompt_line();
    render_last_line();
}

static int input_key(unsigned int sc) {
    unsigned int c;

    if (sc == 0x1C) { /* Enter */
        input[input_len] = 0;
        twrite("\n");
        input_add_history(input);
        hist_pos = 0;
        input_len = input_pos = 0;
        command_run(input);
        input[0] = 0;
        return 1;
    }
    if (sc == 0x0E) { /* Backspace */
        int i;
        if (input_pos <= 0)
            return 0;
        for (i = input_pos - 1; i < input_len; i++)
            input[i] = input[i + 1];
        input_len--;
        input_pos--;
        input_redraw();
        return 1;
    }
    if (sc == 0x53) { /* Delete */
        int i;
        if (input_pos >= input_len)
            return 0;
        for (i = input_pos; i < input_len; i++)
            input[i] = input[i + 1];
        input_len--;
        input_redraw();
        return 1;
    }
    if (sc == 0x4B) { /* Left */
        if (input_pos > 0) input_pos--;
        input_redraw();
        return 1;
    }
    if (sc == 0x4D) { /* Right */
        if (input_pos < input_len) input_pos++;
        input_redraw();
        return 1;
    }
    if (sc == 0x47) { /* Home */
        input_pos = 0;
        input_redraw();
        return 1;
    }
    if (sc == 0x4F) { /* End */
        input_pos = input_len;
        input_redraw();
        return 1;
    }
    if (sc == 0x48 || sc == 0x50) { /* Up / Down: история */
        if (hist_count > 0) {
            if (sc == 0x48) {
                if (hist_pos < hist_count)
                    hist_pos++;
            } else {
                if (hist_pos > 1)
                    hist_pos--;
                else
                    hist_pos = 0;
            }
            if (hist_pos == 0)
                input_set("");
            else {
                int idx = (hist_next - hist_pos + HIST_MAX * 2) % HIST_MAX;
                input_set(hist[idx]);
            }
            input_redraw();
        }
        return 1;
    }

    c = abi_kbtranslate(sc);
    if (c == 0)
        return 0;
    if (c < 32 || c > 0x10FFFF)
        return 0;
    {
        int room = cols - prompt_len - 2;
        if (room < 1)
            room = 1;
        if (input_len >= INPUT_MAX - 2 || input_len >= room)
            return 0;
    }
    {
        int i;
        for (i = input_len; i > input_pos; i--)
            input[i] = input[i - 1];
        input[input_pos] = (char)unicode_cp(c);
        input_len++;
        input_pos++;
    }
    input_redraw();
    return 1;
}

/* ─── Старт ────────────────────────────────────────────────────────────── */
void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int slot = 0;
    unsigned int i;
    (void)vga_offset;

    if (argc > 1 && argv[1][0] >= '0' && argv[1][0] <= '9')
        slot = (unsigned int)(argv[1][0] - '0');

    if (gfx_begin() != 0)
        return;

    /* Ждём запись окна, которую создал менеджер. */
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
    cols = (int)win->w / 8;
    rows = ((int)win->h - WIN_TITLE_H) / 16;
    if (cols > TB_COLS) cols = TB_COLS;
    if (rows > TB_LINES) rows = TB_LINES;
    if (cols < 8) cols = 8;
    if (rows < 2) rows = 2;

    tclear();
    update_prompt();
    prompt_line();
    render();

    for (;;) {
        int now_focused = (win->flags & WIN_FOCUSED) != 0;
        int active = 0;

        if (win->close_req || win->magic != WIN_MAGIC)
            return;

        if (now_focused != focused) {
            focused = now_focused;
            render_last_line();
        }
        if (focused && !was_focused) {
            drain_keys();
        }
        was_focused = focused;

        if (focused && !child_mode) {
            if (abi_hotkey(HOTKEY_CTRL_C)) {
                twrite("^C\n");
                input_len = input_pos = 0;
                prompt_line();
                render();
                active = 1;
            }
            while (abi_kbhit()) {
                unsigned int sc = (unsigned int)abi_kbread();
                unsigned int base = sc & 0x7F;
                if (sc & 0x80)
                    continue;
                if (base == 0x2A || base == 0x36 ||
                    base == 0x1D || base == 0x38)
                    continue;
                input_key(sc);
                active = 1;
            }
        }
        /* Спим только когда нечего делать: пауза в тик после каждого нажатия
         * добавляла до 10 мс к отклику на каждую клавишу и команду. */
        if (!active)
            abi_sleep(abi_ticks() + 1);
    }
}
