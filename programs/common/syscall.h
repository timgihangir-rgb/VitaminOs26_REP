/* programs/common/syscall.h — канонический syscall ABI VitaminOS26.
 *
 * Номер вызова — в rax, аргументы — в rdi/rsi/rdx/r10/r8/r9, результат — в rax.
 * Вход в ядро — инструкцией `syscall` (x86-64). Никаких фиксированных адресов
 * трамплинов и общей таблицы указателей в памяти нет: обёртки ниже встраивают
 * `syscall` прямо в код программы. rcx/r11 — как обычно в x86-64 syscall,
 * ядро их не сохраняет.
 */
#ifndef VITA_SYSCALL_H
#define VITA_SYSCALL_H

#define VITA_SYS_TICKS              0
#define VITA_SYS_HLT                1
#define VITA_SYS_EXIT               4
#define VITA_SYS_SLEEP              5
#define VITA_SYS_KBHIT              6
#define VITA_SYS_KBREAD             7
#define VITA_SYS_IOCTL              8
#define VITA_SYS_NET_CONNECT        9
#define VITA_SYS_NET_SEND           10
#define VITA_SYS_NET_RECV           11
#define VITA_SYS_NET_CLOSE          12
#define VITA_SYS_NET_RESOLVE        13
#define VITA_SYS_AUTH               14
#define VITA_SYS_GETUID             15
#define VITA_SYS_WHOAMI             16
#define VITA_SYS_USERADD            17
#define VITA_SYS_USERDEL            18
#define VITA_SYS_EXEC               19
#define VITA_SYS_WAIT               20
#define VITA_SYS_IOPERM             33
#define VITA_SYS_NET_STATE          34
#define VITA_SYS_DISK_LIST          35
#define VITA_SYS_BIN_LIST           36
#define VITA_SYS_INSTALL            37
#define VITA_SYS_REBOOT             38
#define VITA_SYS_LOGIN              39
#define VITA_SYS_PROC_LIST          41
#define VITA_SYS_KILL               42
#define VITA_SYS_SYSINFO            43
#define VITA_SYS_GFX_INFO           44
#define VITA_SYS_GFX_ENABLE         45
#define VITA_SYS_GFX_DISABLE        46
#define VITA_SYS_GFX_CLEAR          47
#define VITA_SYS_GFX_RECT           48
#define VITA_SYS_GFX_TEXT           49
#define VITA_SYS_GFX_PIXEL          50
#define VITA_SYS_GFX_STR            51
#define VITA_SYS_GETPID             52
#define VITA_SYS_HOTKEY             53
#define VITA_SYS_KBTRANSLATE        54
#define VITA_SYS_SHELL              55
#define VITA_SYS_REAP               56
#define VITA_SYS_READ               57
#define VITA_SYS_WRITE              58
#define VITA_SYS_TTY_OPEN           59
#define VITA_SYS_TTY_CLOSE          60
#define VITA_SYS_TTY_POLL           61
#define VITA_SYS_TTY_READ           62
#define VITA_SYS_TTY_WRITE          63
#define VITA_SYS_TTY_IOCTL          64
#define VITA_SYS_FS                 65
#define VITA_SYS_POWER              66
#define VITA_SYS_OPEN               67
#define VITA_SYS_CLOSE              68
#define VITA_SYS_SEEK               69
#define VITA_SYS_STAT               70
#define VITA_SYS_MMAP               71
#define VITA_SYS_MUNMAP             72
#define VITA_SYS_AUDIO_INFO         73
#define VITA_SYS_AUDIO_WRITE        74
#define VITA_SYS_AUDIO_STREAM_OPEN  75
#define VITA_SYS_AUDIO_STREAM_WRITE 76
#define VITA_SYS_AUDIO_STREAM_READ  77
#define VITA_SYS_AUDIO_STREAM_CLOSE 78
#define VITA_SYS_AUDIO_TONE         79
#define VITA_SYS_READLINE           80
#define VITA_SYS_CONSOLE_FLUSH      81
#define VITA_SYS_CWD                82
#define VITA_SYS_SYNC               83
#define VITA_SYS_BG                 84
#define VITA_SYS_INIT               85
#define VITA_SYS_CONFIG             86
#define VITA_SYS_DESK               87
#define VITA_SYS_PING               88
#define VITA_SYS_PLATFORM           89

