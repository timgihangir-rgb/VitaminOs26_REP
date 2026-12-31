/* programs/common/openwith.h — механизм «Открыть с помощью».
 *
 * Программы, у которых в DESK_APPS стоит DESK_APP_FLAG_OPENABLE, умеют
 * отвечать на `exe --can-open <path>`: код возврата 0 — файл можно открыть,
 * иначе — нельзя. Выбор программы, запоминание расширения в
 * ~/.openwith.conf и запуск окна выбора (/bin/openwith) собраны здесь,
 * чтобы Files и WM работали одинаково.
 */

#ifndef VITA_OPENWITH_H
#define VITA_OPENWITH_H

#include "gfx.h"
#include "vitauser.h"
#include "desk.h"

#define OW_MAX_CANDIDATES 8
#define OW_CONF_MAX       2048
#define OW_PATH_MAX       256

#define OW_RESULT_NONE    0
#define OW_RESULT_DECIDED 1
#define OW_RESULT_CHOOSE  2

static int ow_slen(const char *s) {
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static char ow_lower_ch(char c) {
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static void ow_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static void ow_append(char *dst, int cap, const char *src) {
    int n = ow_slen(dst);
    int i = 0;
    if (n >= cap - 1 || !src)
        return;
    while (src[i] && n < cap - 1)
        dst[n++] = src[i++];
    dst[n] = 0;
}

static int ow_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (ow_lower_ch(*a) != ow_lower_ch(*b))
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static void ow_path_ext(const char *path, char *out, int cap) {
    const char *base = path;
    const char *dot = 0;
    const char *p;
    int n = 0;
    if (!out || cap <= 0)
        return;
    out[0] = 0;
    if (!path)
        return;
    for (p = path; *p; p++) {
        if (*p == '/')
            base = p + 1;
    }
    for (p = base; *p; p++) {
        if (*p == '.')
            dot = p;
    }
    if (!dot || dot == base)
        return;
    for (p = dot; *p && n < cap - 1; p++)
        out[n++] = ow_lower_ch(*p);
    out[n] = 0;
}

/* Нормализует расширение к виду ".ext" без учёта регистра. */
static void ow_norm_ext(const char *in, char *out, int cap) {
    int n = 0;
    if (!out || cap <= 0)
        return;
    out[0] = 0;
    if (!in)
        return;
    while (*in == ' ' || *in == '\t')
        in++;
    if (*in == '.')
        in++;
    if (!*in)
        return;
    if (cap < 2)
        return;
    out[n++] = '.';
    while (*in && *in != ' ' && *in != '\t' && *in != '\r' &&
           *in != '\n' && *in != '=' && n < cap - 1)
        out[n++] = ow_lower_ch(*in++);
    out[n] = 0;
}

static int ow_path_has_ext(const char *path, const char *ext) {
    char have[16];
    char want[16];
    ow_path_ext(path, have, sizeof(have));
    ow_norm_ext(ext, want, sizeof(want));
    return have[0] && want[0] && ow_eq_ci(have, want);
}

static int ow_is_image_path(const char *path) {
    return ow_path_has_ext(path, ".bmp") ||
           ow_path_has_ext(path, ".png") ||
           ow_path_has_ext(path, ".jpg") ||
           ow_path_has_ext(path, ".jpeg");
}

static int ow_is_audio_path(const char *path) {
    return ow_path_has_ext(path, ".wav");
}

static int ow_is_text_path(const char *path) {
    static const char *exts[] = {
        ".txt", ".md", ".markdown", ".log", ".conf", ".cfg", ".ini",
        ".c", ".h", ".rs", ".sh", ".py", ".json", ".xml", ".csv",
        ".yaml", ".yml", ".toml", ".asm", ".inc", ".ld", ".s",
        ".js", ".css", ".html", ".htm", ".vita", ".patch", ".mk"
    };
    int i;
    for (i = 0; i < (int)(sizeof(exts) / sizeof(exts[0])); i++)
        if (ow_path_has_ext(path, exts[i]))
            return 1;
    return 0;
}

static int ow_config_path(char *out, int cap) {
    char user[40];
    int n = abi_whoami(user, sizeof(user));
    if (n <= 0 || !user[0])
        return 0;
    user[sizeof(user) - 1] = 0;
    if (ow_eq_ci(user, "root")) {
        ow_copy(out, cap, "/root/.openwith.conf");
        return 1;
    }
    ow_copy(out, cap, "/home/");
    ow_append(out, cap, user);
    ow_append(out, cap, "/.openwith.conf");
    return 1;
}

static int ow_read_text(const char *path, char *buf, int cap) {
    int fd;
    long n;
    if (!buf || cap <= 0)
        return -1;
    fd = (int)abi_open(path, O_RDONLY);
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

static char *ow_trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    e = s;
    while (*e)
        e++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' ||
                     e[-1] == '\r' || e[-1] == '\n'))
        e--;
    *e = 0;
    return s;
}

