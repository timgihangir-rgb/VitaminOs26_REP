/* wget: скачивание одного файла по HTTP/HTTPS в стиле `wget URL`.
 *
 *   wget URL                 загрузить URL, сохранить под последним компонентом пути
 *   wget -O FILE URL         сохранить в FILE (-o и --output — то же самое)
 *   wget --help              справка
 *
 * Примеры:
 *   wget http://10.0.2.2:8080/file.txt
 *   wget https://example.com/page.html
 *   wget -O /tmp/page.html 10.0.2.2:8080/index.html
 *
 * Сеть — ABI-трамплины net_* (0x7840..0x7860): connect/state/send/recv/close и
 * resolve. Как и в web, сисколы не блокируют: пока TCP не установлен или нет
 * данных, они возвращают -2 (EAGAIN), и программа уступает CPU через sleep.
 * Для https поверх TCP поднимается TLS 1.3 из programs/web (tls_client.c,
 * tls_crypto.c, tls_gcm.c, tls_x25519.c), один профиль TLS_AES_128_GCM_SHA256
 * с x25519. Сертификат НЕ проверяется — как curl -k. Файл пишется сисколом
 * VFS_WRITE (0x7810) и VFS_APPEND (0x78D8): первый кусок создаёт/перезаписывает
 * файл, остальные дозаписываются. Сискол за раз берёт не более 64 КиБ, поэтому
 * большой файл пишется по частям; объём загрузки ограничен 1 МиБ буфером.
 *
 * Поддерживаются: http:// и https://, числовой адрес или имя (DNS в ядре),
 * явный порт, HTTP-статус 2xx, перенаправления 3xx с Location (со схемой),
 * Transfer-Encoding: chunked.
 */

#include "../common/vgasize.h"
#include "tls_client.h"

#define NET_CONNECT_P 0x7840
#define NET_SEND_P    0x7848
#define NET_RECV_P    0x7850
#define NET_CLOSE_P   0x7858
#define NET_RESOLVE_P 0x7860
#define NET_STATE_P   0x78A8
#define TICKS_P       0x7800
#define SLEEP_P       0x7820
#define VFS_WRITE_P   0x7810
#define VFS_APPEND_P  0x78D8
#define EXIT_ROW_P    0x708C
#define EXIT_COL_P    0x7090
#define EXIT_CODE_P   0x7098

#define NET_EAGAIN (-2)
#define NET_EOF    (-1)
#define NET_ERR    (-3)
#define NULL       ((void *)0)

typedef unsigned long long (*fn_ticks)(void);
typedef int (*fn_sleep)(unsigned long long);
typedef int (*fn_connect)(const char *, unsigned int);
typedef int (*fn_state)(int);
typedef int (*fn_send)(int, const void *, unsigned int);
typedef int (*fn_recv)(int, void *, unsigned int);
typedef int (*fn_close)(int);
typedef int (*fn_resolve)(const char *, unsigned char *, int);
typedef int (*fn_vwrite)(const char *, const void *, int);
typedef int (*fn_vappend)(const char *, const void *, int);

#define abi_ticks()             ((*(volatile fn_ticks *)TICKS_P)())
#define abi_sleep(t)            ((*(volatile fn_sleep *)SLEEP_P)(t))
#define abi_connect(h, p)       ((*(volatile fn_connect *)NET_CONNECT_P)(h, p))
#define abi_state(s)            ((*(volatile fn_state *)NET_STATE_P)(s))
#define abi_send(s, b, l)       ((*(volatile fn_send *)NET_SEND_P)(s, b, l))
#define abi_recv(s, b, l)       ((*(volatile fn_recv *)NET_RECV_P)(s, b, l))
#define abi_close(s)            ((*(volatile fn_close *)NET_CLOSE_P)(s))
#define abi_resolve(h, o, m)    ((*(volatile fn_resolve *)NET_RESOLVE_P)(h, o, m))
#define abi_vwrite(p, b, n)     ((*(volatile fn_vwrite *)VFS_WRITE_P)(p, b, n))
#define abi_vappend(p, b, n)    ((*(volatile fn_vappend *)VFS_APPEND_P)(p, b, n))

#define SOCK_ESTABLISHED 3
#define SOCK_ERROR       6

