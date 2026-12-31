/* programs/common/audio.h — общий конфиг и WAV-плеер для sndsrv и audio CLI.
 *
 * Все функции static: заголовок подключается в каждый бинарник и тянет
 * только используемые. Формат вывода звукового сервера и клиентских потоков —
 * PCM 48000 Гц, stereo, signed 16-bit little-endian. WAV-поток умеет читать
 * PCM 8/16-bit mono/stereo с любой частотой и линейно ресемплит в 48 кГц. */

#ifndef VITA_AUDIO_H
#define VITA_AUDIO_H

#include "vitauser.h"
#include "personalconf.h"
#include "conf_defaults.h"

#define AUDIO_CONF_MAX 2048

struct audio_conf {
    int enabled;
    int volume;
    int muted;
    int startup_sound;
    int startup_builtin;
    char startup_file[128];
};

static void ac_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int ac_streq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static char *ac_trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    e = s;
    while (*e)
        e++;
    while (e > s &&
           (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        e--;
    *e = 0;
    return s;
}

static int ac_parse_int(const char *s, int *out) {
    int v = 0, neg = 0, any = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') {
        any = 1;
        v = v * 10 + (*s - '0');
        if (v > 100000)
            v = 100000;
        s++;
    }
    while (*s == ' ' || *s == '\t')
        s++;
    if (!any || *s)
        return 0;
    *out = neg ? -v : v;
    return 1;
}

static int ac_parse_bool(const char *s, int def) {
    if (ac_streq(s, "on") || ac_streq(s, "yes") || ac_streq(s, "true") ||
        ac_streq(s, "1"))
        return 1;
    if (ac_streq(s, "off") || ac_streq(s, "no") || ac_streq(s, "false") ||
        ac_streq(s, "0"))
        return 0;
    return def;
}

static void audio_conf_defaults(struct audio_conf *c) {
    c->enabled = 1;
    c->volume = 65;
    c->muted = 0;
    c->startup_sound = 1;
    c->startup_builtin = 1;
    ac_copy(c->startup_file, sizeof(c->startup_file), "startup.wav");
}

/* Каталог пользователя: /home/<user>, для root - /tmp. */
static int audio_home_dir(char *out, int cap) {
    char user[40];
    int n = abi_whoami(user, sizeof(user));
    if (n <= 0)
        return 0;
    user[sizeof(user) - 1] = 0;
    if (ac_streq(user, "root")) {
        ac_copy(out, cap, "/tmp");
        return 1;
    }
    ac_copy(out, cap, "/home/");
    {
        int l = 0;
        while (out[l])
            l++;
        if (l + (int)sizeof(user) < cap) {
            ac_copy(out + l, cap - l, user);
            return 1;
        }
    }
    return 0;
}

/* Путь к личному конфигу пользователя. */
static int audio_conf_path(char *out, int cap) {
    char user[40];
    int n = abi_whoami(user, sizeof(user));
    if (n <= 0)
        return 0;
    user[sizeof(user) - 1] = 0;
    if (ac_streq(user, "root")) {
        ac_copy(out, cap, "/etc/audio.conf");
        return 1;
    }
    ac_copy(out, cap, "/home/");
    {
        int l = 0;
        while (out[l])
            l++;
        if (l + (int)sizeof(user) + 12 < cap) {
            ac_copy(out + l, cap - l, user);
            l = 0;
            while (out[l])
                l++;
            ac_copy(out + l, cap - l, "/audio.conf");
            return 1;
        }
    }
    return 0;
}

static int audio_conf_read_file(const char *path, char *buf, int cap) {
    int fd = (int)abi_open(path, O_RDONLY);
    long n;
    if (fd < 0)
        return -1;
    n = abi_read(fd, buf, (unsigned long)(cap - 1));
    abi_close(fd);
    if (n < 0)
        return -1;
    if (n >= cap)
        n = cap - 1;
    buf[n] = 0;
    return (int)n;
}