static int ow_line_matches_ext(const char *line, int len, const char *want) {
    char key[32];
    char norm[32];
    int n = 0, i;
    while (n < len && (line[n] == ' ' || line[n] == '\t'))
        n++;
    if (n >= len || line[n] == '#' || line[n] == ';')
        return 0;
    for (i = n; i < len && line[i] != '='; i++)
        ;
    if (i >= len)
        return 0;
    {
        char raw[32];
        int rn = 0, j = n;
        while (j < i && rn < (int)sizeof(raw) - 1) {
            char c = line[j++];
            if (c != '\r' && c != '\n')
                raw[rn++] = c;
        }
        raw[rn] = 0;
        n = 0;
        {
            char *t = ow_trim(raw);
            while (t[n] && n < (int)sizeof(key) - 1) {
                key[n] = t[n];
                n++;
            }
            key[n] = 0;
        }
    }
    ow_norm_ext(key, norm, sizeof(norm));
    return norm[0] && ow_eq_ci(norm, want);
}

static int ow_conf_lookup(const char *ext, char *exe_out, int exe_cap) {
    static char buf[OW_CONF_MAX];
    char path[128];
    char want[16];
    int n, pos;
    if (!exe_out || exe_cap <= 0)
        return 0;
    exe_out[0] = 0;
    ow_norm_ext(ext, want, sizeof(want));
    if (!want[0] || !ow_config_path(path, sizeof(path)))
        return 0;
    n = ow_read_text(path, buf, sizeof(buf));
    if (n <= 0)
        return 0;
    pos = 0;
    while (pos < n) {
        int start = pos;
        int end;
        while (pos < n && buf[pos] != '\n')
            pos++;
        end = pos;
        if (pos < n && buf[pos] == '\n')
            pos++;
        if (ow_line_matches_ext(buf + start, end - start, want)) {
            int eq = start;
            const char *v;
            char val[64];
            int vn = 0;
            while (eq < end && buf[eq] != '=')
                eq++;
            if (eq >= end)
                continue;
            v = buf + eq + 1;
            while (v < buf + end && (*v == ' ' || *v == '\t'))
                v++;
            while (v < buf + end && *v != '\r' && *v != '\n' &&
                   *v != ' ' && *v != '\t' && vn < (int)sizeof(val) - 1)
                val[vn++] = *v++;
            val[vn] = 0;
            if (val[0]) {
                ow_copy(exe_out, exe_cap, val);
                return 1;
            }
        }
    }
    return 0;
}

static int ow_conf_save(const char *ext, const char *exe) {
    static char old[OW_CONF_MAX];
    static char out[OW_CONF_MAX];
    char path[128];
    char want[16];
    int n, pos, o = 0, fd;
    long wr;
    if (!ext || !exe || !exe[0])
        return -1;
    ow_norm_ext(ext, want, sizeof(want));
    if (!want[0] || !ow_config_path(path, sizeof(path)))
        return -1;
    n = ow_read_text(path, old, sizeof(old));
    if (n < 0)
        old[0] = 0;
    pos = 0;
    while (old[pos]) {
        int start = pos;
        int end;
        int k;
        while (old[pos] && old[pos] != '\n')
            pos++;
        end = pos;
        if (old[pos] == '\n')
            pos++;
        if (ow_line_matches_ext(old + start, end - start, want))
            continue;
        for (k = start; k < end && o < (int)sizeof(out) - 2; k++) {
            if (old[k] != '\r')
                out[o++] = old[k];
        }
        if (o < (int)sizeof(out) - 2)
            out[o++] = '\n';
    }
    {
        const char *p = want;
        while (*p && o < (int)sizeof(out) - 2)
            out[o++] = *p++;
        if (o < (int)sizeof(out) - 2)
            out[o++] = ' ';
        if (o < (int)sizeof(out) - 2)
            out[o++] = '=';
        if (o < (int)sizeof(out) - 2)
            out[o++] = ' ';
        p = exe;
        while (*p && o < (int)sizeof(out) - 2)
            out[o++] = *p++;
        if (o < (int)sizeof(out) - 1)
            out[o++] = '\n';
    }
    out[o] = 0;
    fd = (int)abi_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return -1;
    wr = abi_write(fd, out, (unsigned long)o);
    abi_close(fd);
    return wr == o ? 0 : -1;
}