#define USER_AGENT "VitaminOS-wget/1.0"
#define RX_CHUNK   8192              /* sys_net_recv принимает не более 16384 */
#define FILE_CAP   1048576           /* 1 МиБ: весь ответ в памяти, дальше — диск */
#define RX_CAP     (FILE_CAP + 8192) /* место под заголовки ответа */
#define WRITE_CAP  65536             /* лимит sys_vfs_write/append за вызов */
#define URL_MAX    512
#define HOST_MAX   160
#define PATH_MAX   320
#define OUT_MAX    160
#define MAX_REDIRECTS 5
/* Тики PIT (1000 Гц, см. scheduler::TICKS_PER_SEC). */
#define TIMEOUT_CONNECT 8000         /* 8 с */
#define TIMEOUT_SEND    8000
#define TIMEOUT_RECV    40000        /* 40 с */

#define C_GREEN 0x0A
#define C_CYAN  0x0B
#define C_WHITE 0x0F
#define C_RED   0x0C
#define C_DIM   0x08

static unsigned char rxbuf[RX_CAP];
static unsigned char body[FILE_CAP];
static tls_conn tls; /* ~50 КиБ: держим в BSS, не на стеке */
static int rx_total;
static int body_truncated;
static int cursock = -1;
static unsigned int g_off;

/* ─── Вывод в VGA ─────────────────────────────────────────────────────────── */

static void put_char(char ch, char attr) {
    volatile char *vga = (volatile char *)0xB8000;
    unsigned int limit = g_screen_w * g_screen_h * 2;
    if (ch == '\r')
        return;
    if (ch == '\n') {
        g_off = (g_off / (g_screen_w * 2) + 1) * (g_screen_w * 2);
        return;
    }
    if (g_off + 2 > limit)
        return;
    vga[g_off] = ch;
    vga[g_off + 1] = attr;
    g_off += 2;
}

static void put_str(const char *s, char attr) {
    while (*s)
        put_char(*s++, attr);
}

