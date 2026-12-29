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
 * Точка входа ELF-образа — `_vstart` из crt0.S: она строит аргументы из
 * стандартного SysV-стека, вызывает `_start(argc, argv, vga_offset)` и затем
 * завершает задачу syscall-ом exit(code, row, col). */

#ifndef VITAUSER_H
#define VITAUSER_H

#include "tty.h"

#include "syscall.h"
#include "exit.h"

#define POWER_OP_SHUTDOWN 0
#define POWER_OP_REBOOT   1

/* Флаги open()/seek(). */
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_CREAT  0x40
#define O_TRUNC  0x200
#define O_APPEND 0x400
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* Файловый ABI (SYS_FS, src/syscall.rs): единый вызов для операций над
 * каталогами; данные файлов читаются/пишутся через дескрипторы open/read/write. */
#define FS_OP_LS       1
#define FS_OP_MKDIR    2
#define FS_OP_RMDIR    3
#define FS_OP_TOUCH    4
#define FS_OP_RM       5
#define FS_OP_COPY     6
#define FS_OP_MOVE     7
#define FS_OP_FIND     8
#define FS_OP_SYMLINK  9
#define FS_OP_CHMOD    10
#define FS_OP_CHOWN    11

typedef unsigned long long (*fn_ticks)(void);

/* Тиков PIT в секунду: таймер ядра настроен на 1000 Гц (тик = 1 мс),
 * см. scheduler::TICKS_PER_SEC в src/scheduler.rs. Все паузы и таймауты
 * считаются отсюда: abi_sleep(abi_ticks() + N) — это N миллисекунд. */
#define TICKS_PER_SEC 1000ULL

