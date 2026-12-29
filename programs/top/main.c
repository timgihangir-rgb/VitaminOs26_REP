/* programs/top/main.c — полноэкранный просмотрщик процессов в стиле htop.
 *
 * Это обычная ring-3 программа (/bin/top). Всё, что раньше жило в ядре
 * (src/top.rs), вынесено сюда: шапка с загрузкой CPU/памяти, цветная таблица
 * задач, сортировка, прокрутка и kill. Ядро отдаёт только данные через
 * ABI-трамплины proc_list/sysinfo/kill; экран program рисует сама, напрямую
 * в VGA-тень по 0xB8000.
 *
 * Клавиши:
 *   up/down, PgUp/PgDn, Home/End  — выбор задачи
 *   left/right или F6            — смена поля сортировки
 *   m или F2                     — удобное меню (сортировка, refresh, ядра)
 *   k или F9                     — kill выбранной задачи (с подтверждением)
 *   r                            — немедленное обновление
 *   h или F1                     — справка
 *   q, Esc или F10               — выход
 *
 * Многоядерность: в шапке показывается число онлайн-CPU, а под памятью —
 * отдельная загрузка каждого ядра (по LAPIC-тикам ядра через SYS_SYSINFO).
 *
 * Ctrl+C и переключение рабочих столов обрабатывает ядро (foreground_poll),
 * поэтому программе их ловить не нужно: она просто получит kill или будет
 * приостановлена вместе со столом.
 */

#include "../common/vitauser.h"

/* ─── Константы ───────────────────────────────────────────────────────── */

#define MAX_PROC       64
#define REFRESH_TICKS  (TICKS_PER_SEC)      /* кадр раз в секунду */
#define POLL_TICKS     1ULL                 /* опрос ввода: 1 мс */

#define ROW_TITLE      0
#define ROW_CPU        1
#define ROW_MEM        2
#define ROW_CORES      3
#define ROW_HINT()     ((int)scr_h - 2)
#define ROW_MSG()      ((int)scr_h - 1)

static int row_head = 4;
static int row_first = 5;

/* Колонки таблицы:
 *  0 маркер, 2 PID(5), 8 USER(8), 17 S, 19 TIME+(9), 29 CPU%(6), 37 COMMAND */
#define COL_PID        2
#define PID_W          5
#define COL_USER       8
#define USER_W         8
#define COL_STATE      17
#define COL_TIME       19
#define TIME_W         9
#define COL_CPU        29
#define CPU_W          6
#define COL_CMD        37

/* VGA-атрибуты. */
#define A_NORMAL       0x07
#define A_DIM          0x08
#define A_BOLD         0x0F
#define A_HEAD         0x0B
#define A_WHITE        0x0F
#define A_GREEN        0x0A
#define A_YELLOW       0x0E
#define A_RED          0x0C
#define A_BLUE         0x1F
#define A_CYAN         0x0B
#define A_SEL          0x70  /* чёрным по серому — выбранная строка */
#define A_FOOT         0x30  /* чёрным по голубому — строка подсказок */

#define SORT_CPU       0
#define SORT_TIME      1
#define SORT_PID       2
#define SORT_NAME      3

/* ─── Состояние ───────────────────────────────────────────────────────── */

struct trow {
    struct vu_proc p;
    unsigned int cpu_x10;
};

static unsigned int scr_w = 80;
static unsigned int scr_h = 30;

static struct trow rows[MAX_PROC];
static int nrows;
static struct vu_proc snap[MAX_PROC];
static struct {
    unsigned int pid;
    unsigned long long ticks;
} prev[MAX_PROC];
static int nprev;
static unsigned long long last_tick;

static struct vu_sysinfo si;
static unsigned int load100[3]; /* load average в сотых, без float */
static int load_next;

static unsigned int sel_pid = 0xFFFFFFFFu;
static int top_index;
static int sort_mode = SORT_CPU;
static unsigned long long refresh_ticks = TICKS_PER_SEC;
static int ncpu = 1;
static int show_cores = 1;
static unsigned int cpu_x10[VU_MAX_CPUS];
static unsigned int cpu_avg_x10;
static unsigned long long prev_cpu_ticks[VU_MAX_CPUS];
static unsigned long long prev_cpu_busy[VU_MAX_CPUS];

static int table_h(void) {
    int h = ROW_HINT() - row_first;
    return h < 1 ? 1 : h;
}

static int core_columns(void) {
    return scr_w >= 100 ? 2 : 1;
}

static void update_layout(void) {
    int cols;
    int cr;
    int max_rows;

    ncpu = (int)si.cpu_online;
    if (ncpu <= 0)
        ncpu = 1;
    if (ncpu > VU_MAX_CPUS)
        ncpu = VU_MAX_CPUS;
    cols = core_columns();
    cr = show_cores ? (ncpu + cols - 1) / cols : 0;
    max_rows = (int)scr_h - 8;
    if (max_rows < 1)
        max_rows = 1;
    if (cr > max_rows)
        cr = max_rows;
    row_head = ROW_CORES + cr;
    row_first = row_head + 1;
}

