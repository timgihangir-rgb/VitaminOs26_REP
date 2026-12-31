/* programs/common/desktop.h — содержимое рабочего стола и ярлыки.
 *
 * Рабочий стол — обычная папка: /home/<user>/Desktop, для root —
 * /root/Desktop. gfxsrv рисует её содержимое, WM обрабатывает двойной клик,
 * а программа shortcuts создаёт и проверяет файлы *.shortcut.
 *
 * Формат ярлыка (простой текст, его можно править в VITAWM/Files):
 *   title = DOOM
 *   target = /bin/doom
 *   args = /home/user/doom1.wad
 */

#ifndef VITA_DESKTOP_H
#define VITA_DESKTOP_H

#include "desk.h"

#define DESK_MAX_ITEMS 64
#define DESK_ITEM_DIR      1
#define DESK_ITEM_TEXT     2
#define DESK_ITEM_SHORTCUT 3
#define DESK_ITEM_BINARY   4
#define DESK_ITEM_OTHER    5
#define DESK_ITEM_IMAGE    6
#define DESK_ITEM_AUDIO    7

struct desk_item {
    char name[60];       /* имя файла в папке Desktop */
    char label[64];      /* подпись под иконкой */
    char title[64];      /* title из .shortcut */
    char target[160];    /* target из .shortcut */
    char args[160];      /* args из .shortcut */
    int kind;
    int app_index;       /* индекс в DESK_APPS для ярлыка, иначе -1 */
};

static void desk_s_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int desk_s_len(const char *s) {
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static int desk_s_eq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int desk_s_case_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static int desk_ends_with(const char *s, const char *suffix) {
    int ls = desk_s_len(s), lf = desk_s_len(suffix);
    if (lf > ls)
        return 0;
    return desk_s_eq(s + ls - lf, suffix);
}

static int desk_ends_with_ci(const char *s, const char *suffix) {
    int ls = desk_s_len(s), lf = desk_s_len(suffix);
    if (lf > ls)
        return 0;
    return desk_s_case_eq(s + ls - lf, suffix);
}

static int desk_is_image_name(const char *name) {
    return desk_ends_with_ci(name, ".bmp") ||
           desk_ends_with_ci(name, ".png") ||
           desk_ends_with_ci(name, ".jpg") ||
           desk_ends_with_ci(name, ".jpeg");
}

static int desk_is_audio_name(const char *name) {
    return desk_ends_with_ci(name, ".wav");
}

static int desktop_dir_for_user(char *out, int cap) {
    char user[40];
    int n = abi_whoami(user, sizeof(user));
    if (n <= 0 || !user[0])
        return 0;
    user[sizeof(user) - 1] = 0;
    if (desk_s_eq(user, "root")) {
        desk_s_copy(out, cap, "/root/Desktop");
        return 1;
    }
    desk_s_copy(out, cap, "/home/");
    {
        int l = desk_s_len(out);
        desk_s_copy(out + l, cap - l, user);
        l = desk_s_len(out);
        if (l < cap - 1) {
            out[l++] = '/';
            out[l] = 0;
            desk_s_copy(out + l, cap - l, "Desktop");
            return 1;
        }
    }
    return 0;
}

static void desktop_item_path(const struct desk_item *it, char *out, int cap) {
    char dir[160];
    if (!desktop_dir_for_user(dir, sizeof(dir))) {
        out[0] = 0;
        return;
    }
    desk_s_copy(out, cap, dir);
    {
        int l = desk_s_len(out);
        if (l < cap - 1) {
            out[l++] = '/';
            out[l] = 0;
            desk_s_copy(out + l, cap - l, it->name);
        }
    }
}

static char *desktop_trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    e = s;
    while (*e)
        e++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
                     e[-1] == '\n'))
        e--;
    *e = 0;
    return s;
}