static void audio_conf_parse(struct audio_conf *c, char *text) {
    char *line = text;
    while (line && *line) {
        char *end = line;
        char *eq;
        char saved;
        while (*end && *end != '\n')
            end++;
        saved = *end;
        *end = 0;
        {
            char *s = ac_trim(line);
            if (*s && *s != '#' && *s != ';') {
                eq = s;
                while (*eq && *eq != '=')
                    eq++;
                if (*eq == '=') {
                    char *key, *val;
                    *eq = 0;
                    key = ac_trim(s);
                    val = ac_trim(eq + 1);
                    if (val[0] == '"' && val[1]) {
                        int l = 0;
                        while (val[l])
                            l++;
                        if (l > 1 && val[l - 1] == '"') {
                            val[l - 1] = 0;
                            val++;
                        }
                    }
                    if (ac_streq(key, "audio.enabled"))
                        c->enabled = ac_parse_bool(val, c->enabled);
                    else if (ac_streq(key, "audio.volume")) {
                        int v;
                        if (ac_parse_int(val, &v)) {
                            if (v < 0) v = 0;
                            if (v > 100) v = 100;
                            c->volume = v;
                        }
                    } else if (ac_streq(key, "audio.muted"))
                        c->muted = ac_parse_bool(val, c->muted);
                    else if (ac_streq(key, "audio.startup_sound"))
                        c->startup_sound =
                            ac_parse_bool(val, c->startup_sound);
                    else if (ac_streq(key, "audio.startup_builtin"))
                        c->startup_builtin =
                            ac_parse_bool(val, c->startup_builtin);
                    else if (ac_streq(key, "audio.startup_file"))
                        ac_copy(c->startup_file, sizeof(c->startup_file), val);
                }
            }
        }
        if (!saved)
            break;
        line = end + 1;
    }
}

static int audio_conf_load(struct audio_conf *c) {
    static char buf[AUDIO_CONF_MAX];
    char path[160];
    int n = -1;
    audio_conf_defaults(c);
    if (audio_conf_path(path, sizeof(path))) {
        /* Личный конфиг создаёт сам звук: при первом запуске пишем
         * значения по умолчанию в ~/audio.conf. */
        static int seeded;
        if (!seeded) {
            seeded = 1;
            personal_conf_ensure(path, VITA_DEFAULT_AUDIO_CONF);
        }
        n = audio_conf_read_file(path, buf, sizeof(buf));
    }
    if (n <= 0)
        n = audio_conf_read_file("/etc/audio.conf", buf, sizeof(buf));
    if (n > 0)
        audio_conf_parse(c, buf);
    return n > 0;
}

/* Строковые помощники для сохранения конфига без libc. */
static int ac_append_str(char *out, int n, int cap, const char *s) {
    while (s && *s && n < cap - 1)
        out[n++] = *s++;
    out[n] = 0;
    return n;
}