static char msg[96];
static unsigned char msg_attr = A_YELLOW;
static unsigned long long msg_until;

static void top_run(void);
static void clear_screen(void);

/* ─── Точка входа ─────────────────────────────────────────────────────── */

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    long sz = vita_syscall2(VITA_SYS_IOCTL, 4, 0);
    unsigned int c = sz > 0 ? ((unsigned int)sz & 0xFFFFu) : 0;
    unsigned int r = sz > 0 ? (((unsigned long)sz >> 16) & 0xFFFFu) : 0;
    (void)argc;
    (void)argv;
    (void)vga_offset;
    if (c >= 16 && c <= 1024)
        scr_w = c;
    if (r >= 4 && r <= 512)
        scr_h = r;
    top_run();
    /* htop оставляет чистый экран: затираем таблицу и отдаём шеллу верхнюю
     * строку. Иначе приглашение встаёт поверх старой шапки и экран прокручивается. */
    clear_screen();
    abi_ioctl(2, 0);
    *(volatile int *)EXIT_ROW_P = 0;
    *(volatile int *)EXIT_COL_P = 0;
}

/* ─── Мелкие утилиты без libc ─────────────────────────────────────────── */

static volatile unsigned char *vga = (volatile unsigned char *)0xB8000;

static int str_len(const char *s) {
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static void str_copy(char *dst, const char *src, int max) {
    int i = 0;
    while (i < max - 1 && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int u64_str(char *out, unsigned long long v) {
    char tmp[24];
    int n = 0;
    int i;
    if (v == 0) {
        out[0] = '0';
        return 1;
    }
    while (v) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    for (i = 0; i < n; i++)
        out[i] = tmp[n - 1 - i];
    return n;
}

static void put_ch(int row, int col, char ch, unsigned char attr);
static int put_uint(int row, int col, unsigned long long v, int width,
                    unsigned char attr);

/* Число с ведущими нулями: для долей секунды и load average. */
static void put_digits(int row, int col, unsigned int v, int width,
                       unsigned char attr) {
    while (width > 1) {
        unsigned int div = 1;
        int i;
        for (i = 1; i < width; i++)
            div *= 10;
        if (v >= div)
            break;
        put_ch(row, col++, '0', attr);
        width--;
    }
    put_uint(row, col, v, width, attr);
}

/* ─── VGA ─────────────────────────────────────────────────────────────── */

static void put_ch(int row, int col, char ch, unsigned char attr) {
    unsigned int off;
    if (row < 0 || row >= (int)scr_h || col < 0 || col >= (int)scr_w)
        return;
    off = ((unsigned int)row * scr_w + (unsigned int)col) * 2;
    vga[off] = (unsigned char)ch;
    vga[off + 1] = attr;
}

static int put_str(int row, int col, const char *s, unsigned char attr) {
    while (*s && col < (int)scr_w) {
        put_ch(row, col++, *s++, attr);
    }
    return col;
}

/* Строка фиксированной ширины с дописыванием пробелов (затирает хвост). */
static int put_str_w(int row, int col, const char *s, int max,
                     unsigned char attr) {
    int i = 0;
    while (i < max && s[i] && col + i < (int)scr_w) {
        put_ch(row, col + i, s[i], attr);
        i++;
    }
    for (; i < max && col + i < (int)scr_w; i++)
        put_ch(row, col + i, ' ', attr);
    return col + max;
}

static void put_right(int row, int col, int width, const char *s,
                      unsigned char attr) {
    int n = str_len(s);
    int i;
    if (n > width) {
        s += n - width;
        n = width;
    }
    for (i = 0; i < n; i++)
        put_ch(row, col + width - n + i, s[i], attr);
}

static int put_uint(int row, int col, unsigned long long v, int width,
                    unsigned char attr) {
    char b[24];
    int n = u64_str(b, v);
    int i;
    for (i = n; i < width; i++)
        put_ch(row, col++, ' ', attr);
    for (i = 0; i < n; i++)
        put_ch(row, col++, b[i], attr);
    return col;
}

static void fill_row(int row, unsigned char attr) {
    unsigned int i;
    unsigned int off;
    if (row < 0 || row >= (int)scr_h)
        return;
    off = (unsigned int)row * scr_w * 2;
    for (i = 0; i < scr_w; i++) {
        vga[off + i * 2] = ' ';
        vga[off + i * 2 + 1] = attr;
    }
}

static void clear_screen(void) {
    int r;
    for (r = 0; r < (int)scr_h; r++)
        fill_row(r, A_NORMAL);
    abi_ioctl(2, ((unsigned long)scr_h - 1) << 16);
}

/* ─── Форматирование ──────────────────────────────────────────────────── */

static void fmt_size(char *out, unsigned long long bytes) {
    const unsigned long long k = 1024ULL;
    const unsigned long long m = k * 1024ULL;
    const unsigned long long g = m * 1024ULL;
    unsigned long long base;
    unsigned long long whole;
    int tenth;
    int n = 0;
    char unit;

    if (bytes < k) {
        n = u64_str(out, bytes);
        out[n++] = 'B';
        out[n] = 0;
        return;
    }
    if (bytes < m) {
        base = k;
        unit = 'K';
    } else if (bytes < g) {
        base = m;
        unit = 'M';
    } else {
        base = g;
        unit = 'G';
    }
    whole = bytes / base;
    n = u64_str(out, whole);
    if (whole < 10) {
        tenth = (int)((bytes % base) * 10ULL / base);
        out[n++] = '.';
        out[n++] = (char)('0' + tenth);
    }
    out[n++] = unit;
    out[n] = 0;
}

static void fmt_time(char *out, unsigned long long ticks) {
    unsigned long long secs = ticks / TICKS_PER_SEC;
    unsigned long long h = secs / 3600ULL;
    unsigned long long m = (secs / 60ULL) % 60ULL;
    unsigned long long s = secs % 60ULL;
    int n = 0;
    if (h) {
        n = u64_str(out, h);
        out[n++] = ':';
        out[n++] = (char)('0' + (m / 10) % 10);
        out[n++] = (char)('0' + m % 10);
        out[n++] = ':';
        out[n++] = (char)('0' + (s / 10) % 10);
        out[n++] = (char)('0' + s % 10);
    } else {
        /* Сотые доли секунды из остатка тиков. */
        unsigned long long cs = (ticks % TICKS_PER_SEC) / (TICKS_PER_SEC / 100);
        n = u64_str(out, m);
        out[n++] = ':';
        out[n++] = (char)('0' + (s / 10) % 10);
        out[n++] = (char)('0' + s % 10);
        out[n++] = '.';
        out[n++] = (char)('0' + (cs / 10) % 10);
        out[n++] = (char)('0' + cs % 10);
    }
    out[n] = 0;
}

static int put_uptime(int row, int col) {
    unsigned long long ticks = abi_ticks();
    unsigned long long secs = ticks / TICKS_PER_SEC;
    unsigned long long h = secs / 3600ULL;
    unsigned long long m = (secs / 60ULL) % 60ULL;
    unsigned long long s = secs % 60ULL;
    col = put_uint(row, col, h, 1, A_WHITE);
    put_ch(row, col++, ':', A_WHITE);
    put_digits(row, col, (unsigned int)m, 2, A_WHITE);
    col += 2;
    put_ch(row, col++, ':', A_WHITE);
    put_digits(row, col, (unsigned int)s, 2, A_WHITE);
    return col + 2;
}

/* ─── Данные ──────────────────────────────────────────────────────────── */

static void sample(void) {
    unsigned long long now = abi_ticks();
    unsigned long long span = now - last_tick;
    int n = abi_proc_list(snap, MAX_PROC);
    int i;
    int j;
    int have_cpu_stats = 0;
    unsigned long long sum_t = 0;
    unsigned long long sum_b = 0;

    if (n < 0)
        n = 0;
    if (n > MAX_PROC)
        n = MAX_PROC;
    if (span == 0)
        span = 1;

    if (abi_sysinfo(&si, sizeof(si)) >= 0)
        update_layout();
    for (i = 0; i < VU_MAX_CPUS; i++) {
        cpu_x10[i] = 0;
        if (i < ncpu) {
            unsigned long long total = si.cpu_ticks[i];
            unsigned long long busy = si.cpu_busy[i];
            unsigned long long dt = total >= prev_cpu_ticks[i]
                                        ? total - prev_cpu_ticks[i] : 0;
            unsigned long long db = busy >= prev_cpu_busy[i]
                                        ? busy - prev_cpu_busy[i] : 0;
            prev_cpu_ticks[i] = total;
            prev_cpu_busy[i] = busy;
            if (dt > 0 && dt < 1000000000ULL) {
                unsigned long long v = (db * 1000ULL) / dt;
                if (v > 1000ULL)
                    v = 1000ULL;
                cpu_x10[i] = (unsigned int)v;
                sum_t += dt;
                sum_b += db;
                have_cpu_stats = 1;
            }
        }
    }
    if (have_cpu_stats) {
        unsigned long long avg = sum_t ? (sum_b * 1000ULL) / sum_t : 0;
        if (avg > 1000ULL)
            avg = 1000ULL;
        cpu_avg_x10 = (unsigned int)avg;
    }

    for (i = 0; i < n; i++) {
        unsigned long long delta = 0;
        for (j = 0; j < nprev; j++) {
            if (prev[j].pid == snap[i].pid) {
                delta = snap[i].ticks - prev[j].ticks;
                break;
            }
        }
        rows[i].p = snap[i];
        rows[i].cpu_x10 = (unsigned int)((delta * 1000ULL) / span);
        if (rows[i].cpu_x10 > 9999)
            rows[i].cpu_x10 = 9999;
        prev[i].pid = snap[i].pid;
        prev[i].ticks = snap[i].ticks;
    }
    nrows = n;
    nprev = n;
    last_tick = now;

    if (!have_cpu_stats) {
        unsigned long long busy_sum = 0;
        for (i = 0; i < n; i++)
            busy_sum += rows[i].cpu_x10;
        if (busy_sum > 1000ULL)
            busy_sum = 1000ULL;
        cpu_avg_x10 = (unsigned int)busy_sum;
        if (ncpu > 0)
            cpu_x10[0] = cpu_avg_x10;
    }
}

static void sort_rows(void) {
    int i;
    for (i = 1; i < nrows; i++) {
        struct trow cur = rows[i];
        int j = i - 1;
        while (j >= 0) {
            struct trow *a = &rows[j];
            int greater;
            switch (sort_mode) {
            case SORT_TIME:
                greater = a->p.ticks < cur.p.ticks;
                if (a->p.ticks == cur.p.ticks)
                    greater = a->p.pid > cur.p.pid;
                break;
            case SORT_PID:
                greater = a->p.pid > cur.p.pid;
                break;
            case SORT_NAME: {
                int d = 0;
                while (a->p.name[d] && a->p.name[d] == cur.p.name[d])
                    d++;
                greater = (unsigned char)a->p.name[d] >
                          (unsigned char)cur.p.name[d];
                break;
            }
            default:
                greater = a->cpu_x10 < cur.cpu_x10;
                if (a->cpu_x10 == cur.cpu_x10)
                    greater = a->p.pid > cur.p.pid;
                break;
            }
            if (!greater)
                break;
            rows[j + 1] = rows[j];
            j--;
        }
        rows[j + 1] = cur;
    }
}

static int find_sel(void) {
    int i;
    for (i = 0; i < nrows; i++)
        if (rows[i].p.pid == sel_pid)
            return i;
    return -1;
}

static void ensure_visible(int idx) {
    int th = table_h();
    if (th < 1)
        th = 1;
    if (top_index > idx)
        top_index = idx;
    if (idx >= top_index + th)
        top_index = idx - th + 1;
    if (nrows <= th)
        top_index = 0;
    else if (top_index > nrows - th)
        top_index = nrows - th;
    if (top_index < 0)
        top_index = 0;
}

static void move_sel(int delta) {
    int idx = find_sel();
    if (nrows == 0)
        return;
    if (idx < 0)
        idx = 0;
    else if (delta < 0 && idx == 0)
        return;
    idx += delta;
    if (idx < 0)
        idx = 0;
    if (idx >= nrows)
        idx = nrows - 1;
    sel_pid = rows[idx].p.pid;
    ensure_visible(idx);
}

static void set_msg(const char *text, unsigned char attr) {
    str_copy(msg, text, sizeof(msg));
    msg_attr = attr;
    msg_until = abi_ticks() + 3 * TICKS_PER_SEC;   /* сообщение держится 3 с */
}

static void msg_pid(const char *prefix, unsigned int pid, int ok) {
    char b[80];
    int n = 0;
    while (prefix[n] && n < 60) {
        b[n] = prefix[n];
        n++;
    }
    n += u64_str(b + n, pid);
    if (ok) {
        b[n++] = ' ';
        b[n++] = 'o';
        b[n++] = 'k';
    } else {
        b[n++] = ' ';
        b[n++] = 'f';
        b[n++] = 'a';
        b[n++] = 'i';
        b[n++] = 'l';
    }
    b[n] = 0;
    set_msg(b, ok ? A_GREEN : A_RED);
}

static int read_key(void) {
    for (;;) {
        int sc;
        while (!abi_kbhit())
            abi_sleep(abi_ticks() + POLL_TICKS);
        sc = (int)abi_kbread();
        if (sc == 0xE0) {
            /* Стрелки, Home/End, PgUp/PgDn приходят с префиксом E0. */
            while (!abi_kbhit())
                abi_sleep(abi_ticks() + POLL_TICKS);
            sc = (int)abi_kbread();
            if (sc & 0x80)
                continue;
            return 0x100 | sc;
        }
        if (sc & 0x80)
            continue; /* break-код */
        if (sc == 0x1D || sc == 0x2A || sc == 0x36 || sc == 0x38 ||
            sc == 0x3A || sc == 0x45 || sc == 0x46)
            continue; /* модификаторы и lock-клавиши */
        return sc;
    }
}

static void show_help(void) {
    static const char *const h[] = {
        "  top - htop-like process viewer (SMP aware)                ",
        "                                                            ",
        "  up/down, PgUp/PgDn, Home/End  select process              ",
        "  left/right / F6              change sort field            ",
        "  m / F2                        open convenient menu         ",
        "  k / F9                        kill selected process        ",
        "  r                             refresh now                  ",
        "  h / F1                        this help                    ",
        "  q / Esc / F10                 quit                         ",
        "                                                            ",
        "  CPU0, CPU1, ... under memory are per-core load bars.      ",
        "  The menu can switch sort, refresh rate and core bars.     ",
        "                                                            ",
        "  Ctrl+C terminates top; Ctrl+Shift+1..4 switches desktop.  ",
        "                                                            ",
        "  Press any key to return.                                 "
    };
    int r;
    int base = ((int)scr_h - (int)(sizeof(h) / sizeof(h[0]))) / 2;
    clear_screen();
    for (r = 0; r < (int)(sizeof(h) / sizeof(h[0])); r++) {
        int row = base + r;
        if (row < 0 || row >= (int)scr_h)
            continue;
        fill_row(row, A_NORMAL);
        put_str(row, 2, h[r], r == 0 ? A_BOLD : A_WHITE);
    }
    read_key();
}

/* Удобное меню: сортировка, частота обновления, пер-ядерные полосы,
 * kill/help/quit. Возвращает: 0 — перерисовать, 1 — kill, 2 — help, 3 — quit. */
static int show_menu(void) {
    static const char *const items[] = {
        "Sort by CPU%",
        "Sort by TIME+",
        "Sort by PID",
        "Sort by COMMAND",
        "Refresh: 0.5 s",
        "Refresh: 1.0 s",
        "Refresh: 2.0 s",
        "Per-core CPU bars",
        "Kill selected process",
        "Help",
        "Quit top"
    };
    const int nitems = (int)(sizeof(items) / sizeof(items[0]));
    int sel = 0;
    int result = 0;
    int w = 46;
    int x;
    int y;
    int box_h = nitems + 4;
    int done = 0;

    if (w > (int)scr_w - 2)
        w = (int)scr_w - 2;
    if (w < 20)
        w = 20;
    x = (int)scr_w > w ? ((int)scr_w - w) / 2 : 0;
    y = ((int)scr_h - box_h) / 2;
    if (y < 0)
        y = 0;

    if (sort_mode >= 0 && sort_mode < 4)
        sel = sort_mode;
    else if (refresh_ticks == TICKS_PER_SEC / 2)
        sel = 4;
    else if (refresh_ticks == TICKS_PER_SEC * 2)
        sel = 6;

    while (!done) {
        int r;
        clear_screen();
        for (r = 0; r < box_h && y + r < (int)scr_h; r++)
            fill_row(y + r, A_NORMAL);
        /* Рамка и заголовок. */
        if (y >= 0 && y < (int)scr_h) {
            int i;
            put_ch(y, x, '+', A_BOLD);
            for (i = 1; i < w - 1; i++)
                put_ch(y, x + i, '-', A_BOLD);
            put_ch(y, x + w - 1, '+', A_BOLD);
            put_str(y, x + 2, " top menu ", A_BOLD);
        }
        for (r = 0; r < nitems; r++) {
            int row = y + 2 + r;
            char label[64];
            int n = 0;
            int i;
            unsigned char attr = (r == sel) ? A_SEL : A_WHITE;
            if (row < 0 || row >= (int)scr_h)
                continue;
            put_ch(row, x, '|', A_DIM);
            put_ch(row, x + w - 1, '|', A_DIM);
            label[n++] = (r == sel) ? '>' : ' ';
            label[n++] = ' ';
            for (i = 0; items[r][i] && n < (int)sizeof(label) - 8; i++)
                label[n++] = items[r][i];
            if (r < 4 && r == sort_mode) {
                label[n++] = ' ';
                label[n++] = '*';
            } else if (r >= 4 && r <= 6) {
                unsigned long long want = (r == 4) ? TICKS_PER_SEC / 2
                                          : (r == 5) ? TICKS_PER_SEC
                                                     : TICKS_PER_SEC * 2;
                if (refresh_ticks == want) {
                    label[n++] = ' ';
                    label[n++] = '*';
                }
            } else if (r == 7) {
                str_copy(label + n, show_cores ? " [on]" : " [off]",
                         (int)sizeof(label) - n);
                n = str_len(label);
            }
            label[n] = 0;
            put_str_w(row, x + 1, label, w - 2, attr);
        }
        {
            int row = y + 2 + nitems;
            int i;
            if (row >= 0 && row < (int)scr_h) {
                put_ch(row, x, '+', A_BOLD);
                for (i = 1; i < w - 1; i++)
                    put_ch(row, x + i, '-', A_BOLD);
                put_ch(row, x + w - 1, '+', A_BOLD);
            }
        }
        {
            int row = y + 3 + nitems;
            if (row >= 0 && row < (int)scr_h)
                put_str(row, x + 1, "up/down  Enter apply  Esc close", A_DIM);
        }

        {
            int key = read_key();
            if (key == 0x148 || key == 0x10B) { /* Up */
                sel = (sel + nitems - 1) % nitems;
            } else if (key == 0x150 || key == 0x10D) { /* Down */
                sel = (sel + 1) % nitems;
            } else if (key == 0x01 || key == 0x10 || key == 0x32 ||
                       key == 0x3C) { /* Esc/q/m/F2 */
                done = 1;
            } else if (key == 0x1C || key == 0x20) { /* Enter/Space */
                if (sel < 4) {
                    sort_mode = sel;
                    sort_rows();
                    done = 1;
                } else if (sel <= 6) {
                    refresh_ticks = (sel == 4) ? TICKS_PER_SEC / 2
                                  : (sel == 5) ? TICKS_PER_SEC
                                               : TICKS_PER_SEC * 2;
                    done = 1;
                } else if (sel == 7) {
                    show_cores = !show_cores;
                    update_layout();
                    done = 1;
                } else if (sel == 8) {
                    result = 1;
                    done = 1;
                } else if (sel == 9) {
                    result = 2;
                    done = 1;
                } else {
                    result = 3;
                    done = 1;
                }
            }
        }
    }
    return result;
}

static void kill_selected(void) {
    int idx = find_sel();
    unsigned int pid;
    char b[80];
    int n;
    int confirm;

    if (idx < 0) {
        set_msg("no task selected", A_RED);
        return;
    }
    pid = rows[idx].p.pid;
    n = 0;
    str_copy(b + n, "Kill PID ", sizeof(b) - (unsigned)n);
    n = str_len(b);
    n += u64_str(b + n, pid);
    str_copy(b + n, "? [y/N]", sizeof(b) - (unsigned)n);
    set_msg(b, A_YELLOW);
    confirm = read_key();
    if (confirm != 0x15) { /* y */
        set_msg("cancelled", A_DIM);
        return;
    }
    msg_pid("killed pid ", pid, abi_kill(pid) == 0);
}

/* ─── Отрисовка ───────────────────────────────────────────────────────── */

static int draw_bar(int row, int col, const char *label,
                    unsigned long long used, unsigned long long total,
                    int width, unsigned char fill_attr) {
    int filled = 0;
    int i;
    unsigned long long p10;

    col = put_str(row, col, label, A_BOLD);
    put_ch(row, col++, '[', A_DIM);
    if (total)
        filled = (int)((used * (unsigned long long)width) / total);
    if (filled > width)
        filled = width;
    for (i = 0; i < width; i++)
        put_ch(row, col + i, i < filled ? '|' : ' ',
               i < filled ? fill_attr : A_DIM);
    col += width;
    put_ch(row, col++, ']', A_DIM);
    put_ch(row, col++, ' ', A_NORMAL);
    p10 = total ? (used * 1000ULL) / total : 0;
    if (p10 > 1000)
        p10 = 1000;
    col = put_uint(row, col, p10 / 10, 3, A_WHITE);
    put_ch(row, col++, '.', A_WHITE);
    put_ch(row, col++, (char)('0' + p10 % 10), A_WHITE);
    return col;
}

static void draw_title(void) {
    int c = 0;
    c = put_str(ROW_TITLE, c, "  ", A_NORMAL);
    c = put_str(ROW_TITLE, c, "top", A_BOLD);
    c = put_str(ROW_TITLE, c, " - up ", A_NORMAL);
    c = put_uptime(ROW_TITLE, c);
    c = put_str(ROW_TITLE, c, "  load average: ", A_DIM);
    {
        int newest = (load_next + 2) % 3;
        int k;
        for (k = 0; k < 3; k++) {
            unsigned int v = load100[(newest + k) % 3];
            c = put_uint(ROW_TITLE, c, v / 100, 1, A_WHITE);
            put_ch(ROW_TITLE, c++, '.', A_WHITE);
            put_digits(ROW_TITLE, c, v % 100, 2, A_WHITE);
            c += 2;
            if (k < 2) {
                put_ch(ROW_TITLE, c++, ',', A_DIM);
                put_ch(ROW_TITLE, c++, ' ', A_DIM);
            }
        }
    }
    if (c + 13 < (int)scr_w) {
        c = put_str(ROW_TITLE, c, "  CPUs: ", A_DIM);
        c = put_uint(ROW_TITLE, c,
                     si.cpu_online ? si.cpu_online : (unsigned int)ncpu,
                     1, A_WHITE);
        c = put_str(ROW_TITLE, c, "/", A_DIM);
        put_uint(ROW_TITLE, c,
                 si.cpu_total ? si.cpu_total : (unsigned int)ncpu,
                 1, A_WHITE);
    }
}

static void draw_cpu_line(void) {
    unsigned int busy = cpu_avg_x10;
    unsigned int running = 0;
    unsigned int paused = 0;
    unsigned int sleeping;
    int i;
    int c;

    for (i = 0; i < nrows; i++) {
        if (rows[i].p.flags & VU_PROC_SUSPENDED)
            paused++;
        else if (rows[i].p.state == 1)
            running++;
    }
    if (busy > 1000)
        busy = 1000;
    sleeping = si.task_count > running + paused
                   ? si.task_count - running - paused : 0;

    c = draw_bar(ROW_CPU, 0, "CPU", busy, 1000, 18,
                 busy >= 700 ? A_RED : (busy >= 300 ? A_YELLOW : A_GREEN));
    c = put_str(ROW_CPU, c, "  CPUs: ", A_DIM);
    c = put_uint(ROW_CPU, c,
                 si.cpu_online ? si.cpu_online : (unsigned int)ncpu,
                 1, A_WHITE);
    c = put_str(ROW_CPU, c, "/", A_DIM);
    c = put_uint(ROW_CPU, c,
                 si.cpu_total ? si.cpu_total : (unsigned int)ncpu,
                 1, A_WHITE);
    c = put_str(ROW_CPU, c, "  tasks: ", A_NORMAL);
    c = put_uint(ROW_CPU, c, si.task_count, 2, A_BOLD);
    c = put_str(ROW_CPU, c, " ", A_NORMAL);
    c = put_uint(ROW_CPU, c, running, 2, A_GREEN);
    c = put_str(ROW_CPU, c, " running, ", A_NORMAL);
    c = put_uint(ROW_CPU, c, sleeping, 2, A_WHITE);
    c = put_str(ROW_CPU, c, " sleeping, ", A_NORMAL);
    c = put_uint(ROW_CPU, c, paused, 2, A_DIM);
    put_str(ROW_CPU, c, " paused", A_DIM);
}

static void draw_cores(void) {
    int cols;
    int col_w;
    int cr;
    int max_rows;
    int r;
    int cc;

    if (!show_cores || ncpu <= 0)
        return;
    cols = core_columns();
    col_w = (int)scr_w / cols;
    cr = (ncpu + cols - 1) / cols;
    max_rows = (int)scr_h - 8;
    if (max_rows < 0)
        max_rows = 0;
    if (cr > max_rows)
        cr = max_rows;
    for (r = 0; r < cr; r++) {
        int row = ROW_CORES + r;
        fill_row(row, A_NORMAL);
        for (cc = 0; cc < cols; cc++) {
            int i = r * cols + cc;
            char label[8];
            int n;
            unsigned char attr;
            int col = cc * col_w;
            int bar_w;
            if (i >= ncpu)
                continue;
            n = 0;
            label[n++] = 'C';
            label[n++] = 'P';
            label[n++] = 'U';
            n += u64_str(label + n, (unsigned long long)i);
            label[n] = 0;
            bar_w = (cols == 1) ? 18 : 14;
            attr = cpu_x10[i] >= 700 ? A_RED
                 : (cpu_x10[i] >= 300 ? A_YELLOW : A_GREEN);
            draw_bar(row, col, label, cpu_x10[i], 1000, bar_w, attr);
        }
    }
}

static void draw_mem_line(void) {
    unsigned long long total = (unsigned long long)si.total_kb * 1024ULL;
    unsigned long long used = (unsigned long long)si.used_kb * 1024ULL;
    char a[24];
    char b[24];
    int c;

    c = draw_bar(ROW_MEM, 0, "Mem", used, total, 18, A_CYAN);
    fmt_size(a, used);
    fmt_size(b, total);
    c = put_str(ROW_MEM, c + 1, a, A_WHITE);
    c = put_str(ROW_MEM, c, "/", A_DIM);
    c = put_str(ROW_MEM, c, b, A_WHITE);
    c = put_str(ROW_MEM, c + 2, "Heap", A_BOLD);
    draw_bar(ROW_MEM, c, "", si.heap_used, si.heap_total, 10, A_YELLOW);
}

static void draw_columns(void) {
    fill_row(row_head, A_DIM);
    put_right(row_head, COL_PID, PID_W, "PID",
              sort_mode == SORT_PID ? A_YELLOW : A_HEAD);
    put_str(row_head, COL_USER, "USER",
            sort_mode == SORT_NAME ? A_YELLOW : A_HEAD);
    put_ch(row_head, COL_STATE, 'S', A_HEAD);
    put_str(row_head, COL_TIME, "TIME+",
            sort_mode == SORT_TIME ? A_YELLOW : A_HEAD);
    put_str(row_head, COL_CPU, "CPU%",
            sort_mode == SORT_CPU ? A_YELLOW : A_HEAD);
    put_str(row_head, COL_CMD, "COMMAND", A_HEAD);
}

static void draw_proc(int screen_row, int idx) {
    struct trow *r = &rows[idx];
    unsigned char base = r->p.pid == sel_pid ? A_SEL : A_NORMAL;
    unsigned char attr;
    char ubuf[16];
    char cbuf[12];
    char tbuf[24];
    int n;
    unsigned char state_attr;
    char state_ch;

    fill_row(screen_row, base);

    put_ch(screen_row, 0, r->p.pid == sel_pid ? '>' : ' ', base);
    put_uint(screen_row, COL_PID, r->p.pid, PID_W,
             base != A_SEL && r->p.uid == 0 ? A_YELLOW : base);

    if (r->p.uid == 0) {
        str_copy(ubuf, "root", sizeof(ubuf));
    } else {
        u64_str(ubuf, r->p.uid);
    }
    put_str_w(screen_row, COL_USER, ubuf, USER_W,
              base != A_SEL ? A_CYAN : base);

    if (r->p.flags & VU_PROC_SUSPENDED) {
        state_ch = 'P';
        state_attr = A_DIM;
    } else if (r->p.state == 1) {
        state_ch = 'R';
        state_attr = A_GREEN;
    } else if (r->p.state == 3) {
        state_ch = 'Z';
        state_attr = A_RED;
    } else {
        state_ch = 'S';
        state_attr = A_WHITE;
    }
    put_ch(screen_row, COL_STATE, state_ch,
           base != A_SEL ? state_attr : base);

    fmt_time(tbuf, r->p.ticks);
    put_right(screen_row, COL_TIME, TIME_W, tbuf, base);

    n = u64_str(cbuf, r->cpu_x10 / 10);
    cbuf[n++] = '.';
    cbuf[n++] = (char)('0' + r->cpu_x10 % 10);
    cbuf[n] = 0;
    attr = base;
    if (base != A_SEL && r->cpu_x10 >= 500)
        attr = A_RED;
    else if (base != A_SEL && r->cpu_x10 >= 100)
        attr = A_YELLOW;
    put_right(screen_row, COL_CPU, CPU_W, cbuf, attr);

    attr = base;
    if (base != A_SEL) {
        if (r->p.flags & VU_PROC_CURRENT)
            attr = A_CYAN;
        else if (r->p.state == 1)
            attr = A_GREEN;
    }
    put_str(screen_row, COL_CMD, r->p.name, attr);
}

static void draw_table(void) {
    int th = table_h();
    int slot;
    for (slot = 0; slot < th; slot++) {
        int row = row_first + slot;
        int idx = top_index + slot;
        if (row >= ROW_HINT())
            break;
        fill_row(row, A_NORMAL);
        if (idx < nrows)
            draw_proc(row, idx);
    }
}

static void draw_footer(void) {
    fill_row(ROW_HINT(), A_FOOT);
    if (scr_w >= 76)
        put_str(ROW_HINT(), 0,
                "F1 Help  F2/M Menu  F6 Sort  F9 Kill  F10 Quit   "
                "up/dn Select  left/right Sort",
                A_FOOT);
    else
        put_str(ROW_HINT(), 0,
                "F1 Help  M Menu  F6 Sort  F9 Kill  F10 Quit",
                A_FOOT);
}

static void draw_message(void) {
    fill_row(ROW_MSG(), A_NORMAL);
    if (msg[0] && abi_ticks() < msg_until)
        put_str(ROW_MSG(), 0, msg, msg_attr);
}

static void draw_all(void) {
    int r;
    for (r = 0; r < row_first; r++)
        fill_row(r, A_NORMAL);
    draw_title();
    draw_cpu_line();
    draw_mem_line();
    draw_cores();
    draw_columns();
    draw_table();
    draw_footer();
    draw_message();
}

/* ─── Главный цикл ────────────────────────────────────────────────────── */

static void top_run(void) {
    unsigned long long next;
    int redraw = 1;
    int quit = 0;

    clear_screen();
    abi_sysinfo(&si, sizeof(si));
    update_layout();
    last_tick = abi_ticks();
    sample();
    sort_rows();
    if (nrows > 0) {
        sel_pid = rows[0].p.pid;
        ensure_visible(0);
    }

    next = last_tick + refresh_ticks;
    while (!quit) {
        unsigned long long now;

        if (redraw) {
            draw_all();
            redraw = 0;
        }
        now = abi_ticks();
        if (now >= next) {
            load100[load_next % 3] = si.ready_count * 100u;
            load_next++;
            sample();
            sort_rows();
            if (find_sel() < 0 && nrows > 0) {
                sel_pid = rows[0].p.pid;
                top_index = 0;
            }
            ensure_visible(find_sel() < 0 ? 0 : find_sel());
            next = now + refresh_ticks;
            redraw = 1;
            continue;
        }
        if (abi_kbhit()) {
            int key = read_key();
            int act = 0;
            switch (key) {
            case 0x10: /* q */
            case 0x01: /* Esc */
            case 0x44: /* F10 */
                quit = 1;
                break;
            case 0x23: /* h */
            case 0x3B: /* F1 */
                show_help();
                act = 1;
                break;
            case 0x32: /* m */
            case 0x3C: /* F2 */
                {
                    int res = show_menu();
                    if (res == 1) {
                        kill_selected();
                        act = 3;
                    } else if (res == 2) {
                        show_help();
                        act = 1;
                    } else if (res == 3) {
                        quit = 1;
                    } else {
                        act = 1;
                    }
                }
                break;
            case 0x40: /* F6 */
            case 0x14B: /* left */
                sort_mode = (sort_mode + 3) % 4;
                sort_rows();
                act = 1;
                break;
            case 0x14D: /* right */
                sort_mode = (sort_mode + 1) % 4;
                sort_rows();
                act = 1;
                break;
            case 0x25: /* k */
            case 0x43: /* F9 */
                kill_selected();
                act = 3;
                break;
            case 0x13: /* r */
                act = 3;
                break;
            case 0x148: /* Up */
                move_sel(-1);
                act = 1;
                break;
            case 0x150: /* Down */
                move_sel(1);
                act = 1;
                break;
            case 0x149: /* PgUp */
                move_sel(-table_h());
                act = 1;
                break;
            case 0x151: /* PgDn */
                move_sel(table_h());
                act = 1;
                break;
            case 0x147: /* Home */
                if (nrows > 0) {
                    sel_pid = rows[0].p.pid;
                    top_index = 0;
                    act = 1;
                }
                break;
            case 0x14F: /* End */
                if (nrows > 0) {
                    sel_pid = rows[nrows - 1].p.pid;
                    top_index = nrows - 1;
                    ensure_visible(nrows - 1);
                    act = 1;
                }
                break;
            default:
                break;
            }
            if (act == 3) {
                next = abi_ticks();
                redraw = 1;
            } else if (act == 1) {
                redraw = 1;
            }
            continue;
        }
        abi_sleep(abi_ticks() + POLL_TICKS);
    }
}
