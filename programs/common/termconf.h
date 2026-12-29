/* programs/common/termconf.h — личный конфиг терминала (/bin/term).
 *
 * Терминал независим от общего конфига графического окружения: он читает
 * только свой файл в домашнем каталоге пользователя:
 *   root   -> /root/term.conf
 *   другие -> /home/<user>/term.conf
 *
 * Формат строк `key = value`, комментарии начинаются с `#` или `;`.
 * Если файла нет, используются встроенные значения по умолчанию;
 * /etc/term.conf и gfx.conf терминалом не читаются.
 */

#ifndef VITA_TERMCONF_H
#define VITA_TERMCONF_H

#include "vitauser.h"
#include "personalconf.h"
#include "conf_defaults.h"

#define TERM_CONF_MAX 4096

#define TERM_DEFAULT_WINDOW_W 760
#define TERM_DEFAULT_WINDOW_H 540
#define TERM_DEFAULT_SCROLL_LINES 4096
#define TERM_DEFAULT_WHEEL_LINES 3

#define TERM_MIN_WINDOW_W 240
#define TERM_MAX_WINDOW_W 1280
#define TERM_MIN_WINDOW_H 160
#define TERM_MAX_WINDOW_H 800
#define TERM_MIN_SCROLL_LINES 64
#define TERM_MAX_SCROLL_LINES 4096
#define TERM_MIN_WHEEL_LINES 1
#define TERM_MAX_WHEEL_LINES 50

struct term_config {
    int window_w;
    int window_h;
    int scroll_lines;
    int wheel_lines;
};

static struct term_config term_cfg = {
    TERM_DEFAULT_WINDOW_W,
    TERM_DEFAULT_WINDOW_H,
    TERM_DEFAULT_SCROLL_LINES,
    TERM_DEFAULT_WHEEL_LINES
};

static void term_conf_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int term_conf_streq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static char *term_conf_trim_left(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static void term_conf_trim_right(char *s) {
    int n = 0;
    while (s[n])
        n++;
    while (n > 0) {
        char c = s[n - 1];
        if (c != ' ' && c != '\t' && c != '\r')
            break;
        s[--n] = 0;
    }
}

static int term_conf_parse_int(const char *s, int fallback) {
    int v = 0, any = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        any = 1;
        s++;
    }
    return any ? v : fallback;
}

static int term_conf_clamp(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void term_conf_apply(const char *key, const char *value) {
    if (term_conf_streq(key, "window.width"))
        term_cfg.window_w = term_conf_parse_int(value, term_cfg.window_w);
    else if (term_conf_streq(key, "window.height"))
        term_cfg.window_h = term_conf_parse_int(value, term_cfg.window_h);
    else if (term_conf_streq(key, "scrollback.lines"))
        term_cfg.scroll_lines = term_conf_parse_int(value, term_cfg.scroll_lines);
    else if (term_conf_streq(key, "scrollback.wheel_lines"))
        term_cfg.wheel_lines = term_conf_parse_int(value, term_cfg.wheel_lines);
}

static int term_conf_path(char *out, int cap) {
    char user[40];
    int n = abi_whoami(user, sizeof user);
    if (n <= 0 || !user[0])
        return 0;
    user[sizeof user - 1] = 0;
    if (abi_getuid() == 0 || term_conf_streq(user, "root")) {
        term_conf_copy(out, cap, "/root/term.conf");
        return 1;
    }
    term_conf_copy(out, cap, "/home/");
    {
        int l = 0;
        while (out[l] && l < cap - 1)
            l++;
        for (int i = 0; user[i] && l < cap - 1; i++)
            out[l++] = user[i];
        const char *tail = "/term.conf";
        for (int i = 0; tail[i] && l < cap - 1; i++)
            out[l++] = tail[i];
        out[l] = 0;
    }
    return 1;
}

static void term_conf_load(void) {
    static char buf[TERM_CONF_MAX];
    char path[128];
    int n;

    term_cfg.window_w = TERM_DEFAULT_WINDOW_W;
    term_cfg.window_h = TERM_DEFAULT_WINDOW_H;
    term_cfg.scroll_lines = TERM_DEFAULT_SCROLL_LINES;
    term_cfg.wheel_lines = TERM_DEFAULT_WHEEL_LINES;

    if (!term_conf_path(path, sizeof path))
        return;
    /* Личный конфиг создаёт сам терминал: при первом запуске пишем
     * встроенные значения по умолчанию в ~/term.conf. */
    {
        static int seeded;
        if (!seeded) {
            seeded = 1;
            personal_conf_ensure(path, VITA_DEFAULT_TERM_CONF);
        }
    }
    n = abi_vfs_read(path, buf, sizeof(buf) - 1);
    if (n <= 0)
        return;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    buf[n] = 0;
    {
        char *line = buf;
        while (*line) {
            char *end = line;
            char saved;
            while (*end && *end != '\n' && *end != '\r')
                end++;
            saved = *end;
            *end = 0;
            {
                char *text = term_conf_trim_left(line);
                term_conf_trim_right(text);
                if (*text && *text != '#' && *text != ';') {
                    char *eq = text;
                    while (*eq && *eq != '=')
                        eq++;
                    if (*eq == '=') {
                        char *key, *value;
                        *eq = 0;
                        key = term_conf_trim_left(text);
                        term_conf_trim_right(key);
                        value = term_conf_trim_left(eq + 1);
                        term_conf_trim_right(value);
                        if (*key)
                            term_conf_apply(key, value);
                    }
                }
            }
            if (!saved)
                break;
            line = end + 1;
            if (saved == '\r' && *line == '\n')
                line++;
        }
    }

    term_cfg.window_w = term_conf_clamp(term_cfg.window_w,
                                        TERM_MIN_WINDOW_W, TERM_MAX_WINDOW_W);
    term_cfg.window_h = term_conf_clamp(term_cfg.window_h,
                                        TERM_MIN_WINDOW_H, TERM_MAX_WINDOW_H);
    term_cfg.scroll_lines = term_conf_clamp(term_cfg.scroll_lines,
                                            TERM_MIN_SCROLL_LINES,
                                            TERM_MAX_SCROLL_LINES);
    term_cfg.wheel_lines = term_conf_clamp(term_cfg.wheel_lines,
                                           TERM_MIN_WHEEL_LINES,
                                           TERM_MAX_WHEEL_LINES);
}

#endif /* VITA_TERMCONF_H */
