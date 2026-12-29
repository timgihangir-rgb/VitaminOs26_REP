/* Clock
 *
 * Время всегда читается из аппаратного CMOS RTC (BIOS): оно идёт от батареи
 * CMOS и остаётся актуальным после выключения реального компьютера.
 * /etc/timezone — только необязательная ручная установка: если в файле есть
 * активная строка HH:MM:SS (файл без служебного заголовка), clock считает
 * смещение от RTC и хранит его в /var/clock_set. При первом запуске clock
 * создаёт /etc/timezone с заголовком и временем RTC только в комментарии —
 * такой файл не переопределяет время, и часы продолжают идти по BIOS.
 *
 * Режимы (различаются по vga_offset, который ядро передаёт в _start):
 *   - фоновая задача (init-служба `clock bin` из /etc/rc.conf либо `bg clock`,
 *     vga_offset == 0): использует многозадачность — раз в секунду просыпается
 *     по таймеру и дописывает "clock N YYYY-MM-DD HH:MM:SS" в /tmp/clock.log;
 *   - команда (`clock` / `run clock`, vga_offset > 0): один раз печатает время
 *     в VGA с позиции vga_offset и кладёт курсор в EXIT_ROW/EXIT_COL.
 *
 * ВНИМАНИЕ: `_start` обязан быть первой функцией в файле — ядро выполняет
 * бинарник с его самого первого байта (как и во всех остальных /bin-программах).
 */

#include "../common/vgasize.h"
#include "../common/vitauser.h"

#define CMOS_INDEX  0x70
#define CMOS_DATA   0x71

#define RTC_SECONDS 0x00
#define RTC_MINUTES 0x02
#define RTC_HOURS   0x04
#define RTC_DAY     0x07
#define RTC_MONTH   0x08
#define RTC_YEAR    0x09
#define RTC_REGA    0x0A
#define RTC_REGB    0x0B
#define RTC_CENTURY 0x32

#define UIP_FLAG    0x80
#define BIN_MODE    0x04
#define H24_MODE    0x02

#define TZ_CONFIG   "/etc/timezone"
#define SET_STATE   "/var/clock_set"
#define SECS_PER_DAY 86400

/* Тиков PIT в секунде (см. scheduler::TICKS_PER_SEC в src/scheduler.rs). */
#define TICKS_PER_SEC   1000ULL

#define abi_write(p, d, l) abi_vfs_write((p), (d), (l))
#define abi_read(p, b, l)  abi_vfs_read((p), (b), (l))

struct rtc_time {
    int year, mon, day, hour, min, sec;
};

static int u64_to_str(char *out, unsigned long long v);
static int fmt2(char *out, unsigned int v);
static int ensure_config(void);
static int format_time(char *out);
static void daemon_mode(void);
static void command_mode(unsigned int vga_offset);
static int rtc_read(struct rtc_time *t);
static long rtc_now_sec(void);
static long read_cfg_time(void);
static void fmt_time_of_day(char *out, long total);
static int read_state(long *prev, long *delta);
static void save_state(long prev, long delta);

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    vga_read_grid();

    (void)argc;
    (void)argv;
    if (vga_offset == 0)
        daemon_mode();
    else
        command_mode(vga_offset);
}

/* --- CMOS RTC --- */

static unsigned char cmos_read(unsigned char reg) {
    __asm__ volatile("outb %0, %1" : : "a"(reg), "Nd"(CMOS_INDEX));
    unsigned char v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(CMOS_DATA));
    return v;
}

static int bcd_to_bin(int v) {
    return (v & 0x0F) + (v >> 4) * 10;
}