static void put_num(unsigned int v, char attr) {
    char b[12];
    int n = 0;
    if (v == 0)
        b[n++] = '0';
    while (v > 0) {
        b[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n > 0)
        put_char(b[--n], attr);
}

static void finish(int code) {
    *(volatile int *)EXIT_CODE_P = code;
    *(volatile int *)EXIT_ROW_P = (int)(g_off / (g_screen_w * 2));
    *(volatile int *)EXIT_COL_P = (int)((g_off % (g_screen_w * 2)) / 2);
}

static void error(const char *msg) {
    put_str("wget: ", C_RED);
    put_str(msg, C_RED);
    put_char('\n', C_RED);
}

/* Пишет файл кусками по 64 КиБ: первый вызов создаёт/перезаписывает файл,
 * остальные дозаписывают в конец (новый сискол vfs_append). */
static int save_file(const char *path, const unsigned char *data, int len) {
    int off = 0;
    do {
        int chunk = len - off;
        if (chunk > WRITE_CAP)
            chunk = WRITE_CAP;
        int r = (off == 0) ? abi_vwrite(path, data + off, chunk)
                           : abi_vappend(path, data + off, chunk);
        if (r < 0)
            return -1;
        off += chunk;
    } while (off < len);
    return 0;
}

/* ─── Строки ─────────────────────────────────────────────────────────────── */

static int str_len(const char *s) {
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static void str_copy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int is_digit(int c) { return c >= '0' && c <= '9'; }

static int str_ieq(const char *a, const char *b) {
    int i = 0;
    for (; a[i] && b[i]; i++)
        if (lower(a[i]) != lower(b[i]))
            return 0;
    return a[i] == 0 && b[i] == 0;
}

/* ─── URL ────────────────────────────────────────────────────────────────── */

struct Url {
    char host[HOST_MAX];
    char path[PATH_MAX];
    int port;
    int https;
};

static int parse_url(const char *in, struct Url *u) {
    int i = 0;
    u->host[0] = 0;
    u->path[0] = 0;
    u->port = 80;
    u->https = 0;
    if (!in || !in[0])
        return -1;

    /* Схема распознаётся только по «://», как в web. */
    int sep = -1;
    for (int k = 0; in[k]; k++) {
        if (in[k] == ':' && in[k + 1] == '/' && in[k + 2] == '/') {
            sep = k;
            break;
        }
        if (in[k] == '/' || in[k] == ' ' || in[k] == '\t')
            break;
    }
    if (sep >= 0) {
        int http = (sep == 4 && lower(in[0]) == 'h' && lower(in[1]) == 't' &&
                    lower(in[2]) == 't' && lower(in[3]) == 'p');
        int https = (sep == 5 && lower(in[0]) == 'h' && lower(in[1]) == 't' &&
                     lower(in[2]) == 't' && lower(in[3]) == 'p' &&
                     lower(in[4]) == 's');
        if (!http && !https)
            return -1;
        u->https = https;
        u->port = https ? 443 : 80;
        i = sep + 3;
    }

    int hn = 0;
    while (in[i] && in[i] != '/' && in[i] != ':' && in[i] != '?' &&
           in[i] != '#' && hn < HOST_MAX - 1)
        u->host[hn++] = in[i++];
    u->host[hn] = 0;
    if (hn == 0)
        return -1;

    if (in[i] == ':') {
        i++;
        int port = 0, any = 0;
        while (is_digit(in[i])) {
            port = port * 10 + (in[i] - '0');
            if (port > 65535)
                port = 65535;
            i++;
            any = 1;
        }
        if (!any)
            return -1;
        u->port = port;
    }

    if (in[i] == 0) {
        u->path[0] = '/';
        u->path[1] = 0;
    } else {
        int pn = 0;
        while (in[i] && pn < PATH_MAX - 1)
            u->path[pn++] = in[i++];
        u->path[pn] = 0;
    }
    return 0;
}

static void make_url(const struct Url *u, const char *path, char *out, int outsz) {
    int n = 0;
    const char *p = u->https ? "https://" : "http://";
    while (*p && n < outsz - 1)
        out[n++] = *p++;
    for (p = u->host; *p && n < outsz - 1; )
        out[n++] = *p++;
    if (u->port != (u->https ? 443 : 80)) {
        if (n < outsz - 1)
            out[n++] = ':';
        char pb[8];
        int pn = 0, v = u->port;
        while (v > 0) {
            pb[pn++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (pn > 0 && n < outsz - 1)
            out[n++] = pb[--pn];
    }
    for (p = path; *p && n < outsz - 1; )
        out[n++] = *p++;
    out[n] = 0;
}

/* Location из ответа может быть относительным. */
static void resolve_location(const char *loc, const struct Url *base,
                             char *out, int outsz) {
    /* Уже абсолютный адрес или //host/path. */
    for (int k = 0; k < 10 && loc[k]; k++)
        if (loc[k] == ':' && loc[k + 1] == '/' && loc[k + 2] == '/') {
            str_copy(out, loc, outsz);
            return;
        }
    if (loc[0] == '/' && loc[1] == '/') {
        int n = 0;
        const char *p = base->https ? "https:" : "http:";
        while (*p && n < outsz - 1) out[n++] = *p++;
        for (p = loc; *p && n < outsz - 1; ) out[n++] = *p++;
        out[n] = 0;
        return;
    }
    if (loc[0] == '/') {
        make_url(base, loc, out, outsz);
        return;
    }
    /* Относительный: каталог текущего пути + loc. */
    char full[PATH_MAX];
    int n = 0, last = -1;
    for (int k = 0; base->path[k]; k++)
        if (base->path[k] == '/')
            last = k;
    for (int k = 0; k <= last && n < PATH_MAX - 1; k++)
        full[n++] = base->path[k];
    for (int k = 0; loc[k] && n < PATH_MAX - 1; k++)
        full[n++] = loc[k];
    full[n] = 0;
    make_url(base, full, out, outsz);
}

static void derive_name(const char *path, char *out, int outsz) {
    int last = -1;
    for (int i = 0; path[i]; i++)
        if (path[i] == '/')
            last = i;
    const char *base = path + last + 1;
    int n = 0;
    while (base[n] && base[n] != '?' && base[n] != '#' && n < outsz - 1) {
        out[n] = base[n];
        n++;
    }
    if (n == 0) {
        str_copy(out, "index.html", outsz);
        return;
    }
    out[n] = 0;
}

/* ─── Сеть ───────────────────────────────────────────────────────────────── */

static void ip_to_str(const unsigned char *ip, char *out, int outsz) {
    int p = 0;
    for (int i = 0; i < 4; i++) {
        if (i && p < outsz - 1)
            out[p++] = '.';
        int v = ip[i];
        if (v >= 100 && p < outsz - 1) out[p++] = (char)('0' + v / 100);
        if (v >= 10 && p < outsz - 1) out[p++] = (char)('0' + (v / 10) % 10);
        if (p < outsz - 1) out[p++] = (char)('0' + v % 10);
    }
    out[p < outsz ? p : outsz - 1] = 0;
}

static int resolve_host(const char *host, char *ipout, int outsz) {
    /* Ядро само возвращает числовой адрес как есть (см. sys_net_resolve). */
    unsigned char ips[8 * 4];
    int n = abi_resolve(host, ips, 8);
    if (n <= 0)
        return -1;
    ip_to_str(ips, ipout, outsz);
    return 0;
}

static int net_send_all(const void *buf, unsigned int len) {
    unsigned int off = 0;
    unsigned long long deadline = abi_ticks() + TIMEOUT_SEND;
    while (off < len) {
        int n = abi_send(cursock, (const char *)buf + off, len - off);
        if (n > 0) {
            off += (unsigned int)n;
            continue;
        }
        if (n == NET_ERR || n == NET_EOF)
            return -1;
        if (abi_ticks() > deadline)
            return -1;
        abi_sleep(abi_ticks() + 2);
    }
    return (int)off;
}

/* Транспорт TLS 1.3 поверх тех же ABI-сокетов (как в web). */
static int tls_tr_send(void *ctx, const uint8_t *buf, size_t len) {
    (void)ctx;
    return net_send_all(buf, (unsigned int)len);
}

static int tls_tr_recv(void *ctx, uint8_t *buf, size_t max) {
    (void)ctx;
    unsigned long long deadline = abi_ticks() + TIMEOUT_RECV;
    if (max > 16384)
        max = 16384;
    for (;;) {
        int n = abi_recv(cursock, buf, (unsigned int)max);
        if (n > 0)
            return n;
        if (n == NET_EOF)
            return 0;
        if (n == NET_ERR)
            return -1;
        if (abi_ticks() > deadline)
            return 0;
        abi_sleep(abi_ticks() + 2);
    }
}

static void tls_tr_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    static uint8_t seed[SHA256_DIGEST];
    static unsigned long long ctr;
    static int init;
    if (!init) {
        sha256_ctx sc;
        unsigned long long t = abi_ticks();
        unsigned long long a = (unsigned long long)(uintptr_t)out;
        sha256_init(&sc);
        sha256_update(&sc, &t, sizeof(t));
        sha256_update(&sc, &a, sizeof(a));
        sha256_final(&sc, seed);
        init = 1;
    }
    while (len) {
        uint8_t h[SHA256_DIGEST];
        sha256_ctx sc;
        sha256_init(&sc);
        sha256_update(&sc, seed, sizeof(seed));
        sha256_update(&sc, &ctr, sizeof(ctr));
        sha256_final(&sc, h);
        ctr++;
        size_t take = len < sizeof(h) ? len : sizeof(h);
        for (size_t i = 0; i < take; i++)
            out[i] = h[i];
        sha256(seed, sizeof(seed), seed);
        out += take;
        len -= take;
    }
}

/* Один HTTP(S)-обмен: connect [+ TLS] -> GET -> recv до EOF. */
static int fetch_once(const struct Url *u, const char *ip) {
    unsigned long long deadline = abi_ticks() + TIMEOUT_CONNECT;
    for (;;) {
        int sid = abi_connect(ip, (unsigned int)u->port);
        if (sid < 0)
            return -1;
        cursock = sid;
        int sc = abi_state(cursock);
        if (sc == SOCK_ESTABLISHED)
            break;
        if (sc == SOCK_ERROR || sc < 0 || abi_ticks() > deadline) {
            abi_close(cursock);
            cursock = -1;
            return -1;
        }
        abi_sleep(abi_ticks() + 2);
    }

    if (u->https) {
        tls_transport tr;
        tr.send = tls_tr_send;
        tr.recv = tls_tr_recv;
        tr.random = tls_tr_random;
        tr.ctx = NULL;
        tls_conn_init(&tls, tr);
        if (tls_handshake(&tls, u->host) < 0) {
            put_str("wget: tls: ", C_RED);
            put_str(tls_error(&tls), C_RED);
            put_char('\n', C_RED);
            abi_close(cursock);
            cursock = -1;
            return -2;
        }
    }

    char req[1024];
    int rr = 0;
    const char *p;
#define APPEND(s) do { p = (s); while (*p && rr < (int)sizeof(req)) req[rr++] = *p++; } while (0)
    APPEND("GET ");
    APPEND(u->path);
    APPEND(" HTTP/1.0\r\nHost: ");
    APPEND(u->host);
    if (u->port != (u->https ? 443 : 80)) {
        APPEND(":");
        char pb[8];
        int pn = 0, v = u->port;
        while (v > 0) {
            pb[pn++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (pn > 0 && rr < (int)sizeof(req))
            req[rr++] = pb[--pn];
    }
    APPEND("\r\nUser-Agent: ");
    APPEND(USER_AGENT);
    APPEND("\r\nAccept: */*\r\nConnection: close\r\n\r\n");
#undef APPEND
    if (rr >= (int)sizeof(req)) {
        abi_close(cursock);
        cursock = -1;
        return -1;
    }
    if (u->https) {
        if (tls_write(&tls, (const uint8_t *)req, (size_t)rr) < 0) {
            put_str("wget: tls write: ", C_RED);
            put_str(tls_error(&tls), C_RED);
            put_char('\n', C_RED);
            abi_close(cursock);
            cursock = -1;
            return -2;
        }
    } else if (net_send_all(req, (unsigned int)rr) < 0) {
        abi_close(cursock);
        cursock = -1;
        return -1;
    }

    rx_total = 0;
    deadline = abi_ticks() + TIMEOUT_RECV;
    while (rx_total < RX_CAP - 1) {
        int want = RX_CAP - 1 - rx_total;
        if (want > RX_CHUNK)
            want = RX_CHUNK;
        int n;
        if (u->https) {
            n = tls_read(&tls, rxbuf + rx_total, (size_t)want);
            if (n < 0) {
                put_str("wget: tls read: ", C_RED);
                put_str(tls_error(&tls), C_RED);
                put_char('\n', C_RED);
                abi_close(cursock);
                cursock = -1;
                return -2;
            }
            if (n == 0)
                break;
            rx_total += n;
            continue;
        }
        n = abi_recv(cursock, rxbuf + rx_total, (unsigned int)want);
        if (n > 0) {
            rx_total += n;
            continue;
        }
        if (n == NET_EOF)
            break;
        if (n == NET_ERR || abi_ticks() > deadline) {
            if (n == NET_ERR || rx_total == 0) {
                abi_close(cursock);
                cursock = -1;
                return -1;
            }
            break;
        }
        abi_sleep(abi_ticks() + 2);
    }
    /* Приём остановился из-за заполнения буфера — файл обрезан. */
    if (rx_total >= RX_CAP - 1)
        body_truncated = 1;
    abi_close(cursock);
    cursock = -1;
    rxbuf[rx_total] = 0;
    return 0;
}

/* ─── Разбор ответа ──────────────────────────────────────────────────────── */

static int find_body_start(void) {
    for (int i = 0; i + 3 < rx_total; i++) {
        if (rxbuf[i] == '\r' && rxbuf[i + 1] == '\n' &&
            rxbuf[i + 2] == '\r' && rxbuf[i + 3] == '\n')
            return i + 4;
        if (rxbuf[i] == '\n' && rxbuf[i + 1] == '\n')
            return i + 2;
    }
    return -1;
}

static int status_code(char *status, int statsz) {
    int n = 0;
    while (n < rx_total && rxbuf[n] != '\r' && rxbuf[n] != '\n' && n < statsz - 1) {
        status[n] = (char)rxbuf[n];
        n++;
    }
    status[n] = 0;
    int i = 0;
    while (status[i] && status[i] != ' ')
        i++;
    if (!status[i] || !is_digit(status[i + 1]) || !is_digit(status[i + 2]) ||
        !is_digit(status[i + 3]))
        return -1;
    i++;
    return (status[i] - '0') * 100 + (status[i + 1] - '0') * 10 +
           (status[i + 2] - '0');
}

static int find_header(int from, int len, const char *name, char *out, int outsz) {
    int nl = str_len(name);
    for (int i = from; i + nl < len && i + 3 < len; i++) {
        if (rxbuf[i] == '\r' && rxbuf[i + 1] == '\n' &&
            rxbuf[i + 2] == '\r' && rxbuf[i + 3] == '\n')
            break;
        if (rxbuf[i] == '\n' && rxbuf[i + 1] == '\n')
            break;
        int ok = 1;
        for (int k = 0; k < nl; k++)
            if (lower(rxbuf[i + k]) != lower(name[k])) {
                ok = 0;
                break;
            }
        if (!ok)
            continue;
        int j = i + nl;
        while (j < len && (rxbuf[j] == ' ' || rxbuf[j] == ':'))
            j++;
        int o = 0;
        while (j < len && rxbuf[j] != '\r' && rxbuf[j] != '\n' && o < outsz - 1)
            out[o++] = (char)rxbuf[j++];
        out[o] = 0;
        return 1;
    }
    out[0] = 0;
    return 0;
}

static int header_has(int from, int len, const char *name, const char *word) {
    char v[96];
    if (!find_header(from, len, name, v, sizeof(v)))
        return 0;
    int wl = str_len(word);
    for (int i = 0; i + wl <= str_len(v); i++) {
        int ok = 1;
        for (int k = 0; k < wl; k++)
            if (lower(v[i + k]) != lower(word[k])) {
                ok = 0;
                break;
            }
        if (ok)
            return 1;
    }
    return 0;
}

/* Распаковка chunked прямо в выходной буфер файла. */
static int dechunk(int start) {
    int src = start, d = 0;
    while (src < rx_total && d < FILE_CAP) {
        int size = 0, any = 0, k = src;
        while (k < rx_total && rxbuf[k] != '\r' && rxbuf[k] != '\n') {
            char c = (char)rxbuf[k];
            int v;
            if (c >= '0' && c <= '9')
                v = c - '0';
            else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f')
                v = (c | 0x20) - 'a' + 10;
            else {
                any = 0;
                break;
            }
            size = size * 16 + v;
            any = 1;
            k++;
        }
        if (!any || size <= 0)
            break;
        while (k < rx_total && rxbuf[k] != '\n')
            k++;
        k++;
        for (int j = 0; j < size && k < rx_total && d < FILE_CAP; j++)
            body[d++] = rxbuf[k++];
        if (k < rx_total && rxbuf[k] == '\r')
            k++;
        if (k < rx_total && rxbuf[k] == '\n')
            k++;
        src = k;
    }
    if (d >= FILE_CAP && src < rx_total)
        body_truncated = 1;
    return d;
}

/* ─── Главная ────────────────────────────────────────────────────────────── */

static void print_help(void) {
    put_str("wget - download one file over HTTP/HTTPS\n", C_WHITE);
    put_str("usage: wget [options] URL\n", C_WHITE);
    put_str("  -O, --output FILE  save to FILE (default: last URL path component)\n", C_WHITE);
    put_str("  -o FILE            same as -O\n", C_WHITE);
    put_str("  -h, --help         show this help\n", C_WHITE);
    put_str("examples:\n", C_DIM);
    put_str("  wget http://10.0.2.2:8080/file.txt\n", C_DIM);
    put_str("  wget https://example.com/page.html\n", C_DIM);
    put_str("  wget -o /tmp/a.txt 10.0.2.2:8080/data\n", C_DIM);
    put_str("https: TLS 1.3, certificate not verified (like curl -k)\n", C_DIM);
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    vga_read_grid();
    g_off = vga_offset;
    *(volatile int *)EXIT_CODE_P = 1;
    *(volatile int *)EXIT_ROW_P = -1; /* не трогать курсор при досрочном выходе */

    char out_path[OUT_MAX];
    int have_out = 0;
    const char *url = NULL;
    int rc = 1;

    for (unsigned long i = 1; i < argc; i++) {
        char *a = argv[i];
        if (!a)
            continue;
        if (str_ieq(a, "--help") || str_ieq(a, "-h")) {
            print_help();
            finish(0);
            return;
        }
        if (str_ieq(a, "-O") || str_ieq(a, "-o") || str_ieq(a, "--output")) {
            if (i + 1 >= argc) {
                error("option requires an argument");
                print_help();
                finish(1);
                return;
            }
            str_copy(out_path, argv[++i], OUT_MAX);
            have_out = 1;
        } else if (a[0] == '-') {
            put_str("wget: unknown option '", C_RED);
            put_str(a, C_RED);
            put_str("'\n", C_RED);
            print_help();
            finish(1);
            return;
        } else if (!url) {
            url = a;
        } else {
            error("too many URLs (use -O for the output file)");
            finish(1);
            return;
        }
    }

    if (!url) {
        error("no URL given");
        put_str("try 'wget --help'\n", C_DIM);
        finish(1);
        return;
    }

    char cur_url[URL_MAX];
    str_copy(cur_url, url, URL_MAX);

    for (int redirect = 0; redirect <= MAX_REDIRECTS; redirect++) {
        struct Url u;
        body_truncated = 0;
        int pr = parse_url(cur_url, &u);
        if (pr < 0) {
            put_str("wget: bad URL '", C_RED);
            put_str(cur_url, C_RED);
            put_str("'\n", C_RED);
            finish(1);
            return;
        }

        char ip[64];
        if (resolve_host(u.host, ip, sizeof(ip)) < 0) {
            put_str("wget: cannot resolve ", C_RED);
            put_str(u.host, C_RED);
            put_char('\n', C_RED);
            finish(1);
            return;
        }

        put_str("wget: ", C_GREEN);
        put_str(cur_url, C_WHITE);
        put_char('\n', C_WHITE);

        int fr = fetch_once(&u, ip);
        if (fr < 0) {
            if (fr != -2) /* TLS-ошибку fetch_once уже напечатал */
                error("connection failed");
            if (cursock >= 0)
                abi_close(cursock);
            finish(1);
            return;
        }

        int hdr_end = find_body_start();
        if (hdr_end < 0) {
            error("bad HTTP response");
            finish(1);
            return;
        }
        char status[96];
        int code = status_code(status, sizeof(status));
        if (code < 0) {
            error("bad HTTP status line");
            finish(1);
            return;
        }

        if (code >= 300 && code < 400 && redirect < MAX_REDIRECTS) {
            char loc[URL_MAX];
            if (find_header(0, hdr_end, "location", loc, sizeof(loc)) && loc[0]) {
                char next[URL_MAX];
                resolve_location(loc, &u, next, sizeof(next));
                put_str("wget: redirect -> ", C_DIM);
                put_str(next, C_DIM);
                put_char('\n', C_DIM);
                str_copy(cur_url, next, URL_MAX);
                continue;
            }
        }
        if (code < 200 || code >= 300) {
            put_str("wget: server returned ", C_RED);
            put_str(status, C_RED);
            put_char('\n', C_RED);
            finish(1);
            return;
        }

        int len;
        if (header_has(0, hdr_end, "transfer-encoding", "chunked")) {
            len = dechunk(hdr_end);
        } else {
            len = rx_total - hdr_end;
            if (len > FILE_CAP) {
                len = FILE_CAP;
                body_truncated = 1;
            }
            for (int i = 0; i < len; i++)
                body[i] = rxbuf[hdr_end + i];
        }

        if (!have_out)
            derive_name(u.path, out_path, OUT_MAX);
        if (save_file(out_path, body, len) < 0) {
            put_str("wget: cannot write '", C_RED);
            put_str(out_path, C_RED);
            put_str("'\n", C_RED);
            finish(1);
            return;
        }

        put_str("saving to '", C_DIM);
        put_str(out_path, C_DIM);
        put_str("'\n", C_DIM);
        if (body_truncated)
            put_str("warning: file truncated to 1 MiB (buffer limit)\n", C_RED);
        put_num((unsigned int)len, C_GREEN);
        put_str(" bytes saved\n", C_GREEN);
        rc = 0;
        break;
    }
    if (rc != 0)
        error("too many redirects");

    finish(rc);
}
