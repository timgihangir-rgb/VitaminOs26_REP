/* programs/common/vitauser.h — общие мелочи для программ, работающих с
 * учётными записями (sudouser).
 *
 * Общей libc в системе нет, поэтому и вывод в VGA, и чтение клавиатуры, и
 * вызовы системных функций приходится писать руками. Здесь они собраны один
 * раз; функции и таблицы static, поэтому каждый бинарник тянет только нужное.
 *
 * Заголовок подключается как "../common/vitauser.h": сборщик программ
 * компилирует все *.c внутри каталога программы, а этот файл лежит рядом с
 * ними, а не внутри, и в бинарник сам по себе не попадает.
 *
 * ВАЖНО: `_start` обязан быть первой функцией в main.c - ядро выполняет
 * бинарник с самого первого байта. */

#ifndef VITAUSER_H
#define VITAUSER_H

#include "tty.h"

/* ─── Адреса трамплинов (см. src/progabi.rs) ─────────────────────────── */
#define TICKS_PTR   0x7800
#define HLT_PTR     0x7808
#define VFS_READ_PTR 0x7818
#define SLEEP_PTR   0x7820
#define KBHIT_PTR   0x7828
#define KBREAD_PTR  0x7830
#define IOCTL_PTR   0x7838
#define EXIT_ROW_P  0x708C
#define EXIT_COL_P  0x7090
#define EXIT_CODE_P 0x7098
#define AUTH_PTR    0x7868
#define GETUID_PTR  0x7870
#define WHOAMI_PTR  0x7878
#define USERADD_PTR 0x7880
#define USERDEL_PTR 0x7888
#define EXEC_PTR    0x7890
#define WAIT_PTR    0x7898
#define DISK_LIST_PTR 0x78B0
#define BIN_LIST_PTR  0x78B8
#define INSTALL_PTR   0x78C0
#define REBOOT_PTR    0x78C8
#define LOGIN_PTR     0x78D0
#define PROC_LIST_PTR 0x78E0
#define KILL_PTR      0x78E8
#define SYSINFO_PTR   0x78F0
#define SHELL_PTR     0x7958

typedef unsigned long long (*fn_ticks)(void);

/* Тиков PIT в секунде: таймер ядра настроен на 1000 Гц (тик = 1 мс),
 * см. scheduler::TICKS_PER_SEC в src/scheduler.rs. Все паузы и таймауты
 * считаются отсюда: abi_sleep(abi_ticks() + N) — это N миллисекунд. */
#define TICKS_PER_SEC 1000ULL

typedef void (*fn_hlt)(void);
typedef int (*fn_vfs_read)(const char *, void *, unsigned int);
typedef int (*fn_sleep)(unsigned long long);
typedef int (*fn_kbhit)(void);
typedef int (*fn_kbread)(void);
typedef int (*fn_ioctl)(int, unsigned long);
typedef int (*fn_auth)(const char *);
typedef int (*fn_getuid)(void);
typedef int (*fn_whoami)(char *, unsigned int);
typedef int (*fn_useradd)(const char *, const char *);
typedef int (*fn_userdel)(const char *);
typedef int (*fn_exec)(const char *, unsigned int, const char **);
typedef int (*fn_wait)(unsigned int);
typedef int (*fn_disk_list)(void *, unsigned int);
typedef int (*fn_bin_list)(char *, unsigned int);
typedef int (*fn_install)(unsigned int, const char *, const char *, const char *);
typedef void (*fn_reboot)(void);
typedef int (*fn_login)(const char *, const char *);
typedef int (*fn_proc_list)(void *, unsigned int);
typedef int (*fn_kill)(unsigned int);
typedef int (*fn_sysinfo)(void *, unsigned int);
typedef int (*fn_shell)(unsigned int, const char *, char *, unsigned int);
typedef int (*fn_reap)(unsigned int);

#define abi_ticks()   ((*(volatile fn_ticks *)TICKS_PTR)())
#define abi_hlt()     ((*(volatile fn_hlt *)HLT_PTR)())
#define abi_vfs_read(p, b, m) \
    ((*(volatile fn_vfs_read *)VFS_READ_PTR)((p), (b), (m)))