static inline unsigned long long abi_ticks(void)
{
    return (unsigned long long)vita_syscall0(VITA_SYS_TICKS);
}
static inline void abi_hlt(void)
{
    (void)vita_syscall0(VITA_SYS_HLT);
}
static inline int abi_sleep(unsigned long long target)
{
    return (int)vita_syscall1(VITA_SYS_SLEEP, (long)target);
}
static inline int abi_kbhit(void)
{
    return (int)vita_syscall0(VITA_SYS_KBHIT);
}
static inline int abi_kbread(void)
{
    return (int)vita_syscall0(VITA_SYS_KBREAD);
}
static inline int abi_ioctl(int cmd, unsigned long arg)
{
    return (int)vita_syscall2(VITA_SYS_IOCTL, cmd, (long)arg);
}
static inline int abi_auth(const char *p)
{
    return (int)vita_syscall1(VITA_SYS_AUTH, (long)p);
}
static inline int abi_getuid(void)
{
    return (int)vita_syscall0(VITA_SYS_GETUID);
}
static inline int abi_whoami(char *b, unsigned int m)
{
    return (int)vita_syscall2(VITA_SYS_WHOAMI, (long)b, (long)m);
}
static inline int abi_useradd(const char *n, const char *p)
{
    return (int)vita_syscall2(VITA_SYS_USERADD, (long)n, (long)p);
}
static inline int abi_userdel(const char *n)
{
    return (int)vita_syscall1(VITA_SYS_USERDEL, (long)n);
}
static inline int abi_exec(const char *p, unsigned int c, const char **a)
{
    return (int)vita_syscall3(VITA_SYS_EXEC, (long)p, (long)c, (long)a);
}
static inline int abi_wait_status(unsigned int pid, void *st)
{
    return (int)vita_syscall2(VITA_SYS_WAIT, (long)pid, (long)st);
}
static inline int abi_wait(unsigned int pid)
{
    return (int)vita_syscall1(VITA_SYS_WAIT, (long)pid);
}
static inline int abi_disk_list(void *b, unsigned int m)
{
    return (int)vita_syscall2(VITA_SYS_DISK_LIST, (long)b, (long)m);
}
static inline int abi_bin_list(char *b, unsigned int m)
{
    return (int)vita_syscall2(VITA_SYS_BIN_LIST, (long)b, (long)m);
}
static inline int abi_install(unsigned int i, const char *d, const char *n,
                              const char *p)
{
    return (int)vita_syscall4(VITA_SYS_INSTALL, (long)i, (long)d, (long)n, (long)p);
}
static inline void abi_reboot(void)
{
    (void)vita_syscall0(VITA_SYS_REBOOT);
}
static inline int abi_login(const char *u, const char *p)
{
    return (int)vita_syscall2(VITA_SYS_LOGIN, (long)u, (long)p);
}
static inline int abi_proc_list(void *b, unsigned int m)
{
    return (int)vita_syscall2(VITA_SYS_PROC_LIST, (long)b, (long)m);
}
static inline int abi_kill(unsigned int p)
{
    return (int)vita_syscall1(VITA_SYS_KILL, (long)p);
}
static inline int abi_sysinfo(void *b, unsigned int m)
{
    return (int)vita_syscall2(VITA_SYS_SYSINFO, (long)b, (long)m);
}
static inline int abi_shell(unsigned int op, const char *cmd, char *buf,
                            unsigned int max)
{
    return (int)vita_syscall4(VITA_SYS_SHELL, (long)op, (long)cmd, (long)buf, (long)max);
}
static inline int abi_reap(unsigned int p)
{
    return (int)vita_syscall1(VITA_SYS_REAP, (long)p);
}
static inline int abi_fs(int op, const void *a, const void *b, unsigned long c)
{
    return (int)vita_syscall4(VITA_SYS_FS, op, (long)a, (long)b, (long)c);
}
static inline int abi_power(int op)
{
    return (int)vita_syscall1(VITA_SYS_POWER, op);
}
static inline long abi_open(const char *p, int f)
{
    return vita_syscall2(VITA_SYS_OPEN, (long)p, f);
}
static inline long abi_close(int fd)
{
    return vita_syscall1(VITA_SYS_CLOSE, fd);
}
static inline long abi_seek(int fd, long off, int wh)
{
    return vita_syscall3(VITA_SYS_SEEK, fd, off, wh);
}
static inline int abi_stat(const char *p, void *b)
{
    return (int)vita_syscall2(VITA_SYS_STAT, (long)p, (long)b);
}
static inline void *abi_mmap(unsigned long pages)
{
    long r = vita_syscall1(VITA_SYS_MMAP, (long)pages);
    return (void *)r;
}
static inline int abi_munmap(void *addr, unsigned long pages)
{
    return (int)vita_syscall2(VITA_SYS_MUNMAP, (long)addr, (long)pages);
}
static inline int abi_audio_info(void *b)
{
    return (int)vita_syscall1(VITA_SYS_AUDIO_INFO, (long)b);
}
static inline long abi_audio_write(const void *b, unsigned long l)
{
    return vita_syscall2(VITA_SYS_AUDIO_WRITE, (long)b, (long)l);
}
static inline int abi_audio_stream_open(void)
{
    return (int)vita_syscall0(VITA_SYS_AUDIO_STREAM_OPEN);
}
static inline long abi_audio_stream_write(const void *b, unsigned long l)
{
    return vita_syscall2(VITA_SYS_AUDIO_STREAM_WRITE, (long)b, (long)l);
}
static inline long abi_audio_stream_read(int id, void *b, unsigned long l)
{
    return vita_syscall3(VITA_SYS_AUDIO_STREAM_READ, id, (long)b, (long)l);
}
static inline int abi_audio_stream_close(void)
{
    return (int)vita_syscall0(VITA_SYS_AUDIO_STREAM_CLOSE);
}
static inline int abi_audio_tone(unsigned int f)
{
    return (int)vita_syscall1(VITA_SYS_AUDIO_TONE, (long)f);
}
static inline int abi_readline(char *b, unsigned int m)
{
    return (int)vita_syscall2(VITA_SYS_READLINE, (long)b, (long)m);
}
static inline int abi_console_flush(void)
{
    return (int)vita_syscall0(VITA_SYS_CONSOLE_FLUSH);
}
static inline int abi_cwd(int op, char *p, unsigned int m)
{
    return (int)vita_syscall3(VITA_SYS_CWD, op, (long)p, (long)m);
}
static inline int abi_sync(void)
{
    return (int)vita_syscall0(VITA_SYS_SYNC);
}
static inline int abi_bg(const char *p, unsigned int c, const char **a)
{
    return (int)vita_syscall3(VITA_SYS_BG, (long)p, (long)c, (long)a);
}
static inline int abi_init(const char *cmd, char *b, unsigned int m)
{
    return (int)vita_syscall3(VITA_SYS_INIT, (long)cmd, (long)b, (long)m);
}
static inline int abi_config(const char *cmd, char *b, unsigned int m)
{
    return (int)vita_syscall3(VITA_SYS_CONFIG, (long)cmd, (long)b, (long)m);
}
static inline int abi_desk(void)
{
    return (int)vita_syscall0(VITA_SYS_DESK);
}
static inline int abi_ping(const char *a, char *b, unsigned int m)
{
    return (int)vita_syscall3(VITA_SYS_PING, (long)a, (long)b, (long)m);
}
static inline int abi_platform(void *buf, unsigned int max)
{
    return (int)vita_syscall2(VITA_SYS_PLATFORM, (long)buf, (long)max);
}

/* Файловые helpers поверх дескрипторов: старые вызовы по пути теперь
 * открывают файл, читают/пишут через fd и закрывают его. */
static inline int abi_vfs_read(const char *path, void *buf, unsigned int max)
{
    long fd = abi_open(path, O_RDONLY);
    if (fd < 0)
        return (int)fd;
    long n = 0;
    if (max > 0)
        n = abi_read((int)fd, buf, max);
    abi_close((int)fd);
    return (int)n;
}