static int ac_append_int(char *out, int n, int cap, int v) {
    char tmp[16];
    int k = 0;
    if (v < 0) {
        if (n < cap - 1) out[n++] = '-';
        v = -v;
    }
    if (v == 0)
        tmp[k++] = '0';
    while (v > 0 && k < (int)sizeof(tmp)) {
        tmp[k++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (k > 0 && n < cap - 1)
        out[n++] = tmp[--k];
    out[n] = 0;
    return n;
}

static int audio_conf_save(const struct audio_conf *c) {
    static char out[1024];
    char path[160];
    int n = 0, fd;
    long w;
    if (!audio_conf_path(path, sizeof(path)))
        return 0;
    n = ac_append_str(out, n, sizeof(out),
                      "# VitaminOS26 audio settings (edited by `audio` or Files)\n");
    n = ac_append_str(out, n, sizeof(out), "audio.enabled = ");
    n = ac_append_str(out, n, sizeof(out), c->enabled ? "on\n" : "off\n");
    n = ac_append_str(out, n, sizeof(out), "audio.volume = ");
    n = ac_append_int(out, n, sizeof(out), c->volume);
    n = ac_append_str(out, n, sizeof(out), "\n");
    n = ac_append_str(out, n, sizeof(out), "audio.muted = ");
    n = ac_append_str(out, n, sizeof(out), c->muted ? "on\n" : "off\n");
    n = ac_append_str(out, n, sizeof(out), "audio.startup_sound = ");
    n = ac_append_str(out, n, sizeof(out), c->startup_sound ? "on\n" : "off\n");
    n = ac_append_str(out, n, sizeof(out), "audio.startup_builtin = ");
    n = ac_append_str(out, n, sizeof(out), c->startup_builtin ? "on\n" : "off\n");
    n = ac_append_str(out, n, sizeof(out), "audio.startup_file = ");
    n = ac_append_str(out, n, sizeof(out), c->startup_file);
    n = ac_append_str(out, n, sizeof(out), "\n");
    fd = (int)abi_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return 0;
    w = abi_write(fd, out, (unsigned long)n);
    abi_close(fd);
    return w == n;
}

/* ─── Потоковый WAV-плеер с ресемплингом в 48000 stereo s16le ───────────── */

struct wav_stream {
    int fd;
    unsigned int rate;
    int channels;
    int bits;
    unsigned long long data_off;
    unsigned long long data_size;
    unsigned long long data_pos;
    unsigned long long total_frames;
    unsigned long long total_out;
    unsigned long long out_done;
    unsigned long long step_q32;
    unsigned long long phase_q32;
    int have_a;
    int have_b;
    short a_l, a_r, b_l, b_r;
    unsigned char inbuf[2048];
    unsigned int inpos, inlen;
};

static unsigned int wav_u32(const unsigned char *p) {
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}
static unsigned int wav_u16(const unsigned char *p) {
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static int wav_read_src(struct wav_stream *w, short *l, short *r) {
    unsigned char b[4];
    unsigned int frame_bytes = (unsigned int)w->channels *
                               (unsigned int)(w->bits / 8);
    unsigned long long rem;
    unsigned int want, k;
    long n;
    if (w->inpos + frame_bytes > w->inlen) {
        if (w->data_pos + frame_bytes > w->data_size)
            return 0;
        rem = w->data_size - w->data_pos;
        want = rem < sizeof(w->inbuf) ? (unsigned int)rem
                                      : (unsigned int)sizeof(w->inbuf);
        n = abi_read(w->fd, w->inbuf, (unsigned long)want);
        if (n < (long)frame_bytes)
            return 0;
        w->inpos = 0;
        w->inlen = (unsigned int)n;
        if (w->inlen < frame_bytes)
            return 0;
    }
    for (k = 0; k < frame_bytes; k++)
        b[k] = w->inbuf[w->inpos + k];
    w->inpos += frame_bytes;
    if (w->bits == 16) {
        short lv = (short)((unsigned short)wav_u16(b));
        short rv = w->channels == 2
                       ? (short)((unsigned short)wav_u16(b + 2))
                       : lv;
        *l = lv;
        *r = rv;
    } else {
        int lv = ((int)b[0] - 128) << 8;
        int rv = w->channels == 2 ? (((int)b[1] - 128) << 8) : lv;
        *l = (short)lv;
        *r = (short)rv;
    }
    w->data_pos += frame_bytes;
    return 1;
}

static int wav_open(const char *path, struct wav_stream *w) {
    unsigned char hdr[12];
    unsigned char ch[8];
    unsigned char fmt[40];
    unsigned long long file_size, pos;
    int fmt_ok = 0, data_ok = 0;
    int n;
    unsigned int tag = 0, chans = 0, rate = 0, bits = 0;
    for (n = 0; n < (int)sizeof(*w); n++)
        ((unsigned char *)w)[n] = 0;
    w->fd = -1;
    {
        int fd = (int)abi_open(path, O_RDONLY);
        if (fd < 0)
            return 0;
        w->fd = fd;
    }
    if (abi_read(w->fd, hdr, 12) != 12 ||
        (hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F') ||
        (hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E')) {
        abi_close(w->fd);
        w->fd = -1;
        return 0;
    }
    file_size = (unsigned long long)abi_seek(w->fd, 0, SEEK_END);
    abi_seek(w->fd, 12, SEEK_SET);
    pos = 12;
    while (pos + 8 <= file_size) {
        unsigned int size;
        if (abi_read(w->fd, ch, 8) != 8)
            break;
        size = wav_u32(ch + 4);
        pos = (unsigned long long)abi_seek(w->fd, 0, SEEK_CUR);
        if (ch[0] == 'f' && ch[1] == 'm' && ch[2] == 't' && ch[3] == ' ') {
            int want = (int)(size < sizeof(fmt) ? size : sizeof(fmt));
            if (want < 16)
                break;
            if (abi_read(w->fd, fmt, (unsigned long)want) != want)
                break;
            tag = wav_u16(fmt);
            chans = wav_u16(fmt + 2);
            rate = wav_u32(fmt + 4);
            bits = wav_u16(fmt + 14);
            if (tag == 1 && (chans == 1 || chans == 2) &&
                (bits == 8 || bits == 16) && rate >= 1000 && rate <= 192000)
                fmt_ok = 1;
            pos += size + (size & 1);
            abi_seek(w->fd, (long)pos, SEEK_SET);
        } else if (ch[0] == 'd' && ch[1] == 'a' && ch[2] == 't' &&
                   ch[3] == 'a') {
            if (!fmt_ok)
                break;
            w->data_off = pos;
            w->data_size = size;
            if (w->data_off >= file_size)
                w->data_size = 0;
            else if (w->data_off + w->data_size > file_size)
                w->data_size = file_size - w->data_off;
            w->rate = rate;
            w->channels = (int)chans;
            w->bits = (int)bits;
            data_ok = 1;
            break;
        } else {
            pos += size + (size & 1);
            abi_seek(w->fd, (long)pos, SEEK_SET);
        }
    }
    if (!data_ok) {
        abi_close(w->fd);
        w->fd = -1;
        return 0;
    }
    w->total_frames = w->data_size /
                      ((unsigned long long)w->channels * (w->bits / 8));
    w->data_size = w->total_frames *
                   ((unsigned long long)w->channels * (w->bits / 8));
    w->total_out = (w->total_frames * 48000ULL) / w->rate;
    if (w->total_out == 0) {
        abi_close(w->fd);
        w->fd = -1;
        return 0;
    }
    w->step_q32 = ((unsigned long long)w->rate << 32) / 48000ULL;
    w->phase_q32 = 0;
    w->data_pos = 0;
    w->out_done = 0;
    w->have_a = 0;
    w->have_b = 0;
    w->inpos = 0;
    w->inlen = 0;
    abi_seek(w->fd, (long)w->data_off, SEEK_SET);
    return 1;
}

static void wav_close(struct wav_stream *w) {
    if (w->fd >= 0)
        abi_close(w->fd);
    w->fd = -1;
}

/* Перематывает поток на кадр выходного 48-кГц сигнала. */
static void wav_seek_48k(struct wav_stream *w, unsigned long long out_frame) {
    unsigned int frame_bytes;
    unsigned long long step_pos, src_idx;
    if (!w || w->fd < 0)
        return;
    if (out_frame > w->total_out)
        out_frame = w->total_out;
    w->inpos = 0;
    w->inlen = 0;
    w->have_a = 0;
    w->have_b = 0;
    w->phase_q32 = 0;
    w->out_done = out_frame;
    if (out_frame >= w->total_out) {
        w->out_done = w->total_out;
        return;
    }
    frame_bytes = (unsigned int)w->channels * (unsigned int)(w->bits / 8);
    step_pos = out_frame * w->step_q32;
    src_idx = step_pos >> 32;
    if (src_idx >= w->total_frames) {
        w->out_done = w->total_out;
        return;
    }
    w->data_pos = src_idx * (unsigned long long)frame_bytes;
    w->phase_q32 = step_pos & 0xFFFFFFFFULL;
    abi_seek(w->fd, (long)(w->data_off + w->data_pos), SEEK_SET);
}

/* Заполняет frames стерео-кадров 48 кГц; после конца файла пишет тишину. */
static void wav_read_48k(struct wav_stream *w, short *out, int frames) {
    int i;
    for (i = 0; i < frames; i++) {
        if (w->out_done >= w->total_out) {
            out[i * 2] = 0;
            out[i * 2 + 1] = 0;
            continue;
        }
        if (!w->have_a) {
            if (!wav_read_src(w, &w->a_l, &w->a_r)) {
                w->out_done = w->total_out;
                out[i * 2] = 0;
                out[i * 2 + 1] = 0;
                continue;
            }
            w->have_a = 1;
        }
        if (!w->have_b) {
            if (!wav_read_src(w, &w->b_l, &w->b_r)) {
                w->b_l = w->a_l;
                w->b_r = w->a_r;
            }
            w->have_b = 1;
        }
        {
            long long frac = (long long)(w->phase_q32 >> 16);
            long long dl = (long long)w->b_l - (long long)w->a_l;
            long long dr = (long long)w->b_r - (long long)w->a_r;
            int l = (int)((long long)w->a_l + (dl * frac) / 65536);
            int r = (int)((long long)w->a_r + (dr * frac) / 65536);
            if (l > 32767) l = 32767;
            if (l < -32768) l = -32768;
            if (r > 32767) r = 32767;
            if (r < -32768) r = -32768;
            out[i * 2] = (short)l;
            out[i * 2 + 1] = (short)r;
        }
        w->out_done++;
        w->phase_q32 += w->step_q32;
        while (w->phase_q32 >= (1ULL << 32)) {
            w->phase_q32 -= (1ULL << 32);
            w->a_l = w->b_l;
            w->a_r = w->b_r;
            w->have_a = 1;
            if (!wav_read_src(w, &w->b_l, &w->b_r)) {
                w->b_l = w->a_l;
                w->b_r = w->a_r;
            }
            w->have_b = 1;
        }
    }
}

#endif /* VITA_AUDIO_H */
