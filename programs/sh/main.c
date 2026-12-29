/* /bin/sh — пользовательский шелл VitaminOS26 (ring 3).
 *
 * Ядро больше не разбирает и не исполняет команды шелла: оно предоставляет
 * только терминал (SYS_READLINE/CONSOLE_FLUSH) и системные вызовы для
 * файлов, процессов, cwd, init/config и питания. Весь разбор команд,
 * редиректы, история, sudo/su и запуск программ живут здесь.
 *
 * Ввод строки (редактирование, стрелки, история, русская раскладка) отдаёт
 * ядру SYS_READLINE — это часть line discipline терминала. Здесь только
 * печать приглашения и выполнение готовой строки.
 *
 * ВАЖНО: `_start` обязан быть первой функцией в main.c. */

#include "../common/vitauser.h"

#define PATH_MAX 512
#define ARG_MAX 64
#define LINE_MAX 1024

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

#define FT_FILE 1u
#define FT_DIR  2u
#define FT_DEV  3u
#define FT_LINK 4u

struct fs_entry {
    unsigned int type;
    unsigned int size;
    unsigned int name_len;
    unsigned int reserved;
    char name[60];
    char pad[4];
};

struct disk_entry {
    unsigned int index;
    unsigned int mb;
    unsigned int live;
    char name[16];
    char model[40];
};

static int tty_mode = -1;
static int nested_shell;
static unsigned int out_cols = 80;
static unsigned int out_rows = 30;
static unsigned int out_row;
static unsigned int out_col;
static unsigned char out_attr = 0x0F;

static char ls_buf[128 * 80];
static char read_buf[65536];
static char find_buf[65536];
static char sys_buf[8192];
static char disks_buf[32 * 68];
static char hist_buf[1600];
static char line_buf[LINE_MAX];

/* ─── Строки и числа без libc ──────────────────────────────────────────── */

static unsigned int s_len(const char *s) {
    unsigned int n = 0;
    while (s[n])
        n++;
    return n;
}

static int s_eq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int s_starts(const char *s, const char *pre) {
    while (*pre) {
        if (*s++ != *pre++)
            return 0;
    }
    return 1;
}