static int desktop_read_file(const char *path, char *buf, int cap) {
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

static int desktop_shortcut_parse(const char *path, char *title, int tcap,
                                  char *target, int gcap, char *args, int acap) {
    static char buf[1024];
    int n = desktop_read_file(path, buf, sizeof(buf));
    char *line;
    if (title && tcap > 0) title[0] = 0;
    if (target && gcap > 0) target[0] = 0;
    if (args && acap > 0) args[0] = 0;
    if (n <= 0)
        return 0;
    line = buf;
    while (line && *line) {
        char *end = line;
        char *eq;
        char saved;
        while (*end && *end != '\n')
            end++;
        saved = *end;
        *end = 0;
        {
            char *s = desktop_trim(line);
            if (*s && *s != '#' && *s != ';') {
                eq = s;
                while (*eq && *eq != '=')
                    eq++;
                if (*eq == '=') {
                    char *key, *val;
                    *eq = 0;
                    key = desktop_trim(s);
                    val = desktop_trim(eq + 1);
                    if (val[0] == '"' && val[1]) {
                        int l = desk_s_len(val);
                        if (l > 1 && val[l - 1] == '"') {
                            val[l - 1] = 0;
                            val++;
                        }
                    }
                    if (desk_s_eq(key, "title")) {
                        if (title && tcap > 0)
                            desk_s_copy(title, tcap, val);
                    } else if (desk_s_eq(key, "target")) {
                        if (target && gcap > 0)
                            desk_s_copy(target, gcap, val);
                    } else if (desk_s_eq(key, "args")) {
                        if (args && acap > 0)
                            desk_s_copy(args, acap, val);
                    }
                }
            }
        }
        if (!saved)
            break;
        line = end + 1;
    }
    return target && target[0] != 0;
}

static int desktop_is_text_file(const char *path) {
    unsigned char buf[256];
    int fd = (int)abi_open(path, O_RDONLY);
    long n;
    int i;
    if (fd < 0)
        return 0;
    n = abi_read(fd, buf, sizeof(buf));
    abi_close(fd);
    if (n <= 0)
        return 1;
    for (i = 0; i < (int)n; i++) {
        unsigned char c = buf[i];
        if (c == 0)
            return 0;
        if (c < 0x20 && c != '\t' && c != '\n' && c != '\r' && c != '\f')
            return 0;
        if (c == 0x7F)
            return 0;
    }
    return 1;
}

/* Проверяет цель ярлыка: должна быть зарегистрированным графическим
 * приложением из DESK_APPS, установленным в /bin. Возвращает индекс
 * в desk_apps или -1. */
static int desktop_target_app(const char *target) {
    const char *base;
    const char *p;
    int idx;
    if (!target || !target[0])
        return -1;
    base = target;
    for (p = target; *p; p++)
        if (*p == '/')
            base = p + 1;
    if (base == target) {
        /* голое имя exe: допустимо */
    } else {
        if (!(target[0] == '/' && target[1] == 'b' && target[2] == 'i' &&
              target[3] == 'n' && target[4] == '/'))
            return -1;
    }
    if (!base[0] || base == target + 0 && base[0] == 0)
        return -1;
    idx = desk_app_index_by_exe(base);
    if (idx < 0 || !desk_app_visible(idx))
        return -1;
    return idx;
}

static int desktop_shortcut_write(const char *path, const char *title,
                                  const char *target, const char *args) {
    char buf[512];
    int n = 0;
    int fd;
    long w;
    const char *keys[3];
    const char *vals[3];
    int k;
    keys[0] = "title = "; vals[0] = title && title[0] ? title : "Shortcut";
    keys[1] = "target = "; vals[1] = target ? target : "";
    keys[2] = "args = "; vals[2] = args ? args : "";
    for (k = 0; k < 3; k++) {
        const char *a = keys[k];
        const char *b = vals[k];
        while (*a && n < (int)sizeof(buf) - 2) buf[n++] = *a++;
        while (*b && n < (int)sizeof(buf) - 2) buf[n++] = *b++;
        buf[n++] = '\n';
    }
    buf[n] = 0;
    fd = (int)abi_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return fd;
    w = abi_write(fd, buf, (unsigned long)n);
    abi_close(fd);
    return w == n ? 0 : -1;
}

static int desktop_cmp_items(const struct desk_item *a,
                             const struct desk_item *b) {
    int ad = (a->kind == DESK_ITEM_DIR);
    int bd = (b->kind == DESK_ITEM_DIR);
    int i = 0;
    if (ad != bd)
        return ad ? -1 : 1;
    while (a->label[i] && b->label[i]) {
        char ca = a->label[i], cb = b->label[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return ca < cb ? -1 : 1;
        i++;
    }
    return a->label[i] ? 1 : (b->label[i] ? -1 : 0);
}

static void desktop_item_copy(struct desk_item *dst,
                              const struct desk_item *src) {
    int i;
    for (i = 0; i < 60; i++) dst->name[i] = src->name[i];
    for (i = 0; i < 64; i++) dst->label[i] = src->label[i];
    for (i = 0; i < 64; i++) dst->title[i] = src->title[i];
    for (i = 0; i < 160; i++) dst->target[i] = src->target[i];
    for (i = 0; i < 160; i++) dst->args[i] = src->args[i];
    dst->kind = src->kind;
    dst->app_index = src->app_index;
}

static int desktop_scan(struct desk_item *items, int max, char *dir_out,
                        int dir_cap) {
    static unsigned char ls_buf[128 * 80];
    char dir[160];
    int n, count = 0, i, j;
    if (dir_out && dir_cap > 0)
        dir_out[0] = 0;
    if (!desktop_dir_for_user(dir, sizeof(dir)))
        return 0;
    if (dir_out && dir_cap > 0)
        desk_s_copy(dir_out, dir_cap, dir);
    n = abi_fs(FS_OP_LS, dir, ls_buf, (unsigned long)sizeof(ls_buf));
    if (n <= 0)
        return 0;
    for (i = 0; i < n && count < max; i++) {
        const unsigned char *e = ls_buf + i * 80;
        unsigned int typ = *(const unsigned int *)(e + 0);
        unsigned int nlen = *(const unsigned int *)(e + 8);
        struct desk_item *it = &items[count];
        char path[256];
        int k;
        if (nlen > 59)
            nlen = 59;
        for (k = 0; k < (int)nlen; k++)
            it->name[k] = (char)e[16 + k];
        it->name[nlen] = 0;
        if (!it->name[0] || desk_s_eq(it->name, ".") ||
            desk_s_eq(it->name, ".."))
            continue;
        it->title[0] = 0;
        it->target[0] = 0;
        it->args[0] = 0;
        it->app_index = -1;
        desk_s_copy(it->label, sizeof(it->label), it->name);
        desk_s_copy(path, sizeof(path), dir);
        {
            int l = desk_s_len(path);
            if (l < (int)sizeof(path) - 1) {
                path[l++] = '/';
                path[l] = 0;
                desk_s_copy(path + l, sizeof(path) - l, it->name);
            }
        }
        if (typ == 2) {
            it->kind = DESK_ITEM_DIR;
        } else if (typ == 1) {
            if (desk_ends_with(it->name, ".shortcut")) {
                it->kind = DESK_ITEM_SHORTCUT;
                desktop_shortcut_parse(path, it->title, sizeof(it->title),
                                       it->target, sizeof(it->target),
                                       it->args, sizeof(it->args));
                if (it->title[0]) {
                    desk_s_copy(it->label, sizeof(it->label), it->title);
                } else {
                    int l = desk_s_len(it->name) - 9;
                    if (l < 0) l = 0;
                    if (l >= (int)sizeof(it->label)) l = (int)sizeof(it->label) - 1;
                    for (k = 0; k < l; k++)
                        it->label[k] = it->name[k];
                    it->label[l] = 0;
                }
                it->app_index = desktop_target_app(it->target);
            } else if (desk_is_image_name(it->name)) {
                it->kind = DESK_ITEM_IMAGE;
            } else if (desk_is_audio_name(it->name)) {
                it->kind = DESK_ITEM_AUDIO;
            } else if (desktop_is_text_file(path)) {
                it->kind = DESK_ITEM_TEXT;
            } else {
                it->kind = DESK_ITEM_BINARY;
            }
        } else {
            it->kind = DESK_ITEM_OTHER;
        }
        count++;
    }
    for (i = 1; i < count; i++) {
        struct desk_item key;
        desktop_item_copy(&key, &items[i]);
        j = i - 1;
        while (j >= 0 && desktop_cmp_items(&items[j], &key) > 0) {
            desktop_item_copy(&items[j + 1], &items[j]);
            j--;
        }
        desktop_item_copy(&items[j + 1], &key);
    }
    return count;
}

static int desktop_items_equal(const struct desk_item *a,
                               const struct desk_item *b) {
    return a->kind == b->kind &&
           a->app_index == b->app_index &&
           desk_s_eq(a->name, b->name) &&
           desk_s_eq(a->label, b->label) &&
           desk_s_eq(a->target, b->target) &&
           desk_s_eq(a->args, b->args);
}

/* Прямоугольник иконки index в многоколоночной раскладке. */
static int desktop_item_rect(int idx, int screen_w, int screen_h,
                             int *rx, int *ry, int *rw, int *rh) {
    int work_h = desk_taskbar_y(screen_h);
    int rows = (work_h - DESK_ICON_Y - DESK_ICON_H) / DESK_ICON_PITCH + 1;
    int max_cols, col, row;
    if (rows < 1)
        rows = 1;
    max_cols = (screen_w - DESK_ICON_X) / (DESK_ICON_W + 16);
    if (max_cols < 1)
        max_cols = 1;
    col = idx / rows;
    row = idx % rows;
    if (col >= max_cols)
        return 0;
    *rx = DESK_ICON_X + col * (DESK_ICON_W + 16);
    *ry = desk_icon_y(row);
    *rw = DESK_ICON_W;
    *rh = DESK_ICON_H;
    return 1;
}

static int desktop_hit_item(int count, int x, int y, int screen_w,
                            int screen_h) {
    int i;
    if (!gfx_cfg.show_icons)
        return -1;
    for (i = 0; i < count; i++) {
        int rx, ry, rw, rh;
        if (!desktop_item_rect(i, screen_w, screen_h, &rx, &ry, &rw, &rh))
            continue;
        if (x >= rx && x < rx + rw && y >= ry && y < ry + rh)
            return i;
    }
    return -1;
}

#endif /* VITA_DESKTOP_H */