static inline int abi_vfs_write(const char *path, const void *data, unsigned int len)
{
    long fd = abi_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return (int)fd;
    const char *p = (const char *)data;
    unsigned int off = 0;
    while (off < len) {
        long w = abi_write((int)fd, p + off, len - off);
        if (w <= 0) {
            abi_close((int)fd);
            return -1;
        }
        off += (unsigned int)w;
    }
    abi_close((int)fd);
    return 0;
}


static inline int abi_vfs_read_at(const char *path, unsigned long long off,
                                  void *buf, unsigned int max)
{
    long fd = abi_open(path, O_RDONLY);
    if (fd < 0)
        return (int)fd;
    if (abi_seek((int)fd, (long)off, SEEK_SET) < 0) {
        abi_close((int)fd);
        return -1;
    }
    long n = abi_read((int)fd, buf, max);
    abi_close((int)fd);
    return (int)n;
}
static inline int abi_vfs_append(const char *path, const void *data, unsigned int len)
{
    long fd = abi_open(path, O_WRONLY | O_CREAT | O_APPEND);
    if (fd < 0)
        return (int)fd;
    const char *p = (const char *)data;
    unsigned int off = 0;
    while (off < len) {
        long w = abi_write((int)fd, p + off, len - off);
        if (w <= 0) {
            abi_close((int)fd);
            return -1;
        }
        off += (unsigned int)w;
    }
    abi_close((int)fd);
    return 0;
}

/* Звуковой бэкенд (src/audio.rs): 0 нет, 1 AC'97, 2 PC speaker. */
#define AUDIO_BACKEND_NONE  0u
#define AUDIO_BACKEND_AC97  1u
#define AUDIO_BACKEND_PCSPK 2u
#define AUDIO_FORMAT_S16LE  1u
#define AUDIO_RATE          48000u
#define AUDIO_CHANNELS      2u

struct vu_audio_info {
    unsigned int backend;
    unsigned int rate;
    unsigned int channels;
    unsigned int format;
    unsigned int ring_bytes;
    unsigned int reserved[3];
};

/* struct vu_stat (32 байта, SYS_STAT). */
struct vu_stat {
    unsigned int type;   /* 1..4: file, dir, chardev, symlink */
    unsigned int size;
    unsigned int perms;
    unsigned int uid;
    unsigned long long mtime;
    unsigned long long reserved;
};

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

#define VU_MAX_CPUS 8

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
    unsigned int cpu_total;        /* 64 */
    unsigned int cpu_online;       /* 68 */
    unsigned int cpu_slots;        /* 72 */
    unsigned int cpu_pad;          /* 76 */
    unsigned long long cpu_ticks[VU_MAX_CPUS]; /* 80 */
    unsigned long long cpu_busy[VU_MAX_CPUS];  /* 144 */
};

/* ─── Вывод в VGA ────────────────────────────────────────────────────────
 *
 * Программа пишет в свой кусок текстового экрана начиная с vga_offset,
 * который ядро передаёт в rdx. В конце обязательно сообщаем шеллу, где
 * остановились (EXIT_ROW/EXIT_COL), иначе промпт нарисуется поверх вывода.
 *
 * Размер сетки не 80x30: композитор выбирает его под разрешение монитора
 * (см. fit_grid в src/fb.rs) и отдаёт через ioctl(4). Читаем один раз при
 * старте, иначе перенос строки и выход за нижнюю границу считались бы по
 * старой сетке. */

static unsigned int vu_row;
static unsigned int vu_col;
static unsigned int vu_cols = 80;
static unsigned int vu_rows = 30;

static void vu_init(unsigned int vga_offset) {
    long sz = vita_syscall2(VITA_SYS_IOCTL, 4, 0);
    if (sz > 0) {
        unsigned int c = (unsigned int)sz & 0xFFFFu;
        unsigned int r = ((unsigned long)sz >> 16) & 0xFFFFu;
        if (c >= 16 && c <= 1024)
            vu_cols = c;
        if (r >= 4 && r <= 512)
            vu_rows = r;
    }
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
        abi_ioctl(2, ((unsigned long)vu_row << 16) | vu_col);
        return;
    }
    if (ch == '\n') {
        if (vu_col != 0)
            vu_row++;
        vu_col = 0;
        if (vu_row >= vu_rows)
            vu_row = vu_rows - 1;
        abi_ioctl(2, ((unsigned long)vu_row << 16) | vu_col);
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
    abi_ioctl(2, ((unsigned long)vu_row << 16) | vu_col);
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

/* Сообщаем шеллу позицию курсора и выходим: crt0 после возврата из _start
 * вызывает syscall exit и передаёт позицию/код возврата ядру. */
#define VU_EXIT()                                                            \
    do {                                                                     \
        vita_exit_row = (int)vu_row;                                         \
        vita_exit_col = (int)vu_col;                                         \
        return;                                                              \
    } while (0)

/* Выход с кодом возврата: crt0 передаст его ядру через syscall exit. */
#define VU_EXIT_CODE(code)                                                  \
    do {                                                                     \
        vita_exit_code = (code);                                             \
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