/* Один согласованный снимок CMOS RTC (с учётом BCD, 12/24h и века). */
static int rtc_read_once(struct rtc_time *t) {
    int spins = 0;
    while (cmos_read(RTC_REGA) & UIP_FLAG) {
        if (++spins > 1000000)
            return 0;
    }
    unsigned char regb = cmos_read(RTC_REGB);
    int bin = (regb & BIN_MODE) != 0;
    int h24 = (regb & H24_MODE) != 0;

    int sec = cmos_read(RTC_SECONDS);
    int min = cmos_read(RTC_MINUTES);
    int hr_raw = cmos_read(RTC_HOURS);
    int day = cmos_read(RTC_DAY);
    int mon = cmos_read(RTC_MONTH);
    int yr = cmos_read(RTC_YEAR);
    int cen = cmos_read(RTC_CENTURY);

    if (!bin) {
        sec = bcd_to_bin(sec);
        min = bcd_to_bin(min);
        day = bcd_to_bin(day);
        mon = bcd_to_bin(mon);
        yr = bcd_to_bin(yr);
        cen = bcd_to_bin(cen);
    }
    int pm = 0;
    if (!h24) {
        pm = (hr_raw & 0x80) != 0;
        hr_raw &= 0x7F;
    }
    int hr = bin ? hr_raw : bcd_to_bin(hr_raw);
    if (!h24) {
        if (hr == 12)
            hr = 0;
        if (pm)
            hr += 12;
    }
    int year;
    if (cen >= 19 && cen <= 21)
        year = cen * 100 + yr;
    else
        year = (yr < 70 ? 2000 : 1900) + yr;

    if (mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hr < 0 || hr > 23 || min < 0 || min > 59 ||
        sec < 0 || sec > 59)
        return 0;
    t->year = year;
    t->mon = mon;
    t->day = day;
    t->hour = hr;
    t->min = min;
    t->sec = sec;
    return 1;
}

/* Два одинаковых снимка подряд: если между чтениями тикнула секунда - повтор. */
static int rtc_read(struct rtc_time *out) {
    int i;
    for (i = 0; i < 8; i++) {
        struct rtc_time a, b;
        if (!rtc_read_once(&a) || !rtc_read_once(&b))
            continue;
        if (a.year == b.year && a.mon == b.mon && a.day == b.day &&
            a.hour == b.hour && a.min == b.min && a.sec == b.sec) {
            *out = a;
            return 1;
        }
    }
    return 0;
}

/* Текущее время суток по RTC в секундах от полуночи. */
static long rtc_now_sec(void) {
    struct rtc_time t;
    if (!rtc_read(&t))
        return 0;
    return (long)t.hour * 3600 + (long)t.min * 60 + (long)t.sec;
}

/* --- Конфиг времени --- */

/* Разбирает "HH:MM:SS" (минуты и секунды можно опустить). Возвращает секунды
 * от полуночи или -1, если времени в строке нет. */
static long parse_time(const char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9')
        return -1;
    int hh = (s[0] - '0') * 10 + (s[1] - '0');
    const char *p = s + 2;
    int mm = 0, ss = 0;
    if (*p == ':') {
        p++;
        if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9') {
            mm = (p[0] - '0') * 10 + (p[1] - '0');
            p += 2;
            if (*p == ':') {
                p++;
                if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9')
                    ss = (p[0] - '0') * 10 + (p[1] - '0');
            }
        }
    }
    return (long)hh * 3600 + (long)mm * 60 + (long)ss;
}

static int contains_clock_header(const char *s, int len) {
    const char *needle = "VitaminOS26 clock time";
    int i, j;
    for (i = 0; i < len; i++) {
        for (j = 0; needle[j] && i + j < len; j++)
            if (s[i + j] != needle[j])
                break;
        if (!needle[j])
            return 1;
    }
    return 0;
}

/* Читает /etc/timezone (комментарии # пропускаются), возвращает время в секундах.
 * Файл со служебным заголовком (созданный самой clock) не переопределяет RTC. */