#define abi_sleep(t)  ((*(volatile fn_sleep *)SLEEP_PTR)((t)))
#define abi_kbhit()   ((*(volatile fn_kbhit *)KBHIT_PTR)())
#define abi_kbread()  ((*(volatile fn_kbread *)KBREAD_PTR)())
#define abi_ioctl(c, a) ((*(volatile fn_ioctl *)IOCTL_PTR)((c), (a)))
#define abi_auth(p)   ((*(volatile fn_auth *)AUTH_PTR)(p))
#define abi_getuid()  ((*(volatile fn_getuid *)GETUID_PTR)())
#define abi_whoami(b, m) ((*(volatile fn_whoami *)WHOAMI_PTR)((b), (m)))
#define abi_useradd(n, p) ((*(volatile fn_useradd *)USERADD_PTR)((n), (p)))
#define abi_userdel(n) ((*(volatile fn_userdel *)USERDEL_PTR)(n))
#define abi_exec(p, c, a) ((*(volatile fn_exec *)EXEC_PTR)((p), (c), (a)))
#define abi_wait(p)   ((*(volatile fn_wait *)WAIT_PTR)(p))
#define abi_disk_list(b, m) ((*(volatile fn_disk_list *)DISK_LIST_PTR)((b), (m)))
#define abi_bin_list(b, m)  ((*(volatile fn_bin_list *)BIN_LIST_PTR)((b), (m)))
#define abi_install(i, d, n, p) \
    ((*(volatile fn_install *)INSTALL_PTR)((i), (d), (n), (p)))
#define abi_reboot()  ((*(volatile fn_reboot *)REBOOT_PTR)())
#define abi_login(u, p) ((*(volatile fn_login *)LOGIN_PTR)((u), (p)))
#define abi_proc_list(b, m) \
    ((*(volatile fn_proc_list *)PROC_LIST_PTR)((b), (m)))
#define abi_kill(p)   ((*(volatile fn_kill *)KILL_PTR)(p))
#define abi_sysinfo(b, m) \
    ((*(volatile fn_sysinfo *)SYSINFO_PTR)((b), (m)))
/* op 0: выполнить строку команды; op 1: получить приглашение шелла. */
#define abi_shell(op, cmd, buf, max) \
    ((*(volatile fn_shell *)SHELL_PTR)((op), (cmd), (buf), (max)))
#define abi_reap(p)   ((*(volatile fn_reap *)REAP_PTR)((p)))

/* ─── Снимок задач и системных счётчиков (см. src/syscall.rs) ────────────
 *
 * Раскладка обязана совпадать с sys_proc_list/sys_sysinfo: ядро пишет поля
 * по фиксированным смещениям, а не копирует struct. Размеры: 64 + 64 байта. */
#define VU_PROC_SIZE 64
#define VU_PROC_CURRENT   1
#define VU_PROC_SUSPENDED 2

struct vu_proc {
    unsigned int pid;              /* 0 */
    unsigned int state;            /* 4: 0 ready, 1 running, 2 blocked, 3 finished */
    unsigned int flags;            /* 8 */
    unsigned int uid;              /* 12 */
    unsigned long long ticks;      /* 16 */
    char name[40];                 /* 24 */
};

struct vu_sysinfo {
    unsigned long long ticks;      /* 0 */
    unsigned long long heap_used;  /* 8 */
    unsigned long long heap_total; /* 16 */
    unsigned long long heap_peak;  /* 24 */
    unsigned int task_count;       /* 32 */
    unsigned int ready_count;      /* 36 */
    unsigned int total_kb;         /* 40 */
    unsigned int used_kb;          /* 44 */
    unsigned int current_pid;      /* 48 */
    unsigned int reserved;         /* 52 */
    unsigned long long reserved2;  /* 56 */
};

/* ─── Вывод в VGA ────────────────────────────────────────────────────────
 *
 * Программа пишет в свой кусок текстового экрана начиная с vga_offset,
 * который ядро передаёт в rdx. В конце обязательно сообщаем шеллу, где
 * остановились (EXIT_ROW/EXIT_COL), иначе промпт нарисуется поверх вывода.
 *
 * Размер сетки не 80x30: композитор выбирает его под разрешение монитора
 * (см. fit_grid в src/fb.rs) и публикует в GRID_COLS/GRID_ROWS. Читаем один
 * раз при старте, иначе перенос строки и выход за нижнюю границу считались
 * бы по старой сетке. */