static void s_copy(char *dst, unsigned int cap, const char *src) {
    unsigned int i = 0;
    if (cap == 0)
        return;
    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static unsigned int s_append(char *dst, unsigned int len, unsigned int cap,
                             const char *src) {
    while (*src && len + 1 < cap)
        dst[len++] = *src++;
    dst[len] = '\0';
    return len;
}

static unsigned int s_append_uint(char *dst, unsigned int len, unsigned int cap,
                                  unsigned long long v) {
    char tmp[24];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < (int)sizeof tmp) {
            tmp[n++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    while (n > 0 && len + 1 < cap)
        dst[len++] = tmp[--n];
    dst[len] = '\0';
    return len;
}

static int parse_uint(const char *s, unsigned int *out) {
    unsigned long long v = 0;
    int any = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (unsigned int)(*s - '0');
        if (v > 0xFFFFFFFFULL)
            return 0;
        any = 1;
        s++;
    }
    while (*s == ' ' || *s == '\t')
        s++;
    if (!any || *s)
        return 0;
    *out = (unsigned int)v;
    return 1;
}

/* ─── Вывод в TTY или VGA-тень ─────────────────────────────────────────── */

static int detect_tty(void) {
    if (tty_mode < 0)
        tty_mode = (abi_write(1, "", 0) < 0) ? 0 : 1;
    return tty_mode;
}

static unsigned int utf8_decode(const unsigned char *s, int *used) {
    unsigned int c = s[0];
    if (c < 0x80) {
        *used = 1;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && s[1]) {
        *used = 2;
        return ((c & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && s[1] && s[2]) {
        *used = 3;
        return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *used = 4;
        return ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
               ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *used = 1;
    return c;
}

static unsigned char to_cp1251(unsigned int c) {
    if (c == 0x0401)
        return 0xA8;
    if (c == 0x0451)
        return 0xB8;
    if (c >= 0x0410 && c <= 0x042F)
        return (unsigned char)(0xC0 + (c - 0x0410));
    if (c >= 0x0430 && c <= 0x044F)
        return (unsigned char)(0xE0 + (c - 0x0430));
    if (c == '\n' || c == '\r' || c == '\t')
        return (unsigned char)c;
    if (c >= 0x20 && c <= 0x7E)
        return (unsigned char)c;
    if (c >= 0xA0 && c <= 0xFF)
        return (unsigned char)c;
    return '?';
}

static void vga_scroll(void) {
    volatile unsigned short *v = (volatile unsigned short *)0xB8000;
    unsigned int total = out_cols * out_rows;
    unsigned int row;
    for (row = 0; row + 1 < out_rows; row++) {
        unsigned int col;
        for (col = 0; col < out_cols; col++)
            v[row * out_cols + col] = v[(row + 1) * out_cols + col];
    }
    for (row = (out_rows - 1) * out_cols; row < total; row++)
        v[row] = (unsigned short)(0x0720);
}

static void sync_cursor(void) {
    if (!detect_tty())
        abi_ioctl(2, ((unsigned long)out_row << 16) | (unsigned long)out_col);
}

static void vga_emit(unsigned char b) {
    volatile unsigned short *v = (volatile unsigned short *)0xB8000;
    if (b == '\r') {
        out_col = 0;
        return;
    }
    if (b == '\n') {
        out_col = 0;
        out_row++;
        if (out_row >= out_rows) {
            vga_scroll();
            out_row = out_rows - 1;
        }
        return;
    }
    if (out_col >= out_cols) {
        out_col = 0;
        out_row++;
        if (out_row >= out_rows) {
            vga_scroll();
            out_row = out_rows - 1;
        }
    }
    if (out_row >= out_rows)
        out_row = out_rows - 1;
    v[(out_row * out_cols + out_col)] =
        (unsigned short)(((unsigned int)out_attr << 8) | b);
    out_col++;
}

static void out_raw(const char *s, unsigned int len) {
    if (detect_tty()) {
        unsigned int done = 0;
        while (done < len) {
            long w = abi_write(1, s + done, len - done);
            if (w <= 0)
                break;
            done += (unsigned int)w;
        }
        return;
    }
    {
        const unsigned char *p = (const unsigned char *)s;
        unsigned int i = 0;
        while (i < len) {
            int used = 1;
            unsigned int cp = utf8_decode(p + i, &used);
            if (cp == '\n' || cp == '\r' || cp == '\t')
                vga_emit((unsigned char)cp);
            else if ((p[i] & 0x80) && used == 1)
                vga_emit(p[i]);
            else
                vga_emit(to_cp1251(cp));
            i += (unsigned int)used;
        }
    }
    sync_cursor();
}

static void out_s(const char *s) { out_raw(s, s_len(s)); }

static void out_c(char c) { out_raw(&c, 1); }

static void out_u(unsigned long long v) {
    char tmp[24];
    int n = 0;
    if (v == 0)
        tmp[n++] = '0';
    while (v > 0 && n < (int)sizeof tmp) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0)
        out_c(tmp[--n]);
}

static void out_spaces(int n) {
    while (n-- > 0)
        out_c(' ');
}

static void out_uint_width(unsigned long long v, int width) {
    char tmp[24];
    int n = 0;
    if (v == 0)
        tmp[n++] = '0';
    while (v > 0 && n < (int)sizeof tmp) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    out_spaces(width - n);
    while (n > 0)
        out_c(tmp[--n]);
}

static void init_console(unsigned int vga_offset) {
    long sz = vita_syscall2(VITA_SYS_IOCTL, 4, 0);
    unsigned int c = sz > 0 ? ((unsigned int)sz & 0xFFFFu) : 0;
    unsigned int r = sz > 0 ? (((unsigned long)sz >> 16) & 0xFFFFu) : 0;
    if (c >= 16 && c <= 1024)
        out_cols = c;
    if (r >= 4 && r <= 512)
        out_rows = r;
    if (detect_tty()) {
        out_row = 0;
        out_col = 0;
        return;
    }
    {
        unsigned long pos = (unsigned long)abi_ioctl(1, 0);
        if (pos != (unsigned long)-1) {
            out_row = (unsigned int)(pos >> 16);
            out_col = (unsigned int)(pos & 0xFFFF);
        } else {
            out_row = vga_offset / (out_cols * 2);
            out_col = (vga_offset % (out_cols * 2)) / 2;
        }
    }
    if (out_row >= out_rows)
        out_row = out_rows - 1;
    if (out_col >= out_cols)
        out_col = out_cols - 1;
}

static void clear_screen(void) {
    if (detect_tty()) {
        abi_write(1, "\x1b[2J\x1b[H", 7);
    } else {
        abi_ioctl(3, 0);
        out_row = 0;
        out_col = 0;
        abi_ioctl(2, 0);
    }
}

static unsigned int cp1251_utf8(unsigned char b, char out[4]) {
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

static int vga_to_ansi(unsigned int vga) {
    static const unsigned char map[16] = {
        30, 34, 32, 36, 31, 35, 33, 37,
        90, 94, 92, 96, 91, 95, 93, 97
    };
    return map[vga & 0x0F];
}

static void print_prompt(void) {
    char buf[1024];
    int n = abi_shell(2, 0, buf, sizeof buf);
    if (n <= 0) {
        n = abi_shell(1, 0, buf, sizeof buf);
        if (n > 0)
            out_raw(buf, (unsigned int)n);
    } else if (detect_tty()) {
        int i;
        int last_attr = -1;
        for (i = 0; i + 1 < n; i += 2) {
            unsigned char ch = (unsigned char)buf[i];
            unsigned char attr = (unsigned char)buf[i + 1];
            if ((int)attr != last_attr) {
                char seq[24];
                int len = 0;
                int fg = vga_to_ansi(attr);
                last_attr = attr;
                seq[len++] = 0x1B;
                seq[len++] = '[';
                seq[len++] = '0';
                seq[len++] = ';';
                if (fg >= 90) {
                    seq[len++] = '9';
                    seq[len++] = (char)('0' + (fg - 90));
                } else {
                    seq[len++] = '3';
                    seq[len++] = (char)('0' + (fg - 30));
                }
                seq[len++] = 'm';
                out_raw(seq, (unsigned int)len);
            }
            if (ch >= 0x80) {
                char u[4];
                unsigned int ul = cp1251_utf8(ch, u);
                out_raw(u, ul);
            } else {
                out_raw((const char *)&ch, 1);
            }
        }
        out_s("\x1b[0m");
    } else {
        unsigned char saved = out_attr;
        int i;
        for (i = 0; i + 1 < n; i += 2) {
            out_attr = (unsigned char)buf[i + 1];
            vga_emit((unsigned char)buf[i]);
        }
        out_attr = saved;
    }
    sync_cursor();
    if (!detect_tty())
        abi_console_flush();
}

/* ─── Процессы и позиция курсора после них ─────────────────────────────── */

static int path_basename_is(const char *path, const char *name) {
    const char *p = path;
    const char *base = path;
    while (*p) {
        if (*p == '/')
            base = p + 1;
        p++;
    }
    return s_eq(base, name);
}

static int launch_and_wait(const char *path, char **argv, int argc) {
    int pid = abi_exec(path, (unsigned int)argc, (const char **)argv);
    if (pid < 0)
        return -1;
    struct { int code, row, col, pad; } st;
    int code = abi_wait_status((unsigned int)pid, &st);
    if (!detect_tty()) {
        if (st.row >= 0) {
            out_row = (unsigned int)st.row;
            out_col = (unsigned int)st.col;
        } else {
            unsigned long pos = (unsigned long)abi_ioctl(1, 0);
            if (pos != (unsigned long)-1) {
                out_row = (unsigned int)(pos >> 16);
                out_col = (unsigned int)(pos & 0xFFFF);
            }
        }
        if (out_row >= out_rows)
            out_row = out_rows - 1;
        if (out_col >= out_cols)
            out_col = out_cols - 1;
        sync_cursor();
    }
    return code;
}

static int run_name(const char *name, char **argv, int argc) {
    char path[PATH_MAX];
    if (name[0] == '/')
        s_copy(path, sizeof path, name);
    else {
        unsigned int n = 0;
        n = s_append(path, n, sizeof path, "/bin/");
        (void)s_append(path, n, sizeof path, name);
    }
    return launch_and_wait(path, argv, argc);
}

/* ─── История ──────────────────────────────────────────────────────────── */

static void record_history(const char *line) {
    unsigned int n = 0;
    if (!line || !*line)
        return;
    hist_buf[0] = '\0';
    n = s_append(hist_buf, n, sizeof hist_buf, "[uid=");
    n = s_append_uint(hist_buf, n, sizeof hist_buf, (unsigned long long)abi_getuid());
    n = s_append(hist_buf, n, sizeof hist_buf, " desk=");
    n = s_append_uint(hist_buf, n, sizeof hist_buf,
                      (unsigned long long)(abi_desk() + 1));
    n = s_append(hist_buf, n, sizeof hist_buf, "] ");
    n = s_append(hist_buf, n, sizeof hist_buf, line);
    n = s_append(hist_buf, n, sizeof hist_buf, "\n");
    (void)abi_vfs_append("/var/log/history.log", hist_buf, n);
}

/* ─── Команды ──────────────────────────────────────────────────────────── */

static int fs_err(const char *cmd, int r, const char *action, const char *path) {
    if (r == -2) {
        out_s(cmd);
        out_s(": permission denied: ");
        out_s(path);
        out_s("\n");
    } else {
        out_s(cmd);
        out_s(": cannot ");
        out_s(action);
        out_s(" '");
        out_s(path);
        out_s("'\n");
    }
    return 0;
}

static int cmd_ls(const char *path) {
    int n = abi_fs(FS_OP_LS, path, ls_buf, (unsigned long)sizeof ls_buf);
    if (n < 0) {
        out_s("No such directory: ");
        out_s(path);
        out_s("\n");
        return 0;
    }
    if (n == 0) {
        out_s("(empty)\n");
        return 1;
    }
    {
        int i;
        for (i = 0; i < n; i++) {
            struct fs_entry *e = (struct fs_entry *)(ls_buf + i * 80);
            const char *kind = "FILE";
            if (e->type == FT_DIR)
                kind = "DIR";
            else if (e->type == FT_DEV)
                kind = "DEV";
            else if (e->type == FT_LINK)
                kind = "LNK";
            out_s(kind);
            out_spaces(8 - (int)s_len(kind));
            out_c(' ');
            out_uint_width(e->size, 6);
            out_s("  ");
            {
                unsigned int j;
                unsigned int lim = e->name_len;
                if (lim > sizeof e->name)
                    lim = sizeof e->name;
                for (j = 0; j < lim && e->name[j]; j++)
                    ;
                out_raw(e->name, j);
            }
            out_c('\n');
        }
    }
    return 1;
}

static int cmd_cat(char **files, int nfiles, const char *in_file,
                   const char *out_path, int append) {
    char *list[ARG_MAX];
    int count = 0;
    int i;
    int ok = 1;
    unsigned int total = 0;
    if (nfiles == 0 && in_file)
        list[count++] = (char *)in_file;
    for (i = 0; i < nfiles && count < ARG_MAX; i++)
        list[count++] = files[i];
    if (count == 0)
        return 1;

    if (out_path) {
        for (i = 0; i < count; i++) {
            int r = abi_vfs_read(list[i], read_buf + total,
                                 (unsigned int)(sizeof read_buf - total));
            if (r < 0) {
                out_s("cat: no such file: ");
                out_s(list[i]);
                out_s("\n");
                ok = 0;
            } else {
                total += (unsigned int)r;
            }
        }
        if (ok) {
            int r = append ? abi_vfs_append(out_path, read_buf, total)
                           : abi_vfs_write(out_path, read_buf, total);
            if (r < 0) {
                if (r == -2) {
                    out_s("cat: permission denied: ");
                    out_s(out_path);
                    out_s("\n");
                } else {
                    out_s("cat: cannot write to '");
                    out_s(out_path);
                    out_s("'\n");
                }
                ok = 0;
            }
        }
        return ok;
    }
    for (i = 0; i < count; i++) {
        int r = abi_vfs_read(list[i], read_buf, (unsigned int)sizeof read_buf);
        if (r < 0) {
            out_s("File not found: ");
            out_s(list[i]);
            out_s("\n");
            ok = 0;
        } else {
            out_raw(read_buf, (unsigned int)r);
        }
    }
    return ok;
}

static int cmd_echo(char **args, int nargs, const char *out_path, int append) {
    char buf[4096];
    unsigned int n = 0;
    int i;
    buf[0] = '\0';
    for (i = 0; i < nargs; i++) {
        if (i > 0)
            n = s_append(buf, n, sizeof buf, " ");
        n = s_append(buf, n, sizeof buf, args[i]);
    }
    n = s_append(buf, n, sizeof buf, "\n");
    if (out_path) {
        int r = append ? abi_vfs_append(out_path, buf, n)
                       : abi_vfs_write(out_path, buf, n);
        if (r < 0) {
            if (r == -2) {
                out_s("echo: permission denied: ");
                out_s(out_path);
                out_s("\n");
            } else {
                out_s("echo: cannot write to '");
                out_s(out_path);
                out_s("'\n");
            }
            return 0;
        }
        return 1;
    }
    out_raw(buf, n);
    return 1;
}

static int cmd_find(const char *name) {
    int n = abi_fs(FS_OP_FIND, name, find_buf, (unsigned long)sizeof find_buf);
    if (n <= 0) {
        out_s("find: no such file: ");
        out_s(name);
        out_s("\n");
        return 0;
    }
    out_raw(find_buf, (unsigned int)n);
    return 1;
}

static int cmd_path_op(unsigned long op, const char *cmd, const char *action,
                       const char *path) {
    int r = abi_fs(op, path, 0, 0);
    if (r < 0)
        return fs_err(cmd, r, action, path);
    return 1;
}

static int cmd_ps(void) {
    struct vu_proc procs[32];
    int n = abi_proc_list(procs, 32);
    int i;
    if (n < 0)
        return 0;
    out_s("  PID  NAME                STATE       TICKS\n");
    for (i = 0; i < n; i++) {
        const char *state = "ready";
        if (procs[i].flags & VU_PROC_SUSPENDED)
            state = "paused";
        else if (procs[i].state == 1)
            state = "running";
        else if (procs[i].state == 2)
            state = "blocked";
        else if (procs[i].state == 3)
            state = "finished";
        out_uint_width(procs[i].pid, 5);
        out_s("  ");
        {
            int len = 0;
            char name[41];
            while (len < 40 && procs[i].name[len]) {
                name[len] = procs[i].name[len];
                len++;
            }
            name[len] = '\0';
            out_s(name);
            out_spaces(20 - len);
        }
        out_s("  ");
        out_s(state);
        out_spaces(10 - (int)s_len(state));
        out_s("  ");
        out_u(procs[i].ticks);
        out_s("\n");
    }
    return 1;
}

static int cmd_kill(const char *arg) {
    unsigned int pid;
    if (!parse_uint(arg, &pid) || pid == 0) {
        out_s("kill: bad pid: ");
        out_s(arg);
        out_s("\n");
        return 0;
    }
    if (abi_kill(pid) == 0) {
        out_s("Killed task ");
        out_u(pid);
        out_s("\n");
        return 1;
    }
    out_s("kill: no such task: ");
    out_u(pid);
    out_s("\n");
    return 0;
}

static int cmd_history(void) {
    int n = abi_vfs_read("/var/log/history.log", read_buf,
                         (unsigned int)sizeof read_buf);
    int row = 1;
    int start = 0;
    int i;
    if (n <= 0)
        return 1;
    for (i = 0; i < n; i++) {
        if (read_buf[i] == '\n') {
            out_uint_width((unsigned long long)row, 3);
            out_s("  ");
            out_raw(read_buf + start, (unsigned int)(i - start));
            out_s("\n");
            row++;
            start = i + 1;
        }
    }
    return 1;
}

static void join_args(char *buf, unsigned int cap, char **args, int nargs) {
    unsigned int n = 0;
    int i;
    buf[0] = '\0';
    for (i = 0; i < nargs; i++) {
        if (i > 0)
            n = s_append(buf, n, cap, " ");
        n = s_append(buf, n, cap, args[i]);
    }
}

static int cmd_init(char **args, int nargs) {
    char req[512];
    int n;
    join_args(req, sizeof req, args, nargs);
    n = abi_init(req, sys_buf, (unsigned int)(sizeof sys_buf - 1));
    if (n < 0) {
        out_s("init: command failed\n");
        return 0;
    }
    sys_buf[n] = '\0';
    out_raw(sys_buf, (unsigned int)n);
    return 1;
}

static int cmd_config(char **args, int nargs) {
    char req[512];
    int n;
    join_args(req, sizeof req, args, nargs);
    n = abi_config(req, sys_buf, (unsigned int)(sizeof sys_buf - 1));
    if (n < 0) {
        out_s("config: command failed\n");
        return 0;
    }
    sys_buf[n] = '\0';
    out_raw(sys_buf, (unsigned int)n);
    return 1;
}

static int cmd_disks(void) {
    int n = abi_disk_list(disks_buf, 32);
    int i;
    if (n < 0) {
        out_s("disks: cannot list\n");
        return 0;
    }
    if (n == 0) {
        out_s("no block devices\n");
        return 1;
    }
    for (i = 0; i < n; i++) {
        struct disk_entry *d = (struct disk_entry *)(disks_buf + i * 68);
        char name[17];
        int j = 0;
        while (j < 16 && d->name[j]) {
            name[j] = d->name[j];
            j++;
        }
        name[j] = '\0';
        if (d->live)
            out_s("* ");
        else
            out_s("  ");
        out_s(name);
        out_s(": ");
        out_u(d->mb);
        out_s(" MiB\n");
    }
    return 1;
}

static int cmd_sudo(const char *inner_raw) {
    char *av[5];
    const char *p = inner_raw;
    int code;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p) {
        out_s("usage: sudo <command> [arguments...]\n");
        return 0;
    }
    av[0] = (char *)"sudouser";
    av[4] = 0;
    if (s_eq(p, "-v")) {
        av[1] = (char *)"-v";
        av[2] = 0;
        code = launch_and_wait("/bin/sudouser", av, 2);
        if (code < 0) {
            out_s("sudo: cannot run /bin/sudouser\n");
            return 0;
        }
        return code == 0;
    }
    av[1] = (char *)"/bin/sh";
    av[2] = (char *)"-c";
    av[3] = (char *)p;
    code = launch_and_wait("/bin/sudouser", av, 4);
    if (code < 0) {
        out_s("sudo: cannot run /bin/sudouser\n");
        return 0;
    }
    return code == 0;
}

static int cmd_su(char **args, int nargs) {
    const char *target = nargs > 1 ? args[1] : "root";
    unsigned int uid = (unsigned int)abi_getuid();
    char *av[3];
    int code;
    if (s_eq(target, "root")) {
        if (uid != 0) {
            out_s("su: permission denied (use 'sudo su')\n");
            return 0;
        }
    } else {
        char name[64];
        if (abi_whoami(name, sizeof name) > 0 && s_eq(name, target)) {
            /* вход в себя же не требует смены uid */
        } else if (uid != 0) {
            out_s("su: password authentication is unavailable from the shell; use sudo for root\n");
            return 0;
        } else {
            out_s("su: switching users is unavailable from this shell\n");
            return 0;
        }
    }
    av[0] = (char *)"/bin/sh";
    av[1] = (char *)"-nested";
    av[2] = 0;
    code = launch_and_wait("/bin/sh", av, 2);
    return code >= 0;
}

static int execute_segment(char *seg);
static int execute_line(char *line);

static int execute_segment(char *seg) {
    char *tok[ARG_MAX];
    char *args[ARG_MAX];
    int nt = 0;
    int na = 0;
    const char *in_file = 0;
    const char *out_file = 0;
    int out_append = 0;
    char *p = seg;
    int i = 0;
    int n = 0;

    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p)
        return 1;

    if (s_starts(p, "sudo") && (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')) {
        return cmd_sudo(p + 4);
    }

    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        if (nt >= ARG_MAX)
            break;
        tok[nt++] = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        if (*p)
            *p++ = '\0';
    }
    if (nt == 0)
        return 1;

    if (s_eq(tok[0], "adduser") || s_eq(tok[0], "removeuser")) {
        char *a[ARG_MAX + 1];
        a[0] = (char *)"sudouser";
        for (i = 0; i < nt && i < ARG_MAX; i++)
            a[i + 1] = tok[i];
        n = nt + 1;
        int code = launch_and_wait("/bin/sudouser", a, n);
        return code >= 0;
    }

    for (i = 0; i < nt; i++) {
        if (s_eq(tok[i], ">") || s_eq(tok[i], ">>")) {
            out_append = s_eq(tok[i], ">>");
            if (i + 1 < nt) {
                out_file = tok[i + 1];
                i++;
            }
        } else if (s_eq(tok[i], "<")) {
            if (i + 1 < nt) {
                in_file = tok[i + 1];
                i++;
            }
        } else if (na < ARG_MAX) {
            args[na++] = tok[i];
        }
    }
    if (na == 0)
        return 1;

    const char *cmd = args[0];
    if (s_eq(cmd, "clear")) {
        clear_screen();
        return 1;
    }
    if (s_eq(cmd, "version")) {
        out_s("VitaminOS26 v0.1.0\n");
        return 1;
    }
    if (s_eq(cmd, "ls")) {
        if (na >= 2)
            return cmd_ls(args[1]);
        {
            char cwd[PATH_MAX];
            if (abi_cwd(0, cwd, sizeof cwd) < 0)
                cwd[0] = '\0';
            return cmd_ls(cwd);
        }
    }
    if (s_eq(cmd, "pwd")) {
        char cwd[PATH_MAX];
        int r = abi_cwd(0, cwd, sizeof cwd);
        if (r >= 0) {
            out_s(cwd);
            out_s("\n");
            return 1;
        }
        return 0;
    }
    if (s_eq(cmd, "cd")) {
        if (na < 2) {
            out_s("cd: missing argument\n");
            return 0;
        }
        if (abi_cwd(1, args[1], 0) != 0) {
            out_s("cd: no such file or directory: ");
            out_s(args[1]);
            out_s("\n");
            return 0;
        }
        return 1;
    }
    if (s_eq(cmd, "mkdir")) {
        for (i = 1; i < na; i++) {
            if (!cmd_path_op(FS_OP_MKDIR, "mkdir", "create directory", args[i]))
                return 0;
        }
        return 1;
    }
    if (s_eq(cmd, "rmdir")) {
        for (i = 1; i < na; i++)
            if (!cmd_path_op(FS_OP_RMDIR, "rmdir", "remove directory", args[i]))
                return 0;
        return 1;
    }
    if (s_eq(cmd, "touch")) {
        for (i = 1; i < na; i++)
            if (!cmd_path_op(FS_OP_TOUCH, "touch", "touch", args[i]))
                return 0;
        return 1;
    }
    if (s_eq(cmd, "rm")) {
        for (i = 1; i < na; i++)
            if (!cmd_path_op(FS_OP_RM, "rm", "remove", args[i]))
                return 0;
        return 1;
    }
    if (s_eq(cmd, "echo"))
        return cmd_echo(args + 1, na - 1, out_file, out_append);
    if (s_eq(cmd, "cat"))
        return cmd_cat(args + 1, na - 1, in_file, out_file, out_append);
    if (s_eq(cmd, "find")) {
        if (na < 2) {
            out_s("find: missing pattern\n");
            return 0;
        }
        return cmd_find(args[1]);
    }
    if (s_eq(cmd, "cp")) {
        if (na < 3) {
            out_s("usage: cp <src> <dst>\n");
            return 0;
        }
        int r = abi_fs(FS_OP_COPY, args[1], args[2], 0);
        if (r < 0) {
            if (r == -2) {
                out_s("cp: permission denied: ");
                out_s(args[1]);
                out_s("\n");
            } else {
                out_s("cp: cannot copy '");
                out_s(args[1]);
                out_s("' to '");
                out_s(args[2]);
                out_s("'\n");
            }
            return 0;
        }
        return 1;
    }
    if (s_eq(cmd, "mv")) {
        if (na < 3) {
            out_s("usage: mv <src> <dst>\n");
            return 0;
        }
        int r = abi_fs(FS_OP_MOVE, args[1], args[2], 0);
        if (r < 0) {
            if (r == -2) {
                out_s("mv: permission denied: ");
                out_s(args[1]);
                out_s("\n");
            } else {
                out_s("mv: cannot move '");
                out_s(args[1]);
                out_s("' to '");
                out_s(args[2]);
                out_s("'\n");
            }
            return 0;
        }
        return 1;
    }
    if (s_eq(cmd, "ln") && na >= 4 && s_eq(args[1], "-s")) {
        int r = abi_fs(FS_OP_SYMLINK, args[2], args[3], 0);
        if (r < 0)
            return fs_err("ln", r, "create symlink", args[3]);
        return 1;
    }
    if (s_eq(cmd, "history"))
        return cmd_history();
    if (s_eq(cmd, "ps"))
        return cmd_ps();
    if (s_eq(cmd, "kill")) {
        if (na < 2) {
            out_s("usage: kill <pid>\n");
            return 0;
        }
        return cmd_kill(args[1]);
    }
    if (s_eq(cmd, "whoami")) {
        char name[64];
        int r = abi_whoami(name, sizeof name);
        if (r < 0)
            return 0;
        out_s(name);
        out_s("\n");
        return 1;
    }
    if (s_eq(cmd, "id")) {
        char name[64];
        if (abi_whoami(name, sizeof name) < 0)
            name[0] = '\0';
        out_s("uid=");
        out_u((unsigned long long)abi_getuid());
        out_s(" (");
        out_s(name);
        out_s(")\n");
        return 1;
    }
    if (s_eq(cmd, "chown") && na >= 3) {
        unsigned int uid;
        if (!parse_uint(args[2], &uid)) {
            out_s("chown: uid must be a number\n");
            return 0;
        }
        int r = abi_fs(FS_OP_CHOWN, args[1], (const void *)(unsigned long)uid, 0);
        if (r < 0)
            return fs_err("chown", r, "change owner of", args[1]);
        return 1;
    }
    if (s_eq(cmd, "chmod") && na >= 3) {
        unsigned int mode = 0;
        const char *m = args[2];
        if (!*m) {
            out_s("chmod: mode must be octal, e.g. 755\n");
            return 0;
        }
        while (*m) {
            if (*m < '0' || *m > '7') {
                out_s("chmod: mode must be octal, e.g. 755\n");
                return 0;
            }
            mode = mode * 8 + (unsigned int)(*m - '0');
            m++;
        }
        int r = abi_fs(FS_OP_CHMOD, args[1], (const void *)(unsigned long)mode, 0);
        if (r < 0)
            return fs_err("chmod", r, "change mode of", args[1]);
        return 1;
    }
    if (s_eq(cmd, "chroot") && na >= 2) {
        if (abi_cwd(2, args[1], 0) == 0) {
            out_s("chroot: new root is ");
            out_s(args[1]);
            out_s("\n");
            return 1;
        }
        out_s("chroot: not a directory\n");
        return 0;
    }
    if (s_eq(cmd, "init"))
        return cmd_init(args + 1, na - 1);
    if (s_eq(cmd, "config"))
        return cmd_config(args + 1, na - 1);
    if (s_eq(cmd, "disks"))
        return cmd_disks();
    if (s_eq(cmd, "ping")) {
        if (na < 2) {
            out_s("usage: ping <host>\n");
            return 0;
        }
        int r = abi_ping(args[1], sys_buf, (unsigned int)(sizeof sys_buf - 1));
        if (r < 0)
            return 0;
        sys_buf[r] = '\0';
        out_raw(sys_buf, (unsigned int)r);
        return 1;
    }
    if (s_eq(cmd, "ioctl")) {
        if (na >= 2 && s_eq(args[1], "cursor")) {
            unsigned long pos = (unsigned long)abi_ioctl(1, 0);
            out_s("cursor: row=");
            out_u(pos >> 16);
            out_s(" col=");
            out_u(pos & 0xFFFF);
            out_s("\n");
            return 1;
        }
        if (na >= 2 && s_eq(args[1], "clear")) {
            clear_screen();
            return 1;
        }
        if (na >= 4 && s_eq(args[1], "goto")) {
            unsigned int r, c;
            if (parse_uint(args[2], &r) && parse_uint(args[3], &c)) {
                abi_ioctl(2, ((unsigned long)r << 16) | c);
                return 1;
            }
        }
        if (na >= 2 && s_eq(args[1], "size")) {
            out_s("screen: ");
            out_u(out_cols);
            out_s("x");
            out_u(out_rows);
            out_s("\n");
            return 1;
        }
        out_s("ioctl: unknown op\n");
        return 0;
    }
    if (s_eq(cmd, "shutdown") || s_eq(cmd, "poweroff")) {
        abi_power(POWER_OP_SHUTDOWN);
        return 1;
    }
    if (s_eq(cmd, "reboot")) {
        abi_power(POWER_OP_REBOOT);
        return 1;
    }
    if (s_eq(cmd, "install")) {
        if (abi_getuid() != 0) {
            out_s("install: permission denied (use sudo install)\n");
            return 0;
        }
        char *a[2];
        a[0] = (char *)"installer";
        a[1] = 0;
        if (launch_and_wait("/bin/installer", a, 1) < 0) {
            out_s("install: /bin/installer not found\n");
            return 0;
        }
        return 1;
    }
    if (s_eq(cmd, "bg")) {
        if (na < 2) {
            out_s("usage: bg <program> [args...]\n");
            return 0;
        }
        int pid = abi_bg(args[1], (unsigned int)(na >= 2 ? na - 2 : 0),
                         (const char **)(args + 2));
        if (pid < 0) {
            out_s("bg: unknown program: ");
            out_s(args[1]);
            out_s("\n");
            return 0;
        }
        out_s("Started background task ");
        out_s(args[1]);
        out_s(" (pid ");
        out_u((unsigned long long)pid);
        out_s(")\n");
        return 1;
    }
    if (s_eq(cmd, "sudo")) {
        /* сюда почти не попадаем: sudo разбирается до токенизации */
        return 0;
    }
    if (s_eq(cmd, "su"))
        return cmd_su(args, na);
    if (s_eq(cmd, "exit")) {
        if (nested_shell || detect_tty())
            return -2;
        out_s("exit: this is the system shell; use shutdown or reboot\n");
        return 1;
    }
    if (s_eq(cmd, "run")) {
        if (na < 2) {
            out_s("run: file not found\n");
            return 0;
        }
        int code = run_name(args[1], args + 1, na - 1);
        if (code < 0) {
            out_s("run: file not found\n");
            return 0;
        }
        return 1;
    }
    {
        int code = run_name(cmd, args, na);
        if (code < 0) {
            out_s("Unknown command: ");
            out_s(cmd);
            out_s("\nType 'help' for available commands.\n");
            return 0;
        }
        return 1;
    }
}

static int execute_line(char *line) {
    char *p = line;
    while (*p) {
        char *start;
        char *q;
        char saved;
        int len;
        int rc;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        start = p;
        q = p;
        while (*q) {
            if (q[0] == '&' && q[1] == '&' &&
                (q == start || q[-1] == ' ' || q[-1] == '\t') &&
                (q[2] == '\0' || q[2] == ' ' || q[2] == '\t'))
                break;
            q++;
        }
        saved = *q;
        *q = '\0';
        len = (int)s_len(start);
        while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t'))
            start[--len] = '\0';
        rc = len > 0 ? execute_segment(start) : 1;
        if (rc == -2)
            return -2;
        if (rc == 0)
            return 0;
        if (saved == '\0')
            break;
        p = q + 2;
    }
    return 1;
}

static void finish_shell(int code) {
    if (!detect_tty())
        sync_cursor();
    *(volatile int *)EXIT_CODE_P = code;
    *(volatile int *)EXIT_ROW_P = detect_tty() ? -1 : (int)out_row;
    *(volatile int *)EXIT_COL_P = detect_tty() ? 0 : (int)out_col;
}

static void trim_copy(char *dst, unsigned int cap, const char *src) {
    unsigned int n;
    while (*src == ' ' || *src == '\t')
        src++;
    s_copy(dst, cap, src);
    n = s_len(dst);
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t' ||
                     dst[n - 1] == '\r' || dst[n - 1] == '\n'))
        dst[--n] = '\0';
}