static inline long vita_syscall6(long n, long a0, long a1, long a2,
                                 long a3, long a4, long a5)
{
    register long r10 __asm__("r10") = a3;
    register long r8 __asm__("r8") = a4;
    register long r9 __asm__("r9") = a5;
    long ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(n), "D"(a0), "S"(a1), "d"(a2),
                       "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}

static inline long vita_syscall0(long n)
{
    return vita_syscall6(n, 0, 0, 0, 0, 0, 0);
}
static inline long vita_syscall1(long n, long a0)
{
    return vita_syscall6(n, a0, 0, 0, 0, 0, 0);
}
static inline long vita_syscall2(long n, long a0, long a1)
{
    return vita_syscall6(n, a0, a1, 0, 0, 0, 0);
}
static inline long vita_syscall3(long n, long a0, long a1, long a2)
{
    return vita_syscall6(n, a0, a1, a2, 0, 0, 0);
}
static inline long vita_syscall4(long n, long a0, long a1, long a2, long a3)
{
    return vita_syscall6(n, a0, a1, a2, a3, 0, 0);
}
static inline long vita_syscall5(long n, long a0, long a1, long a2,
                                 long a3, long a4)
{
    return vita_syscall6(n, a0, a1, a2, a3, a4, 0);
}


/* Файлы через дескрипторы (open/read/write/close), без path-сисколов. */
static inline int vita_vfs_read(const char *path, void *buf, unsigned int max)
{
    long fd = vita_syscall2(VITA_SYS_OPEN, (long)path, 0);
    if (fd < 0)
        return (int)fd;
    long n = 0;
    if (max > 0)
        n = vita_syscall3(VITA_SYS_READ, fd, (long)buf, (long)max);
    vita_syscall1(VITA_SYS_CLOSE, fd);
    return (int)n;
}

static inline int vita_vfs_write(const char *path, const void *data,
                                 unsigned int len)
{
    long fd = vita_syscall2(VITA_SYS_OPEN, (long)path,
                            1 | 0x40 | 0x200);
    if (fd < 0)
        return (int)fd;
    const char *p = (const char *)data;
    unsigned int off = 0;
    while (off < len) {
        long w = vita_syscall3(VITA_SYS_WRITE, fd, (long)(p + off),
                               (long)(len - off));
        if (w <= 0) {
            vita_syscall1(VITA_SYS_CLOSE, fd);
            return -1;
        }
        off += (unsigned int)w;
    }
    vita_syscall1(VITA_SYS_CLOSE, fd);
    return 0;
}

static inline int vita_vfs_append(const char *path, const void *data,
                                  unsigned int len)
{
    long fd = vita_syscall2(VITA_SYS_OPEN, (long)path,
                            1 | 0x40 | 0x400);
    if (fd < 0)
        return (int)fd;
    const char *p = (const char *)data;
    unsigned int off = 0;
    while (off < len) {
        long w = vita_syscall3(VITA_SYS_WRITE, fd, (long)(p + off),
                               (long)(len - off));
        if (w <= 0) {
            vita_syscall1(VITA_SYS_CLOSE, fd);
            return -1;
        }
        off += (unsigned int)w;
    }
    vita_syscall1(VITA_SYS_CLOSE, fd);
    return 0;
}

/* Сеть: неблокирующие вызовы, состояние продвигает ядро. */
static inline int vita_net_connect(const char *host, unsigned int port)
{
    return (int)vita_syscall2(VITA_SYS_NET_CONNECT, (long)host, (long)port);
}
static inline int vita_net_state(int sid)
{
    return (int)vita_syscall1(VITA_SYS_NET_STATE, sid);
}
static inline int vita_net_send(int sid, const void *buf, unsigned int len)
{
    return (int)vita_syscall3(VITA_SYS_NET_SEND, sid, (long)buf, (long)len);
}
static inline int vita_net_recv(int sid, void *buf, unsigned int max)
{
    return (int)vita_syscall3(VITA_SYS_NET_RECV, sid, (long)buf, (long)max);
}
static inline int vita_net_close(int sid)
{
    return (int)vita_syscall1(VITA_SYS_NET_CLOSE, sid);
}
static inline int vita_net_resolve(const char *host, unsigned char *out, int max)
{
    return (int)vita_syscall3(VITA_SYS_NET_RESOLVE, (long)host, (long)out, max);
}


static inline int vita_vfs_read_at(const char *path, unsigned long long off,
                                   void *buf, unsigned int max)
{
    long fd = vita_syscall2(VITA_SYS_OPEN, (long)path, 0);
    if (fd < 0)
        return (int)fd;
    long pos = vita_syscall3(VITA_SYS_SEEK, fd, (long)off, 0);
    if (pos < 0) {
        vita_syscall1(VITA_SYS_CLOSE, fd);
        return -1;
    }
    long n = vita_syscall3(VITA_SYS_READ, fd, (long)buf, (long)max);
    vita_syscall1(VITA_SYS_CLOSE, fd);
    return (int)n;
}

#endif /* VITA_SYSCALL_H */