#define GRID_COLS_P 0x78A0
#define GRID_ROWS_P 0x78A4

static unsigned int vu_row;
static unsigned int vu_col;
static unsigned int vu_cols = 80;
static unsigned int vu_rows = 30;

static void vu_init(unsigned int vga_offset) {
    unsigned int c = *(volatile unsigned int *)GRID_COLS_P;
    unsigned int r = *(volatile unsigned int *)GRID_ROWS_P;
    if (c >= 16 && c <= 1024)
        vu_cols = c;
    if (r >= 4 && r <= 512)
        vu_rows = r;
    vu_row = vga_offset / (vu_cols * 2);
    vu_col = (vga_offset % (vu_cols * 2)) / 2;
}

/* ─── TTY-режим для программ из /bin ──────────────────────────────────────
 * Первый вывод/ввод определяет, есть ли у задачи контролирующий TTY.
 * Если SYS_WRITE вернул -1 — работаем по старому пути через 0xB8000. */
static int vu_tty_mode = -1;  /* -1 unknown, 0 legacy, 1 tty */
static char vu_cur_attr = -1;

static void vu_tty_detect(void) {
    if (vu_tty_mode < 0)
        vu_tty_mode = (abi_write(1, "", 0) < 0) ? 0 : 1;
}

static unsigned int vu_cp1251_utf8(unsigned char b, char out[4]) {
    unsigned int cp;
    if (b == 0xA8) cp = 0x0401;
    else if (b == 0xB8) cp = 0x0451;
    else if (b >= 0xC0 && b <= 0xDF) cp = 0x0410 + (b - 0xC0);
    else if (b >= 0xE0) cp = 0x0430 + (b - 0xE0);
    else cp = b;
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    out[0] = (char)(0xE0 | (cp >> 12));
    out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
}

static void vu_tty_write(const char *s, unsigned int len, char attr) {
    static const unsigned char ansi_to_vga[16] = {
        0, 4, 2, 6, 1, 5, 3, 7, 8, 12, 10, 14, 9, 13, 11, 15
    };
    if (vu_cur_attr != attr) {
        char seq[24];
        unsigned int fg_idx = (unsigned int)attr & 0x0F;
        unsigned int bg_idx = ((unsigned int)attr >> 4) & 0x0F;
        unsigned int fg = 0, bg = 0, i, n = 0;
        for (i = 0; i < 16; i++) {
            if (ansi_to_vga[i] == fg_idx) fg = i;
            if (ansi_to_vga[i] == bg_idx) bg = i;
        }
        seq[n++] = 0x1B; seq[n++] = '['; seq[n++] = '0'; seq[n++] = ';';
        seq[n++] = '3';
        seq[n++] = (char)('0' + (fg < 8 ? fg : fg - 8));
        seq[n++] = ';';
        seq[n++] = '4';
        seq[n++] = (char)('0' + (bg < 8 ? bg : bg - 8));
        seq[n++] = 'm';
        vu_cur_attr = attr;
        while (n > 0) {
            long w = abi_write(1, seq, n);
            if (w <= 0) break;
            n -= (unsigned int)w;
        }
    }
    while (len > 0) {
        long w = abi_write(1, s, len);
        if (w <= 0) break;
        s += w;
        len -= (unsigned int)w;
    }
}

static void vu_put(char ch, char attr) {
    volatile char *vga;
    vu_tty_detect();
    if (vu_tty_mode == 1) {
        if ((unsigned char)ch >= 0x80) {
            char u[4];
            unsigned int n = vu_cp1251_utf8((unsigned char)ch, u);
            vu_tty_write(u, n, attr);
        } else {
            vu_tty_write(&ch, 1, attr);
        }
        return;
    }
    vga = (volatile char *)0xB8000;
    if (ch == '\r') {
        vu_col = 0;
        return;
    }
    if (ch == '\n') {
        if (vu_col != 0)
            vu_row++;
        vu_col = 0;
        if (vu_row >= vu_rows)
            vu_row = vu_rows - 1;
        return;
    }
    if (vu_col >= vu_cols) {
        vu_row++;
        vu_col = 0;
    }
    if (vu_row >= vu_rows)
        vu_row = vu_rows - 1;
    unsigned int off = (vu_row * vu_cols + vu_col) * 2;
    vga[off] = ch;
    vga[off + 1] = attr;
    vu_col++;
}