static int ow_app_openable(int idx) {
    if (idx < 0 || idx >= DESK_APP_COUNT)
        return 0;
    return (desk_apps[idx].flags & DESK_APP_FLAG_OPENABLE) != 0;
}

static int ow_poll_candidates(const char *path, int *out, int max) {
    int i, n = 0;
    if (!path || !path[0])
        return 0;
    for (i = 0; i < DESK_APP_COUNT && n < max; i++) {
        const char *args[4];
        int pid, code;
        if (!ow_app_openable(i) || !desk_app_available(i))
            continue;
        args[0] = desk_apps[i].exe;
        args[1] = "--can-open";
        args[2] = path;
        args[3] = 0;
        pid = abi_exec(desk_apps[i].exe, 3, args);
        if (pid <= 0)
            continue;
        code = abi_wait((unsigned int)pid);
        if (code == 0)
            out[n++] = i;
    }
    return n;
}

/* Решает, как открыть файл:
 *   OW_RESULT_NONE    — ни одна программа не подходит (вызывающий делает
 *                       прежний fallback);
 *   OW_RESULT_DECIDED — открыть app_out (запомненный выбор или единственный
 *                       кандидат) сразу;
 *   OW_RESULT_CHOOSE  — показать /bin/openwith со списком candidates_out. */
static int ow_decide(const char *path, int *app_out, int *cands_out,
                     int *count_out) {
    char ext[16];
    char exe[64];
    int cands[OW_MAX_CANDIDATES];
    int count, i;
    if (app_out)
        *app_out = -1;
    if (count_out)
        *count_out = 0;
    if (!path || !path[0])
        return OW_RESULT_NONE;
    ow_path_ext(path, ext, sizeof(ext));
    if (ext[0] && ow_conf_lookup(ext, exe, sizeof(exe))) {
        int idx = desk_app_index_by_exe(exe);
        if (idx >= 0 && ow_app_openable(idx) &&
            desk_app_available(idx)) {
            if (app_out)
                *app_out = idx;
            return OW_RESULT_DECIDED;
        }
    }
    count = ow_poll_candidates(path, cands, OW_MAX_CANDIDATES);
    if (count_out)
        *count_out = count;
    if (cands_out)
        for (i = 0; i < count; i++)
            cands_out[i] = cands[i];
    if (count == 0)
        return OW_RESULT_NONE;
    if (count == 1) {
        if (app_out)
            *app_out = cands[0];
        return OW_RESULT_DECIDED;
    }
    return OW_RESULT_CHOOSE;
}

/* Просит WM создать окно приложения и запускает его с путём к файлу.
 * Используется из /bin/openwith, когда пользователь выбрал программу. */
static int ow_launch_via_wm(const char *exe, const char *path) {
    unsigned int req;
    unsigned long long deadline;
    int i, slot;
    char slot_buf[4];
    const char *args[4];
    if (!exe || !exe[0] || UI->magic != UI_MAGIC)
        return 0;
    for (i = 0; exe[i] && i < UI_OPEN_EXE_MAX - 1; i++)
        UI->open_exe[i] = exe[i];
    UI->open_exe[i] = 0;
    UI->open_path[0] = 0;
    UI->open_kind = UI_OPEN_APP;
    req = UI->open_req + 1;
    UI->open_req = req;
    deadline = abi_ticks() + 1000;
    while (UI->open_done != req && abi_ticks() < deadline)
        abi_sleep(abi_ticks() + 1);
    if (UI->open_done != req)
        return 0;
    slot = (int)UI->open_slot;
    if (slot < 0 || slot == (int)0xFFFFFFFFu)
        return 0;
    slot_buf[0] = (char)('0' + (slot % 10));
    slot_buf[1] = 0;
    args[0] = exe;
    args[1] = slot_buf;
    args[2] = path ? path : "";
    args[3] = 0;
    return abi_exec(exe, 3, args) > 0;
}

#endif /* VITA_OPENWITH_H */