/* ─── Точка входа (обязана быть первой функцией) ───────────────────────── */

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    int command_mode = 0;
    const char *command = 0;
    nested_shell = 0;
    init_console(vga_offset);

    if (argc > 2 && argv[1] && s_eq(argv[1], "-c")) {
        command_mode = 1;
        command = argv[2];
    } else if (argc > 1 && argv[1] && s_eq(argv[1], "-nested")) {
        nested_shell = 1;
    }

    if (command_mode) {
        char buf[LINE_MAX];
        int rc;
        s_copy(buf, sizeof buf, command ? command : "");
        rc = execute_line(buf);
        (void)abi_sync();
        if (!detect_tty())
            abi_console_flush();
        finish_shell(rc == 0 ? 1 : 0);
        return;
    }

    for (;;) {
        char buf[LINE_MAX];
        char trimmed[LINE_MAX];
        int n;
        int rc;
        if (!detect_tty())
            abi_console_flush();
        print_prompt();
        n = abi_readline(buf, sizeof buf);
        if (!detect_tty()) {
            unsigned long pos = (unsigned long)abi_ioctl(1, 0);
            if (pos != (unsigned long)-1) {
                out_row = (unsigned int)(pos >> 16);
                out_col = (unsigned int)(pos & 0xFFFF);
                if (out_row >= out_rows)
                    out_row = out_rows - 1;
                if (out_col >= out_cols)
                    out_col = out_cols - 1;
            }
            abi_console_flush();
        }
        if (n < 0)
            break;
        if (n == 0)
            continue;
        trim_copy(trimmed, sizeof trimmed, buf);
        if (!trimmed[0])
            continue;
        record_history(trimmed);
        if (s_eq(trimmed, "exit")) {
            if (nested_shell || detect_tty())
                break;
            out_s("exit: this is the system shell; use shutdown or reboot\n");
            continue;
        }
        s_copy(line_buf, sizeof line_buf, trimmed);
        rc = execute_line(line_buf);
        if (rc == -2)
            break;
        if (abi_sync() < 0) {
            out_s("filesystem sync failed - data may be lost\n");
        }
        if (!detect_tty())
            abi_console_flush();
    }
    finish_shell(0);
}

/* GCC при -O2 может сослаться на memset/memcpy даже во freestanding-коде. */
void *memset(void *dst, int c, unsigned long n) {
    unsigned char *p = (unsigned char *)dst;
    while (n--)
        *p++ = (unsigned char)c;
    return dst;
}

void *memcpy(void *dst, const void *src, unsigned long n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, unsigned long n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        while (n--)
            *d++ = *s++;
    } else if (d > s) {
        d += n;
        s += n;
        while (n--)
            *--d = *--s;
    }
    return dst;
}