static void vu_puts(const char *s, char attr) {
    vu_tty_detect();
    if (vu_tty_mode == 1) {
        unsigned int i = 0;
        while (s[i]) {
            unsigned char c = (unsigned char)s[i];
            unsigned int need, k, cp = 0;
            int valid = 1;
            if (c < 0x80) {
                vu_tty_write(&s[i], 1, attr);
                i++;
                continue;
            }
            if (c >= 0xC2 && c <= 0xDF) { need = 1; cp = c & 0x1F; }
            else if (c >= 0xE0 && c <= 0xEF) { need = 2; cp = c & 0x0F; }
            else if (c >= 0xF0 && c <= 0xF4) { need = 3; cp = c & 0x07; }
            else { need = 255; valid = 0; }
            if (valid) {
                for (k = 1; k <= need; k++) {
                    unsigned char d = (unsigned char)s[i + k];
                    if (d == 0 || (d & 0xC0) != 0x80) { valid = 0; break; }
                    cp = (cp << 6) | (d & 0x3F);
                }
            }
            if (valid) {
                vu_tty_write(&s[i], need + 1, attr);
                i += need + 1;
            } else {
                char u[4];
                unsigned int n = vu_cp1251_utf8(c, u);
                vu_tty_write(u, n, attr);
                i++;
            }
        }
        return;
    }
    while (*s)
        vu_put(*s++, attr);
}

/* Атрибуты: чтобы подсказки и ошибки читались, а не сливались. */
#define ATTR_WHITE 0x0F
#define ATTR_CYAN  0x0B
#define ATTR_RED   0x0C
#define ATTR_GREEN 0x0A

/* Сообщаем шеллу позицию и выходим: возврат из _start уходит на hlt-стаб,
 * который ядро кладёт на верхушку user-стека (см. scheduler::spawn_user). */
#define VU_EXIT()                                                            \
    do {                                                                     \
        volatile int *r = (volatile int *)EXIT_ROW_P;                        \
        volatile int *c = (volatile int *)EXIT_COL_P;                        \
        *r = (int)vu_row;                                                    \
        *c = (int)vu_col;                                                    \
        return;                                                              \
    } while (0)

/* Выход с кодом возврата: шелл читает его после завершения программы
 * (exec::last_exit_code). */
#define VU_EXIT_CODE(code)                                                  \
    do {                                                                     \
        volatile int *e = (volatile int *)EXIT_CODE_P;                       \
        *e = (code);                                                         \
        VU_EXIT();                                                           \
    } while (0)

/* ─── Ввод с клавиатуры ─────────────────────────────────────────────────
 *
 * Ядро отдаёт сканкоды набора 1 и ASCII не переводит. Раскладка одна (US),
 * поэтому из модификаторов нужен только Shift - ровно как и в
 * keyboard::read_key в ядре. */

static const char vu_keymap[256] = {
    [0x02] = '1',  [0x03] = '2',  [0x04] = '3',  [0x05] = '4',
    [0x06] = '5',  [0x07] = '6',  [0x08] = '7',  [0x09] = '8',
    [0x0A] = '9',  [0x0B] = '0',  [0x0C] = '-',  [0x0D] = '=',
    [0x10] = 'q',  [0x11] = 'w',  [0x12] = 'e',  [0x13] = 'r',
    [0x14] = 't',  [0x15] = 'y',  [0x16] = 'u',  [0x17] = 'i',
    [0x18] = 'o',  [0x19] = 'p',  [0x1A] = '[',  [0x1B] = ']',
    [0x1E] = 'a',  [0x1F] = 's',  [0x20] = 'd',  [0x21] = 'f',
    [0x22] = 'g',  [0x23] = 'h',  [0x24] = 'j',  [0x25] = 'k',
    [0x26] = 'l',  [0x27] = ';',  [0x28] = '\'', [0x29] = '`',
    [0x2B] = '\\', [0x2C] = 'z',  [0x2D] = 'x',  [0x2E] = 'c',
    [0x2F] = 'v',  [0x30] = 'b',  [0x31] = 'n',  [0x32] = 'm',
    [0x33] = ',',  [0x34] = '.',  [0x35] = '/',  [0x39] = ' ',
};