static long read_cfg_time(void) {
    char buf[256];
    int len = abi_read(TZ_CONFIG, buf, sizeof(buf) - 1);
    if (len <= 0)
        return -1;
    buf[len] = 0;
    if (contains_clock_header(buf, len))
        return -1;
    for (const char *p = buf; *p; p++) {
        if (*p == '#') {
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (*p == '\n' || *p == ' ' || *p == '\t')
            continue;
        return parse_time(p);
    }
    return -1;
}

/* "HH:MM:SS" из секунд от полуночи (с нормализацией). */
static void fmt_time_of_day(char *out, long total) {
    total %= SECS_PER_DAY;
    if (total < 0)
        total += SECS_PER_DAY;
    long hh = total / 3600;
    long mm = (total % 3600) / 60;
    long ss = total % 60;
    out[0] = (char)('0' + hh / 10);
    out[1] = (char)('0' + hh % 10);
    out[2] = ':';
    out[3] = (char)('0' + mm / 10);
    out[4] = (char)('0' + mm % 10);
    out[5] = ':';
    out[6] = (char)('0' + ss / 10);
    out[7] = (char)('0' + ss % 10);
    out[8] = 0;
}

/* Создаёт /etc/timezone при первом запуске (если его ещё нет): время RTC в
 * комментарии-шапке, без активной строки-переопределения. */
static int ensure_config(void) {
    static int checked;
    char buf[128];
    int len;
    if (checked)
        return 1;
    checked = 1;
    len = abi_read(TZ_CONFIG, buf, sizeof(buf) - 1);
    if (len >= 0)
        return len;
    char time[16];
    fmt_time_of_day(time, rtc_now_sec());
    const char *hdr = "# VitaminOS26 clock time. The hardware RTC (BIOS) is read directly.\n"
                      "# To set time manually, put HH:MM:SS on a line without this header.\n"
                      "# RTC at first start: ";
    char cfg[256];
    int n = 0;
    for (int i = 0; hdr[i]; i++)
        cfg[n++] = hdr[i];
    for (int i = 0; time[i]; i++)
        cfg[n++] = time[i];
    cfg[n++] = '\n';
    if (abi_write(TZ_CONFIG, cfg, n) != 0)
        return 0;
    return n;
}

/* --- Состояние установки (/var/clock_set): записанное время и смещение к RTC --- */

/* Формат: "<cfg_time_sec> <delta_sec>\n". Читает, возвращает 1 при успехе. */
static int read_state(long *prev, long *delta) {
    char buf[64];
    int len = abi_read(SET_STATE, buf, sizeof(buf) - 1);
    if (len <= 0)
        return 0;
    buf[len] = 0;
    const char *p = buf;
    long a = 0;
    while (*p >= '0' && *p <= '9') {
        a = a * 10 + (*p - '0');
        p++;
    }
    while (*p == ' ' || *p == '\t' || *p == '\n')
        p++;
    int neg = 0;
    if (*p == '-') {
        neg = 1;
        p++;
    }
    long b = 0;
    while (*p >= '0' && *p <= '9') {
        b = b * 10 + (*p - '0');
        p++;
    }
    if (neg)
        b = -b;
    *prev = a;
    *delta = b;
    return 1;
}

static void save_state(long prev, long delta) {
    char buf[64];
    int n = 0;
    char tmp[32];
    int m = u64_to_str(tmp, (unsigned long long)prev);
    for (int i = 0; i < m; i++)
        buf[n++] = tmp[i];
    buf[n++] = ' ';
    if (delta < 0) {
        buf[n++] = '-';
        delta = -delta;
    }
    m = u64_to_str(tmp, (unsigned long long)delta);
    for (int i = 0; i < m; i++)
        buf[n++] = tmp[i];
    buf[n++] = '\n';
    abi_write(SET_STATE, buf, n);
}

/* --- Форматирование времени --- */

static int u64_to_str(char *out, unsigned long long v) {
    char tmp[32];
    int n = 0;
    if (v == 0) {
        out[0] = '0';
        out[1] = 0;
        return 1;
    }
    while (v) {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    for (int i = 0; i < n; i++)
        out[i] = tmp[n - 1 - i];
    out[n] = 0;
    return n;
}

static int fmt2(char *out, unsigned int v) {
    out[0] = (char)('0' + v / 10);
    out[1] = (char)('0' + v % 10);
    return 2;
}

/* Текущее время с учётом необязательной установки из /etc/timezone:
 * "YYYY-MM-DD HH:MM:SS". По умолчанию — напрямую из CMOS RTC (BIOS). */
static int format_time(char *out) {
    ensure_config();
    long delta = 0;
    long cfg = read_cfg_time();
    if (cfg >= 0) {
        long prev;
        if (!read_state(&prev, &delta) || prev != cfg) {
            delta = cfg - rtc_now_sec();
            save_state(cfg, delta);
        }
    }

    struct rtc_time t;
    if (!rtc_read(&t))
        return 0;

    long total = (long)t.hour * 3600 + (long)t.min * 60 + (long)t.sec + delta;
    total %= SECS_PER_DAY;
    if (total < 0)
        total += SECS_PER_DAY;
    int hr = (int)(total / 3600);
    int min = (int)((total % 3600) / 60);
    int sec = (int)(total % 60);

    int n = 0;
    n += u64_to_str(out + n, (unsigned long long)t.year);
    out[n++] = '-';
    n += fmt2(out + n, (unsigned int)t.mon);
    out[n++] = '-';
    n += fmt2(out + n, (unsigned int)t.day);
    out[n++] = ' ';
    n += fmt2(out + n, (unsigned int)hr);
    out[n++] = ':';
    n += fmt2(out + n, (unsigned int)min);
    out[n++] = ':';
    n += fmt2(out + n, (unsigned int)sec);
    out[n] = 0;
    return n;
}

/* --- Вывод --- */

/* Дописывает line в конец файла path (читает старое содержимое и пишет всё).
 * Когда файл заполнен, самые старые строки отбрасываются: иначе лог перестал
 * бы обновляться и часы в трее застыли бы через минуту после старта. */
static char clock_log_path_buf[64];

static const char *clock_log_path(void) {
    if (!clock_log_path_buf[0]) {
        char *p = clock_log_path_buf;
        const char *pre = "/tmp/clock-";
        const char *suf = ".log";
        while (*pre)
            *p++ = *pre++;
        p += u64_to_str(p, (unsigned long long)abi_getuid());
        while (*suf)
            *p++ = *suf++;
        *p = 0;
    }
    return clock_log_path_buf;
}

static void append_line(const char *path, const char *line) {
    static char buf[2048];
    int len = 0;
    int old = abi_read(path, buf, 2047);
    int ll = 0;
    if (old > 0)
        len = old;
    while (line[ll])
        ll++;
    if (len + ll > 2047) {
        int start = 0;
        while (start < len && len - start + ll > 2047) {
            while (start < len && buf[start] != '\n')
                start++;
            if (start < len)
                start++;
        }
        if (start > 0) {
            int remain = len - start;
            for (int k = 0; k < remain; k++)
                buf[k] = buf[start + k];
            len = remain;
        }
    }
    int i = 0;
    while (line[i] && len < 2047)
        buf[len++] = line[i++];
    if (abi_write(path, buf, len) != 0) {
        abi_fs(FS_OP_RM, path, 0, 0);
        abi_write(path, buf, len);
    }
}

/* Фоновая задача: при смене секунды на RTC пишет текущее время в
 * /tmp/clock.log. Спит короткими квантами, поэтому не съедает CPU. */
static void daemon_mode(void) {
    ensure_config();
    unsigned long long entry = 0;
    int last_sec = -1;
    for (;;) {
        struct rtc_time rt;
        if (rtc_read(&rt) && rt.sec != last_sec) {
            last_sec = rt.sec;
            entry++;

            char time[32];
            int tn = format_time(time);
            if (tn > 0) {
                char line[160];
                char *p = line;
                const char *prefix = "clock ";
                while (*prefix)
                    *p++ = *prefix++;
                p += u64_to_str(p, entry);
                *p++ = ' ';
                for (int i = 0; i < tn; i++)
                    *p++ = time[i];
                *p++ = '\n';
                *p = 0;
                append_line(clock_log_path(), line);
            }
        }
        abi_sleep(abi_ticks() + 200);
    }
}

/* Команда: один раз печатает время в VGA и кладёт курсор в EXIT_ROW/EXIT_COL. */
static void command_mode(unsigned int vga_offset) {
    ensure_config();
    char line[64];
    int n = format_time(line);

    volatile unsigned char *vga = (volatile unsigned char *)0xB8000;
    int off = (int)vga_offset;
    int screen_end = (int)(g_screen_w * g_screen_h) * 2;
    for (int i = 0; i < n && off + 2 * i < screen_end; i++) {
        vga[off + 2 * i] = (unsigned char)line[i];
        vga[off + 2 * i + 1] = 0x0F;
    }

    int start_row = (int)(vga_offset / (g_screen_w * 2));
    int start_col = (int)((vga_offset % (g_screen_w * 2)) / 2);
    int end_col = start_col + n;
    if (end_col > (int)g_screen_w - 1)
        end_col = (int)g_screen_w - 1;
    *(volatile int *)EXIT_ROW_P = start_row;
    *(volatile int *)EXIT_COL_P = end_col;
}