/* Что эти же клавиши дают с Shift. Буквы верхним регистром получаются из
 * keymap, здесь только символы. */
static const char vu_shiftmap[256] = {
    [0x02] = '!',  [0x03] = '@',  [0x04] = '#',  [0x05] = '$',
    [0x06] = '%',  [0x07] = '^',  [0x08] = '&',  [0x09] = '*',
    [0x0A] = '(',  [0x0B] = ')',  [0x0C] = '_',  [0x0D] = '+',
    [0x1A] = '{',  [0x1B] = '}',  [0x27] = ':',  [0x28] = '"',
    [0x29] = '~',  [0x2B] = '|',  [0x33] = '<',  [0x34] = '>',
    [0x35] = '?',
};

/* ASCII по сканкоду; 0 - клавиша не даёт символа. */
static char vu_ascii(unsigned int sc, int shift) {
    if (sc >= 256)
        return 0;
    char c = vu_keymap[sc];
    if (!c)
        return 0;
    if (shift) {
        char s = vu_shiftmap[sc];
        if (s)
            return s;
        if (c >= 'a' && c <= 'z')
            return (char)(c - 'a' + 'A');
    }
    return c;
}

/* Читает строку до Enter. При echo == 0 символы не печатаются (пароль),
 * но Backspace работает. Возвращает длину строки. */
static int vu_read_line(char *buf, int max, int echo) {
    int n = 0;
    int shift = 0;
    vu_tty_detect();
    if (vu_tty_mode == 1) {
        unsigned long saved = (unsigned long)abi_tty_ioctl(0, TTY_IOCTL_GET_FLAGS, 0);
        unsigned long flags = TTY_ICANON | TTY_ONLCR | (echo ? TTY_ECHO : 0);
        if (abi_tty_ioctl(0, TTY_IOCTL_SET_FLAGS, flags) == 0) {
            n = 0;
            for (;;) {
                char c = 0;
                long r = abi_read(0, &c, 1);
                if (r < 0)
                    break;
                if (r == 0)
                    continue;
                if (c == '\n' || c == '\r')
                    break;
                if (c == 0x03) { /* Ctrl+C: отмена ввода без зависания */
                    abi_write(1, "^C\r\n", 4);
                    n = 0;
                    buf[0] = '\0';
                    abi_tty_ioctl(0, TTY_IOCTL_SET_FLAGS, saved);
                    return 0;
                }
                if (n < max - 1)
                    buf[n++] = c;
            }
            buf[n] = '\0';
            abi_tty_ioctl(0, TTY_IOCTL_SET_FLAGS, saved);
            return n;
        }
        /* Если ioctl не удался — откат на legacy-ввод. */
    }
    for (;;) {
        /* Ждём клавишу. Раньше здесь кручился `abi_ticks()` — плотный цикл
         * системных вызовов, который жёг CPU вместо сна; `abi_hlt` отдаёт
         * задачу планировщику до следующего тика. */
        while (!abi_kbhit())
            abi_hlt();
        unsigned int sc = (unsigned int)abi_kbread();
        if (sc & 0x80) {
            if (sc == 0xAA) /* отпускание Shift */
                shift = 0;
            continue;
        }
        if (sc == 0x2A) { /* нажатие Shift */
            shift = 1;
            continue;
        }
        if (sc == 0x1C) { /* Enter */
            if (echo)
                vu_put('\n', ATTR_WHITE);
            buf[n] = '\0';
            return n;
        }
        if (sc == 0x0E) { /* Backspace */
            if (n > 0) {
                n--;
                if (echo) {
                    vu_put('\b', ATTR_WHITE);
                    vu_put(' ', ATTR_WHITE);
                    vu_put('\b', ATTR_WHITE);
                }
            }
            continue;
        }
        if (n >= max - 1)
            continue;
        char c = vu_ascii(sc, shift);
        if (!c)
            continue;
        buf[n++] = c;
        if (echo)
            vu_put(c, ATTR_WHITE);
    }
}

/* Сравнение строк: 0 - равны. */
static int vu_streq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

#endif /* VITAUSER_H */