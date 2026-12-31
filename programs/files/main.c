/* programs/files/main.c — графический файловый менеджер VitaminOS26.
 *
 * Обычное графическое приложение: рисует в свою поверхность через gfx.h,
 * окно создаёт WM по записи FILES из programs/common/desk.h. Файловые
 * операции идут через единый ABI SYS_FS (abi_fs): ls, mkdir, rmdir, touch,
 * rm, cp, mv, find, ln -s, chmod, chown, cat, echo > / >>.
 *
 * Управление — клавиатура (и мышь: клик по строке, двойной клик — открыть):
 *   Enter        открыть каталог / ярлык как исполняемый / текст в VITAWM
 *   e            открыть ярлык как исполняемый
 *   t            открыть файл как текст в VITAWM
 *   i            открыть файл как изображение в Viewer
 *   z            открыть в терминале
 *   Backspace    в родительский каталог
 *   Up/Down/Home/End/PgUp/PgDn — выбор и прокрутка
 *   r / F5       обновить
 *   n            создать файл (touch)
 *   d / F7       создать каталог (mkdir)
 *   m / F6       переместить/переименовать (mv)
 *   c            копировать (cp)
 *   Delete       удалить файл (rm) или каталог (rmdir)
 *   v            открыть файл (текст — в VITAWM, бинарный — просмотр)
 *   w            перезаписать файл строкой (echo >)
 *   a            дописать строку в файл (echo >>)
 *   f            найти по имени (find)
 *   g            перейти по пути (cd)
 *   l            создать симлинк (ln -s)
 *   p            сменить права (chmod)
 *   o            сменить владельца (chown)
 *   h / F1       справка
 *   q / F10      закрыть окно
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/desktop.h"
#include "../common/openwith.h"

#define FM_MAX_ENTRIES 128
#define FM_MAX_FIND    64
#define FM_PATH_MAX    256
#define FM_NAME_MAX    60
#define FM_FILE_BUF    8192
#define FM_MAX_LINES   512
#define FM_PROMPT_MAX  200

#define ROW_H      18
#define VIEW_ROW_H 16
#define TOP_H      28
#define HDR_H      18
#define STATUS_H   24

/* Типы записей — совпадают с sys_fs в src/syscall.rs. */
#define FT_FILE 1u
#define FT_DIR  2u
#define FT_DEV  3u
#define FT_LINK 4u

/* struct fs_entry, 80 байт: совпадает с USER_FS_ENTRY в src/syscall.rs. */
struct fs_entry {
    unsigned int type;
    unsigned int size;
    unsigned int name_len;
    unsigned int reserved;
    char name[FM_NAME_MAX];
    char pad[4];
};

/* Специальные клавиши (выше любого Unicode codepoint). */
#define K_UP       0x110001u
#define K_DOWN     0x110002u
#define K_LEFT     0x110003u
#define K_RIGHT    0x110004u
#define K_HOME     0x110005u
#define K_END      0x110006u
#define K_PGUP     0x110007u
#define K_PGDN     0x110008u
#define K_DELETE   0x110009u
#define K_INSERT   0x11000Au
#define K_F1       0x110011u
#define K_F5       0x110015u
#define K_F6       0x110016u
#define K_F7       0x110017u
#define K_F10      0x11001Au

/* Режимы окна. */
#define MODE_LIST 0
#define MODE_VIEW 1
#define MODE_FIND 2
#define MODE_HELP 3

/* Режимы строки ввода в статусной строке. */
#define PM_NONE 0
#define PM_TOUCH 1
#define PM_MKDIR 2
#define PM_DELETE 3
#define PM_COPY 4
#define PM_MOVE 5
#define PM_GOTO 6
#define PM_FIND 7
#define PM_WRITE 8
#define PM_APPEND 9
#define PM_SYMLINK_TARGET 10
#define PM_SYMLINK_LINK 11
#define PM_CHMOD 12
#define PM_CHOWN 13

static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;

static int client_w, client_h;
static int list_x, list_y, list_w, list_h;
static int inner_y, visible_rows, view_rows, size_col_x;

static struct fs_entry entries[FM_MAX_ENTRIES];
static int entry_count;
static int selected;
static int scroll_top;

static char cwd[FM_PATH_MAX] = "/";
static char status_msg[180];

static int mode = MODE_LIST;
static int help_prev_mode = MODE_LIST;

static int prompt_mode;
static char prompt_label[64];
static char prompt_buf[FM_PROMPT_MAX];
static int prompt_len;
static int prompt_cursor;
static char prompt_src[FM_PATH_MAX];
static int prompt_src_is_dir;
static char prompt_link_target[FM_PATH_MAX];

static char find_paths[FM_MAX_FIND][FM_PATH_MAX];
static int find_count;
static int find_sel;
static int find_scroll;

static unsigned char file_buf[FM_FILE_BUF];
static int file_len;
static int view_scroll;
static int view_line_count;
static int view_line_off[FM_MAX_LINES];
static char view_name[FM_NAME_MAX];

static int focused;
static int ctrl_down, shift_down, e0_state;
static unsigned int last_mouse_seq;
static unsigned int last_mouse_wheel;
static unsigned int prev_mouse_buttons;
static int click_row = -1;
static unsigned long long click_tick;

static struct fs_entry scratch_entries[FM_MAX_ENTRIES];
static unsigned char find_raw_buf[FM_FILE_BUF];
static char path_tmp[FM_PATH_MAX * 2];
static char path_comps[32][FM_NAME_MAX];

static int utf8_prev(const char *s, int pos);
static int utf8_next(const char *s, int len, int pos);
static char *selected_name(void);
static unsigned int selected_type(void);
static int has_parent_dir(void);
static int parent_row_count(void);
static int list_row_count(void);
static int selected_is_parent(void);
static int make_parent_path(char *out, int cap);
static void status_simple(const char *msg);

/* ─── Контекстное меню ─────────────────────────────────────────────────── */

#define FM_MENU_W      176
#define FM_MENU_ITEM_H 20
#define FM_MENU_SEP_H  8
#define FM_MENU_PAD    4
#define FM_MENU_BTN_W  56

enum {
    ACT_OPEN = 1,
    ACT_OPEN_EXEC,
    ACT_OPEN_TEXT,
    ACT_OPEN_IMAGE,
    ACT_OPEN_TERM,
    ACT_TOUCH,
    ACT_MKDIR,
    ACT_MOVE,
    ACT_COPY,
    ACT_DELETE,
    ACT_WRITE,
    ACT_APPEND,
    ACT_FIND,
    ACT_GOTO,
    ACT_SYMLINK,
    ACT_CHMOD,
    ACT_CHOWN,
    ACT_REFRESH,
    ACT_HELP,
    ACT_CLOSE
};

struct fm_menu_item {
    const char *label;
    int action;
};

static const struct fm_menu_item fm_menu_items[] = {
    { "Open", ACT_OPEN },
    { "Open as Executable", ACT_OPEN_EXEC },
    { "Open as Text", ACT_OPEN_TEXT },
    { "Open as Image", ACT_OPEN_IMAGE },
    { "Open in Terminal", ACT_OPEN_TERM },
    { "New File...", ACT_TOUCH },
    { "New Folder...", ACT_MKDIR },
    { "Rename / Move...", ACT_MOVE },
    { "Copy...", ACT_COPY },
    { "Delete...", ACT_DELETE },
    { "Write Text...", ACT_WRITE },
    { "Append Text...", ACT_APPEND },
    { "-", 0 },
    { "Find...", ACT_FIND },
    { "Go to Path...", ACT_GOTO },
    { "Create Symlink...", ACT_SYMLINK },
    { "Permissions...", ACT_CHMOD },
    { "Owner...", ACT_CHOWN },
    { "-", 0 },
    { "Refresh", ACT_REFRESH },
    { "Help", ACT_HELP },
    { "Close Window", ACT_CLOSE },
};
#define FM_MENU_COUNT ((int)(sizeof(fm_menu_items) / sizeof(fm_menu_items[0])))

static int menu_open;
static int menu_x, menu_y;
static int menu_sel = -1;

/* ─── Строки и пути ────────────────────────────────────────────────────── */

static int fm_strlen(const char *s) {
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static int fm_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int fm_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb)
            return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static void fm_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0)
        return;
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static void fm_append(char *dst, const char *src, int cap) {
    int n = fm_strlen(dst);
    int i = 0;
    if (n >= cap - 1)
        return;
    while (src[i] && n < cap - 1)
        dst[n++] = src[i++];
    dst[n] = 0;
}

static void mem_copy(char *dst, const char *src, int n) {
    int i;
    for (i = 0; i < n; i++)
        dst[i] = src[i];
}

static void mem_move(char *dst, const char *src, int n) {
    int i;
    if (n <= 0)
        return;
    if (dst < src) {
        for (i = 0; i < n; i++)
            dst[i] = src[i];
    } else {
        for (i = n - 1; i >= 0; i--)
            dst[i] = src[i];
    }
}

static void fm_int_str(char *out, unsigned int v, int width, int zero_pad) {
    char tmp[12];
    int n = 0, i;
    while (v > 0 && n < 10) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    if (n == 0)
        tmp[n++] = '0';
    while (n < width) {
        tmp[n] = zero_pad ? '0' : ' ';
        n++;
    }
    for (i = 0; i < n; i++)
        out[i] = tmp[n - 1 - i];
    out[n] = 0;
}

static int normalize_path(const char *base, const char *in, char *out, int cap) {
    char *tmp = path_tmp;
    char (*comps)[FM_NAME_MAX] = path_comps;
    int tl = 0, i, ncomp = 0, c, ol = 0;

    if (!in || !in[0]) {
        fm_copy(out, base, cap);
        return 1;
    }
    if (in[0] == '/') {
        for (i = 0; in[i] && tl < FM_PATH_MAX * 2 - 1; i++)
            tmp[tl++] = in[i];
    } else {
        for (i = 0; base[i] && tl < FM_PATH_MAX * 2 - 1; i++)
            tmp[tl++] = base[i];
        if (tl == 0 || tmp[tl - 1] != '/') {
            if (tl < FM_PATH_MAX * 2 - 1)
                tmp[tl++] = '/';
        }
        for (i = 0; in[i] && tl < FM_PATH_MAX * 2 - 1; i++)
            tmp[tl++] = in[i];
    }
    tmp[tl] = 0;

    i = 0;
    while (tmp[i]) {
        char comp[FM_NAME_MAX];
        int cl = 0;
        while (tmp[i] == '/')
            i++;
        if (!tmp[i])
            break;
        while (tmp[i] && tmp[i] != '/') {
            if (cl < FM_NAME_MAX - 1)
                comp[cl++] = tmp[i];
            i++;
        }
        comp[cl] = 0;
        if (cl == 0 || fm_strcmp(comp, ".") == 0)
            continue;
        if (fm_strcmp(comp, "..") == 0) {
            if (ncomp > 0)
                ncomp--;
            continue;
        }
        if (ncomp >= 32)
            return 0;
        fm_copy(comps[ncomp], comp, FM_NAME_MAX);
        ncomp++;
    }
    if (ncomp == 0) {
        fm_copy(out, "/", cap);
        return 1;
    }
    for (c = 0; c < ncomp; c++) {
        int cl = fm_strlen(comps[c]);
        if (ol + 1 + cl >= cap)
            return 0;
        out[ol++] = '/';
        for (i = 0; i < cl; i++)
            out[ol++] = comps[c][i];
    }
    out[ol] = 0;
    return 1;
}

static int make_path(const char *name, char *out, int cap) {
    return normalize_path(cwd, name, out, cap);
}

/* ─── UTF-8 / CP1251 для вывода ────────────────────────────────────────── */

static unsigned int utf8_next_cp(const unsigned char **pp) {
    const unsigned char *p = *pp;
    unsigned int c = *p++;
    if (c < 0x80) {
        *pp = p;
        return c;
    }
    if (c >= 0xC2 && c <= 0xDF && (p[0] & 0xC0) == 0x80) {
        *pp = p + 1;
        return ((c & 0x1F) << 6) | (p[0] & 0x3F);
    }
    if (c >= 0xE0 && c <= 0xEF && (p[0] & 0xC0) == 0x80 &&
        (p[1] & 0xC0) == 0x80) {
        *pp = p + 2;
        return ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F);
    }
    if (c >= 0xF0 && c <= 0xF4 && (p[0] & 0xC0) == 0x80 &&
        (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *pp = p + 3;
        return ((c & 0x07) << 18) | ((p[0] & 0x3F) << 12) |
               ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    }
    *pp = p;
    return c;
}

static unsigned char cp_to_cp1251(unsigned int cp) {
    if (cp == 0x0401) return 0xA8;
    if (cp == 0x0451) return 0xB8;
    if (cp >= 0x0410 && cp <= 0x042F)
        return (unsigned char)(cp - 0x0410 + 0xC0);
    if (cp >= 0x0430 && cp <= 0x044F)
        return (unsigned char)(cp - 0x0430 + 0xE0);
    if (cp >= 0x20 && cp < 0x7F)
        return (unsigned char)cp;
    if (cp >= 0xA0 && cp <= 0xFF)
        return (unsigned char)cp;
    return '?';
}

static int draw_utf8_n(struct gfx_surface *s, int x, int y, const char *str,
                       int max_cells, unsigned int fg, unsigned int bg) {
    const unsigned char *p = (const unsigned char *)str;
    int cells = 0;
    while (*p && cells < max_cells) {
        unsigned int cp = utf8_next_cp(&p);
        unsigned char ch;
        if (cp < 0x20 || cp == 0x7F)
            ch = ' ';
        else
            ch = cp_to_cp1251(cp);
        s_glyph(s, x + cells * 8, y, ch, fg, bg);
        cells++;
    }
    return cells;
}

static int draw_utf8(struct gfx_surface *s, int x, int y, const char *str,
                     unsigned int fg, unsigned int bg) {
    return draw_utf8_n(s, x, y, str, 4096, fg, bg);
}

static int utf8_cells_n(const char *str, int n) {
    const unsigned char *p = (const unsigned char *)str;
    const unsigned char *end = p + n;
    int cells = 0;
    while (p < end) {
        (void)utf8_next_cp(&p);
        cells++;
    }
    return cells;
}

static void draw_bytes_n(struct gfx_surface *s, int x, int y,
                         const unsigned char *data, int len,
                         int max_cells, unsigned int fg, unsigned int bg) {
    const unsigned char *p = data;
    const unsigned char *end = data + len;
    int cells = 0;
    while (p < end && cells < max_cells) {
        unsigned char b = *p;
        if (b == '\t') {
            int spaces = 4 - (cells % 4);
            while (spaces-- > 0 && cells < max_cells) {
                s_glyph(s, x + cells * 8, y, ' ', fg, bg);
                cells++;
            }
            p++;
            continue;
        }
        if (b == '\r') {
            p++;
            continue;
        }
        if (b < 0x20) {
            s_glyph(s, x + cells * 8, y, '.', fg, bg);
            cells++;
            p++;
            continue;
        }
        {
            unsigned int cp;
            if (b >= 0xC2 && b <= 0xDF && p + 1 < end &&
                (p[1] & 0xC0) == 0x80) {
                cp = ((unsigned int)(b & 0x1F) << 6) | (p[1] & 0x3F);
                p += 2;
            } else if (b >= 0xE0 && b <= 0xEF && p + 2 < end &&
                       (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
                cp = ((unsigned int)(b & 0x0F) << 12) |
                     ((unsigned int)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
                p += 3;
            } else if (b >= 0xF0 && b <= 0xF4 && p + 3 < end &&
                       (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
                       (p[3] & 0xC0) == 0x80) {
                cp = ((unsigned int)(b & 0x07) << 18) |
                     ((unsigned int)(p[1] & 0x3F) << 12) |
                     ((unsigned int)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
                p += 4;
            } else {
                cp = b;
                p++;
            }
            s_glyph(s, x + cells * 8, y, cp_to_cp1251(cp), fg, bg);
            cells++;
        }
    }
}

/* ─── Мелкая графика ───────────────────────────────────────────────────── */

static void draw_sunken(struct gfx_surface *s, int x, int y, int w, int h,
                        unsigned int bg) {
    s_fill(s, x, y, w, h, bg);
    s_hline(s, x, y, w, C_BTN_SHADOW);
    s_vline(s, x, y, h, C_BTN_SHADOW);
    s_hline(s, x, y + h - 1, w, C_WHITE);
    s_vline(s, x + w - 1, y, h, C_WHITE);
}

static void draw_button(struct gfx_surface *s, int x, int y, int w, int h,
                        const char *label, int pressed) {
    int tw = fm_strlen(label) * 8;
    s_fill(s, x, y, w, h, C_BTN_FACE);
    if (pressed) {
        s_hline(s, x, y, w, C_BTN_DARK);
        s_vline(s, x, y, h, C_BTN_DARK);
        s_hline(s, x, y + h - 1, w, C_WHITE);
        s_vline(s, x + w - 1, y, h, C_WHITE);
    } else {
        s_hline(s, x, y, w, C_WHITE);
        s_vline(s, x, y, h, C_WHITE);
        s_hline(s, x, y + h - 1, w, C_BTN_SHADOW);
        s_vline(s, x + w - 1, y, h, C_BTN_SHADOW);
    }
    draw_utf8(s, x + (w - tw) / 2, y + 2, label, C_BLACK, C_BTN_FACE);
}

static void draw_entry_icon(struct gfx_surface *s, int x, int y,
                            unsigned int type) {
    if (type == FT_DIR) {
        s_fill(s, x + 1, y + 2, 10, 9, RGB(0xE0, 0xB0, 0x00));
        s_fill(s, x + 1, y, 5, 3, RGB(0xE0, 0xB0, 0x00));
        s_hline(s, x + 1, y + 10, 10, RGB(0x80, 0x60, 0x00));
        s_vline(s, x, y + 2, 9, RGB(0x80, 0x60, 0x00));
        s_vline(s, x + 11, y + 3, 8, RGB(0x80, 0x60, 0x00));
    } else if (type == FT_DEV) {
        s_fill(s, x + 2, y + 2, 8, 8, RGB(0xB0, 0x40, 0xB0));
        s_frame(s, x + 1, y + 1, 10, 10, RGB(0x60, 0x00, 0x60));
    } else if (type == FT_LINK) {
        s_fill(s, x + 2, y + 2, 8, 8, RGB(0x40, 0xA0, 0xE0));
        s_frame(s, x + 1, y + 1, 10, 10, RGB(0x00, 0x30, 0x80));
    } else {
        s_fill(s, x + 2, y + 1, 8, 11, C_WHITE);
        s_frame(s, x + 2, y + 1, 8, 11, C_BTN_SHADOW);
        s_hline(s, x + 3, y + 4, 6, C_BTN_SHADOW);
        s_hline(s, x + 3, y + 6, 6, C_BTN_SHADOW);
        s_hline(s, x + 3, y + 8, 5, C_BTN_SHADOW);
    }
}

static void fmt_size(unsigned int type, unsigned int size, char *out) {
    char num[12];
    if (type == FT_DIR) {
        fm_copy(out, "<DIR>", 16);
        return;
    }
    if (type != FT_FILE) {
        fm_copy(out, "-", 16);
        return;
    }
    if (size < 1024) {
        fm_int_str(num, size, 0, 0);
        fm_copy(out, num, 16);
        fm_append(out, " B", 16);
    } else if (size < 1024u * 1024u) {
        fm_int_str(num, size / 1024u, 0, 0);
        fm_copy(out, num, 16);
        fm_append(out, " K", 16);
    } else {
        fm_int_str(num, size / (1024u * 1024u), 0, 0);
        fm_copy(out, num, 16);
        fm_append(out, " M", 16);
    }
}

static void draw_right(struct gfx_surface *s, int x, int y, const char *str,
                       int width_cells, unsigned int fg, unsigned int bg) {
    int n = fm_strlen(str);
    if (n > width_cells)
        n = width_cells;
    draw_utf8_n(s, x + (width_cells - n) * 8, y, str, n, fg, bg);
}

/* ─── Повреждения поверхности окна ─────────────────────────────────────── */

static void fm_damage(int x, int y, int w, int h) {
    int x1 = x + w, y1 = y + h;
    if (!win)
        return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > client_w) x1 = client_w;
    if (y1 > client_h) y1 = client_h;
    if (x >= x1 || y >= y1)
        return;
    if (win->dmg_w == 0 || win->dmg_h == 0) {
        win->dmg_x = (unsigned int)x;
        win->dmg_y = (unsigned int)y;
        win->dmg_w = (unsigned int)(x1 - x);
        win->dmg_h = (unsigned int)(y1 - y);
    } else {
        int rx0 = (int)win->dmg_x, ry0 = (int)win->dmg_y;
        int rx1 = rx0 + (int)win->dmg_w, ry1 = ry0 + (int)win->dmg_h;
        if (x < rx0) rx0 = x;
        if (y < ry0) ry0 = y;
        if (x1 > rx1) rx1 = x1;
        if (y1 > ry1) ry1 = y1;
        win->dmg_x = (unsigned int)rx0;
        win->dmg_y = (unsigned int)ry0;
        win->dmg_w = (unsigned int)(rx1 - rx0);
        win->dmg_h = (unsigned int)(ry1 - ry0);
    }
    win->dirty++;
}

/* ─── Раскладка и отрисовка ────────────────────────────────────────────── */

static void update_layout(void) {
    client_w = (int)win->w;
    client_h = (int)win->h - WIN_TITLE_H;
    if (client_w > surf.w) client_w = surf.w;
    if (client_h > surf.h) client_h = surf.h;
    if (client_w < 200) client_w = 200;
    if (client_h < 140) client_h = 140;
    if (client_w > surf.w) client_w = surf.w;
    if (client_h > surf.h) client_h = surf.h;

    list_x = 4;
    list_y = TOP_H + HDR_H;
    list_w = client_w - 8;
    list_h = client_h - list_y - STATUS_H;
    if (list_h < ROW_H + 4)
        list_h = ROW_H + 4;
    inner_y = list_y + 1;
    visible_rows = (list_h - 2) / ROW_H;
    if (visible_rows < 1)
        visible_rows = 1;
    view_rows = (list_h - 2) / VIEW_ROW_H;
    if (view_rows < 1)
        view_rows = 1;
    size_col_x = list_x + list_w - 96;
    if (size_col_x < list_x + 140)
        size_col_x = list_x + list_w - 64;
    if (size_col_x < list_x + 64)
        size_col_x = list_x + 64;
}

static int menu_btn_x(void) {
    return client_w - FM_MENU_BTN_W - 8;
}

static void draw_path_bar(void) {
    int show_btn = (mode == MODE_LIST || mode == MODE_FIND);
    int btn_x = menu_btn_x();
    int box_x = 48;
    int box_w = (show_btn ? btn_x - 4 : client_w - 8) - box_x;
    s_fill(&surf, 0, 0, client_w, TOP_H, C_BTN_FACE);
    draw_utf8(&surf, 8, 6, "Path:", C_BLACK, C_BTN_FACE);
    if (box_w < 40)
        box_w = 40;
    draw_sunken(&surf, box_x, 4, box_w, 20, C_WHITE);
    draw_utf8_n(&surf, box_x + 4, 6, cwd, (box_w - 8) / 8,
                C_BLACK, C_WHITE);
    if (show_btn)
        draw_button(&surf, btn_x, 4, FM_MENU_BTN_W, 20, "Menu", menu_open);
}

static void draw_header(void) {
    int y = TOP_H;
    s_fill(&surf, 0, y, client_w, HDR_H, C_BTN_FACE);
    s_hline(&surf, 0, y + HDR_H - 1, client_w, C_BTN_SHADOW);
    if (mode == MODE_VIEW) {
        char t[FM_NAME_MAX + 16];
        fm_copy(t, "View: ", sizeof(t));
        fm_append(t, view_name, sizeof(t));
        draw_utf8_n(&surf, 8, y + 1, t, (client_w - 16) / 8,
                    C_BLACK, C_BTN_FACE);
    } else if (mode == MODE_FIND) {
        draw_utf8(&surf, 8, y + 1, "Find results", C_BLACK, C_BTN_FACE);
    } else {
        int name_cells = (size_col_x - (list_x + 24) - 4) / 8;
        if (name_cells < 1)
            name_cells = 1;
        draw_utf8_n(&surf, list_x + 24, y + 1, "Name", name_cells,
                    C_BLACK, C_BTN_FACE);
        draw_right(&surf, size_col_x, y + 1, "Size", 10,
                   C_BLACK, C_BTN_FACE);
    }
}

static void draw_list_row(int vis_row) {
    struct fs_entry *e;
    int row = scroll_top + vis_row;
    int parent = parent_row_count();
    int y, name_cells;
    char sz[16];
    unsigned int fg, bg;
    if (row < 0 || row >= list_row_count())
        return;
    y = inner_y + vis_row * ROW_H;
    if (row == selected) {
        bg = C_HILITE;
        fg = C_HILITE_TEXT;
    } else {
        bg = C_WHITE;
        fg = C_BLACK;
    }
    s_fill(&surf, list_x + 1, y, list_w - 2, ROW_H, bg);
    name_cells = (size_col_x - (list_x + 24) - 6) / 8;
    if (name_cells < 1)
        name_cells = 1;
    if (row < parent) {
        draw_entry_icon(&surf, list_x + 6, y + 3, FT_DIR);
        draw_utf8_n(&surf, list_x + 24, y + 1, "..", name_cells, fg, bg);
        draw_right(&surf, size_col_x, y + 1, "<UP>", 10, fg, bg);
        return;
    }
    e = &entries[row - parent];
    draw_entry_icon(&surf, list_x + 6, y + 3, e->type);
    draw_utf8_n(&surf, list_x + 24, y + 1, e->name, name_cells, fg, bg);
    fmt_size(e->type, e->size, sz);
    draw_right(&surf, size_col_x, y + 1, sz, 10, fg, bg);
}

static void draw_find_row(int vis_row) {
    int idx = find_scroll + vis_row;
    int y, cells;
    unsigned int fg, bg;
    if (idx < 0 || idx >= find_count)
        return;
    y = inner_y + vis_row * ROW_H;
    if (idx == find_sel) {
        bg = C_HILITE;
        fg = C_HILITE_TEXT;
    } else {
        bg = C_WHITE;
        fg = C_BLACK;
    }
    s_fill(&surf, list_x + 1, y, list_w - 2, ROW_H, bg);
    draw_entry_icon(&surf, list_x + 6, y + 3, FT_FILE);
    cells = (list_w - 32) / 8;
    draw_utf8_n(&surf, list_x + 24, y + 1, find_paths[idx], cells, fg, bg);
}

static void draw_view_lines(void) {
    int r;
    for (r = 0; r < view_rows; r++) {
        int line = view_scroll + r;
        int start, end, y;
        if (line >= view_line_count)
            break;
        start = view_line_off[line];
        if (line + 1 < view_line_count)
            end = view_line_off[line + 1] - 1;
        else
            end = file_len;
        if (end > start && file_buf[end - 1] == '\r')
            end--;
        if (end < start)
            end = start;
        y = inner_y + r * VIEW_ROW_H;
        draw_bytes_n(&surf, list_x + 6, y, file_buf + start, end - start,
                     (list_w - 12) / 8, C_BLACK, C_WHITE);
    }
}

static void draw_list_area(void) {
    int r;
    draw_sunken(&surf, list_x, list_y, list_w, list_h, C_WHITE);
    if (mode == MODE_VIEW) {
        draw_view_lines();
    } else if (mode == MODE_FIND) {
        for (r = 0; r < visible_rows; r++)
            draw_find_row(r);
    } else {
        for (r = 0; r < visible_rows; r++)
            draw_list_row(r);
    }
}

static void default_status(char *out, int cap) {
    char num[16];
    out[0] = 0;
    if (mode == MODE_VIEW) {
        fm_copy(out, "Line ", cap);
        fm_int_str(num, (unsigned int)(view_scroll + 1), 0, 0);
        fm_append(out, num, cap);
        fm_append(out, "/", cap);
        fm_int_str(num, (unsigned int)view_line_count, 0, 0);
        fm_append(out, num, cap);
        fm_append(out, "  Esc: back  Up/Down: scroll", cap);
    } else if (mode == MODE_FIND) {
        fm_int_str(num, (unsigned int)find_count, 0, 0);
        fm_copy(out, num, cap);
        fm_append(out, " match(es)  Enter: open  Esc: back", cap);
    } else if (mode == MODE_HELP) {
        fm_copy(out, "Esc / F1: close help", cap);
    } else {
        fm_int_str(num, (unsigned int)entry_count, 0, 0);
        fm_copy(out, num, cap);
        fm_append(out, " item(s)  Enter: open  Right-click: menu", cap);
    }
}

static void draw_prompt_status(int sy) {
    int label_cells = fm_strlen(prompt_label);
    int box_x = 8 + label_cells * 8 + 4;
    int box_w = client_w - box_x - 8;
    int box_y = sy + 2;
    int box_h = 20;
    int max_cells, total_cells, cur_cell, start_cell, cells, i;
    const unsigned char *p;
    int cursor_x;

    draw_utf8(&surf, 8, sy + 4, prompt_label, C_BLACK, C_BTN_FACE);
    if (box_w < 80) {
        box_x = 8;
        box_w = client_w - 16;
        box_y = sy + 2;
    }
    draw_sunken(&surf, box_x, box_y, box_w, box_h, C_WHITE);
    max_cells = (box_w - 8) / 8;
    if (max_cells < 1)
        max_cells = 1;
    total_cells = utf8_cells_n(prompt_buf, prompt_len);
    cur_cell = utf8_cells_n(prompt_buf, prompt_cursor);
    start_cell = 0;
    if (cur_cell >= max_cells)
        start_cell = cur_cell - max_cells + 1;
    p = (const unsigned char *)prompt_buf;
    cells = 0;
    i = 0;
    while ((int)(p - (const unsigned char *)prompt_buf) < prompt_len && cells < total_cells) {
        if (i >= start_cell && i < start_cell + max_cells) {
            const unsigned char *p2 = p;
            unsigned int cp = utf8_next_cp(&p);
            unsigned char ch;
            if (cp < 0x20 || cp == 0x7F)
                ch = ' ';
            else
                ch = cp_to_cp1251(cp);
            s_glyph(&surf, box_x + 4 + (i - start_cell) * 8, box_y + 2,
                    ch, C_BLACK, C_WHITE);
            p = p2;
            (void)utf8_next_cp(&p);
        } else {
            (void)utf8_next_cp(&p);
        }
        i++;
        cells++;
    }
    cursor_x = box_x + 4 + (cur_cell - start_cell) * 8;
    if (focused && cursor_x >= box_x + 2 && cursor_x + 1 < box_x + box_w - 2) {
        s_fill(&surf, cursor_x, box_y + 2, 2, 16, C_BLACK);
    }
}

static void draw_status_bar(void) {
    int sy = client_h - STATUS_H;
    s_fill(&surf, 0, sy, client_w, STATUS_H, C_BTN_FACE);
    s_hline(&surf, 0, sy, client_w, C_WHITE);
    s_hline(&surf, 0, sy + 1, client_w, C_BTN_LIGHT);
    if (prompt_mode != PM_NONE) {
        draw_prompt_status(sy);
    } else {
        char def[160];
        const char *txt = status_msg;
        if (!txt[0]) {
            default_status(def, sizeof(def));
            txt = def;
        }
        draw_utf8_n(&surf, 8, sy + 4, txt, (client_w - 16) / 8,
                    C_BLACK, C_BTN_FACE);
    }
}

static int has_parent_dir(void) {
    return cwd[0] == '/' && cwd[1] != 0;
}

static int parent_row_count(void) {
    return has_parent_dir() ? 1 : 0;
}

static int list_row_count(void) {
    return entry_count + parent_row_count();
}

static int selected_is_parent(void) {
    return mode == MODE_LIST && parent_row_count() > 0 && selected == 0;
}

static int make_parent_path(char *out, int cap) {
    int n;
    fm_copy(out, cwd, cap);
    n = fm_strlen(out);
    if (n <= 1)
        return 0;
    while (n > 1 && out[n - 1] != '/')
        n--;
    if (n > 1)
        n--;
    out[n] = 0;
    if (n == 0)
        fm_copy(out, "/", cap);
    return 1;
}

static int menu_item_enabled(int idx) {
    int act;
    if (idx < 0 || idx >= FM_MENU_COUNT)
        return 0;
    act = fm_menu_items[idx].action;
    if (act == 0)
        return 0;
    if (act == ACT_OPEN)
        return selected_is_parent() || selected_name() != 0;
    if (act == ACT_OPEN_EXEC)
        return selected_name() != 0 && selected_type() != FT_DIR &&
               desk_ends_with(selected_name(), ".shortcut");
    if (act == ACT_OPEN_TEXT)
        return selected_name() != 0 && selected_type() != FT_DIR;
    if (act == ACT_OPEN_IMAGE)
        return selected_name() != 0 && selected_type() != FT_DIR;
    if (act == ACT_OPEN_TERM)
        return selected_name() != 0;
    if (act == ACT_WRITE || act == ACT_APPEND)
        return selected_name() != 0 && selected_type() != FT_DIR;
    if (act == ACT_MOVE || act == ACT_COPY || act == ACT_DELETE ||
        act == ACT_CHMOD || act == ACT_CHOWN)
        return selected_name() != 0;
    return 1;
}

static int fm_menu_height(void) {
    int h = FM_MENU_PAD * 2;
    int i;
    for (i = 0; i < FM_MENU_COUNT; i++)
        h += fm_menu_items[i].action ? FM_MENU_ITEM_H : FM_MENU_SEP_H;
    return h;
}

static int menu_hit(int x, int y) {
    int iy = menu_y + FM_MENU_PAD;
    int i;
    if (x < menu_x || x >= menu_x + FM_MENU_W)
        return -1;
    for (i = 0; i < FM_MENU_COUNT; i++) {
        int ih = fm_menu_items[i].action ? FM_MENU_ITEM_H : FM_MENU_SEP_H;
        if (y >= iy && y < iy + ih)
            return fm_menu_items[i].action ? i : -1;
        iy += ih;
    }
    return -1;
}

static void redraw_all(void);

static void menu_open_at(int x, int y) {
    int mh = fm_menu_height();
    int maxx = client_w - FM_MENU_W - 4;
    int maxy = client_h - mh - 4;
    if (maxx < 4)
        maxx = 4;
    if (maxy < 4)
        maxy = 4;
    if (x < 4)
        x = 4;
    if (x > maxx)
        x = maxx;
    if (y < 4)
        y = 4;
    if (y > maxy)
        y = maxy;
    menu_x = x;
    menu_y = y;
    menu_sel = -1;
    menu_open = 1;
    redraw_all();
}

static void menu_close(void) {
    if (!menu_open)
        return;
    menu_open = 0;
    menu_sel = -1;
    redraw_all();
}

static void draw_menu_overlay(void) {
    int mh = fm_menu_height();
    int x = menu_x, y = menu_y;
    int i, iy;
    s_fill(&surf, x + 2, y + 2, FM_MENU_W, mh, C_BTN_SHADOW);
    s_fill(&surf, x, y, FM_MENU_W, mh, C_BTN_FACE);
    s_frame(&surf, x, y, FM_MENU_W, mh, C_BTN_DARK);
    s_hline(&surf, x + 1, y + 1, FM_MENU_W - 2, C_WHITE);
    s_vline(&surf, x + 1, y + 1, mh - 2, C_WHITE);
    iy = y + FM_MENU_PAD;
    for (i = 0; i < FM_MENU_COUNT; i++) {
        int act = fm_menu_items[i].action;
        if (act == 0) {
            int sy = iy + FM_MENU_SEP_H / 2;
            s_hline(&surf, x + 8, sy, FM_MENU_W - 16, C_BTN_SHADOW);
            s_hline(&surf, x + 8, sy + 1, FM_MENU_W - 16, C_WHITE);
            iy += FM_MENU_SEP_H;
            continue;
        }
        if (i == menu_sel && menu_item_enabled(i)) {
            s_fill(&surf, x + 2, iy, FM_MENU_W - 4, FM_MENU_ITEM_H, C_HILITE);
            draw_utf8_n(&surf, x + 10, iy + 2, fm_menu_items[i].label,
                        (FM_MENU_W - 20) / 8, C_HILITE_TEXT, C_HILITE);
        } else {
            unsigned int fg = menu_item_enabled(i) ? C_BLACK : C_BTN_SHADOW;
            draw_utf8_n(&surf, x + 10, iy + 2, fm_menu_items[i].label,
                        (FM_MENU_W - 20) / 8, fg, C_BTN_FACE);
        }
        iy += FM_MENU_ITEM_H;
    }
}

static void draw_help_overlay(void) {
    static const char *lines[] = {
        "VitaminOS26 Files",
        "",
        "Right-click list / Menu button: file actions",
        "Enter        open dir / shortcut / text / image",
        ".. / Backspace  parent directory (top row)",
        "Up/Down       select, PgUp/PgDn, Home/End",
        "Mouse: click selects, double-click opens",
        "Menu: right-click or Menu button (Esc closes)",
        "",
        "Keyboard shortcuts:",
        "r / F5       refresh",
        "n            new file (touch)",
        "d / F7       new directory (mkdir)",
        "m / F6       move / rename (mv)",
        "c            copy (cp)",
        "Delete       delete file / directory",
        "w / a        write / append text",
        "e / t / i / z  shortcut / text / image / terminal",
        "f / g        find / go to path",
        "l / p / o    symlink / chmod / chown",
        "h / F1       this help",
        "q / F10      close window",
    };
    int n = (int)(sizeof(lines) / sizeof(lines[0]));
    int i, y;
    draw_sunken(&surf, list_x, list_y, list_w, list_h, C_BTN_FACE);
    y = inner_y + 4;
    for (i = 0; i < n && y + 16 < list_y + list_h - 2; i++) {
        draw_utf8_n(&surf, list_x + 12, y, lines[i],
                    (list_w - 24) / 8, i == 0 ? C_HILITE : C_BLACK,
                    C_BTN_FACE);
        y += 16;
    }
}

static void redraw_all(void) {
    if (!surf.px || !win)
        return;
    update_layout();
    s_fill(&surf, 0, 0, client_w, client_h, C_BTN_FACE);
    draw_path_bar();
    draw_header();
    if (mode == MODE_HELP)
        draw_help_overlay();
    else
        draw_list_area();
    draw_status_bar();
    if (menu_open)
        draw_menu_overlay();
    win->dmg_x = 0;
    win->dmg_y = 0;
    win->dmg_w = (unsigned int)client_w;
    win->dmg_h = (unsigned int)client_h;
    win->dirty++;
}

static void redraw_list_full(void) {
    draw_list_area();
    fm_damage(list_x, list_y, list_w, list_h);
}

static void redraw_status(void) {
    draw_status_bar();
    fm_damage(0, client_h - STATUS_H, client_w, STATUS_H);
}

static void redraw_rows(int r1, int r2) {
    int t;
    if (r1 > r2) { t = r1; r1 = r2; r2 = t; }
    if (r1 < 0) r1 = 0;
    if (r2 >= visible_rows) r2 = visible_rows - 1;
    if (r1 > r2)
        return;
    if (mode == MODE_FIND) {
        int r;
        for (r = r1; r <= r2; r++)
            draw_find_row(r);
    } else {
        int r;
        for (r = r1; r <= r2; r++)
            draw_list_row(r);
    }
    fm_damage(list_x + 1, inner_y + r1 * ROW_H, list_w - 2,
              (r2 - r1 + 1) * ROW_H);
}

/* ─── Запрос пароля root при работе с защищёнными файлами ─────────────── */

static void draw_password_dialog(const char *reason, const char *pass, int len,
                                 const char *err) {
    (void)pass;
    int dw = client_w - 80;
    int dh = 148;
    int dx, dy, bx, by, bw, bh, maxc, i;
    if (dw > 460)
        dw = 460;
    if (dw < 240)
        dw = client_w - 16;
    if (dw < 180)
        dw = client_w;
    dx = (client_w - dw) / 2;
    dy = (client_h - dh) / 2;
    if (dy < TOP_H + 4)
        dy = TOP_H + 4;

    s_fill(&surf, dx + 2, dy + 2, dw, dh, C_BTN_SHADOW);
    s_fill(&surf, dx, dy, dw, dh, C_BTN_FACE);
    s_frame(&surf, dx, dy, dw, dh, C_BTN_DARK);
    s_hline(&surf, dx + 1, dy + 1, dw - 2, C_WHITE);
    s_vline(&surf, dx + 1, dy + 1, dh - 2, C_WHITE);
    s_fill(&surf, dx + 2, dy + 2, dw - 4, 20, C_HILITE);
    s_text(&surf, dx + 8, dy + 4, "Root password", C_HILITE_TEXT, C_HILITE);
    s_text(&surf, dx + 14, dy + 32, reason, C_BLACK, C_BTN_FACE);
    s_text(&surf, dx + 14, dy + 54, "Password:", C_BLACK, C_BTN_FACE);

    bx = dx + 14;
    by = dy + 70;
    bw = dw - 28;
    bh = 22;
    draw_sunken(&surf, bx, by, bw, bh, C_WHITE);
    maxc = (bw - 8) / 8;
    if (maxc < 1)
        maxc = 1;
    i = len > maxc ? len - maxc : 0;
    {
        int col = 0;
        for (; i < len; i++, col++)
            s_glyph(&surf, bx + 4 + col * 8, by + 3, '*', C_BLACK, C_WHITE);
        if (col < maxc)
            s_fill(&surf, bx + 4 + col * 8, by + 3, 2, 16, C_BLACK);
    }
    if (err && err[0])
        s_text(&surf, dx + 14, dy + 98, err, C_HILITE, C_BTN_FACE);
    s_text(&surf, dx + 14, dy + dh - 20, "Enter = OK   Esc = Cancel",
           C_BTN_DARK, C_BTN_FACE);
    fm_damage(dx - 2, dy - 2, dw + 4, dh + 4);
}

static int ask_root_password_sync(void) {
    char pass[128];
    int len = 0;
    int attempts = 0;
    char err[64];

    if (abi_getuid() == 0)
        return 1;
    err[0] = 0;
    pass[0] = 0;
    while (attempts < 3) {
        int action = 0;
        int shift = 0;
        int e0 = 0;
        draw_password_dialog("Permission denied. Root access required.",
                             pass, len, err);
        for (;;) {
            if (!win || win->close_req || win->magic != WIN_MAGIC) {
                action = 2;
                break;
            }
            if (!(win->flags & WIN_FOCUSED)) {
                abi_sleep(abi_ticks() + 1);
                continue;
            }
            if (!abi_kbhit()) {
                abi_sleep(abi_ticks() + 1);
                continue;
            }
            {
                unsigned int sc = (unsigned int)abi_kbread();
                unsigned int base = sc & 0x7Fu;
                int release = (sc & 0x80u) != 0;
                if (sc == 0xE0) {
                    e0 = 1;
                    continue;
                }
                if (release) {
                    if (base == 0x2A || base == 0x36)
                        shift = 0;
                    e0 = 0;
                    continue;
                }
                if (base == 0x2A || base == 0x36) {
                    shift = 1;
                    e0 = 0;
                    continue;
                }
                if (base == 0x1D || base == 0x38) {
                    e0 = 0;
                    continue;
                }
                if (e0) {
                    e0 = 0;
                    continue;
                }
                if (base == 0x1C) {
                    action = 1;
                    break;
                }
                if (base == 0x01) {
                    action = 2;
                    break;
                }
                if (base == 0x0E) {
                    if (len > 0) {
                        len--;
                        pass[len] = 0;
                        err[0] = 0;
                        draw_password_dialog("Permission denied. Root access required.",
                                             pass, len, err);
                    }
                    continue;
                }
                if (base == 0x0F)
                    continue;
                {
                    unsigned int c = abi_kbtranslate_shift(base, shift);
                    if (c >= 0x20 && c < 0x7F && len < (int)sizeof(pass) - 1) {
                        pass[len++] = (char)c;
                        pass[len] = 0;
                        err[0] = 0;
                        draw_password_dialog("Permission denied. Root access required.",
                                             pass, len, err);
                    }
                }
            }
        }
        if (action == 2)
            break;
        pass[len] = 0;
        if (abi_auth(pass) != 0) {
            for (int i = 0; i < len; i++)
                pass[i] = 0;
            len = 0;
            pass[0] = 0;
            fm_copy(err, "Wrong password. Try again.", sizeof(err));
            attempts++;
            continue;
        }
        for (int i = 0; i < len; i++)
            pass[i] = 0;
        shift_down = 0;
        ctrl_down = 0;
        e0_state = 0;
        last_mouse_seq = MOUSE->seq;
        prev_mouse_buttons = MOUSE->buttons;
        if (win && win->magic == WIN_MAGIC && !win->close_req)
            redraw_all();
        return 1;
    }
    for (int i = 0; i < len; i++)
        pass[i] = 0;
    shift_down = 0;
    ctrl_down = 0;
    e0_state = 0;
    last_mouse_seq = MOUSE->seq;
    prev_mouse_buttons = MOUSE->buttons;
    if (attempts >= 3)
        status_simple("Authentication failed");
    if (win && win->magic == WIN_MAGIC && !win->close_req)
        redraw_all();
    return 0;
}

static int fs_call(int op, const void *a, const void *b, unsigned long c) {
    int r = abi_fs(op, a, b, c);
    if (r == -2 && abi_getuid() != 0) {
        if (ask_root_password_sync())
            r = abi_fs(op, a, b, c);
    }
    return r;
}

static int fs_read_path(const char *path, void *buf, unsigned long max) {
    int r = abi_vfs_read(path, buf, (unsigned int)max);
    if (r == -2 && abi_getuid() != 0) {
        if (ask_root_password_sync())
            r = abi_vfs_read(path, buf, (unsigned int)max);
    }
    return r;
}

static int fs_write_path(int append, const char *path, const void *buf,
                         unsigned long len) {
    int r = append ? abi_vfs_append(path, buf, (unsigned int)len)
                   : abi_vfs_write(path, buf, (unsigned int)len);
    if (r == -2 && abi_getuid() != 0) {
        if (ask_root_password_sync())
            r = append ? abi_vfs_append(path, buf, (unsigned int)len)
                       : abi_vfs_write(path, buf, (unsigned int)len);
    }
    return r;
}

/* ─── Список и навигация ───────────────────────────────────────────────── */

static int entry_cmp(const struct fs_entry *a, const struct fs_entry *b) {
    int ad = (a->type == FT_DIR), bd = (b->type == FT_DIR);
    if (ad != bd)
        return ad ? -1 : 1;
    return fm_strcasecmp(a->name, b->name);
}

static void sort_entries(void) {
    int i, j;
    for (i = 1; i < entry_count; i++) {
        struct fs_entry key = entries[i];
        j = i - 1;
        while (j >= 0 && entry_cmp(&entries[j], &key) > 0) {
            entries[j + 1] = entries[j];
            j--;
        }
        entries[j + 1] = key;
    }
}

static void clear_status(void) {
    status_msg[0] = 0;
}

static void status_op(const char *verb, const char *name, int r) {
    status_msg[0] = 0;
    fm_copy(status_msg, verb, sizeof(status_msg));
    fm_append(status_msg, " ", sizeof(status_msg));
    fm_append(status_msg, name, sizeof(status_msg));
    if (r == 0) {
        fm_append(status_msg, ": ok", sizeof(status_msg));
    } else if (r == -2) {
        fm_append(status_msg, ": permission denied", sizeof(status_msg));
    } else {
        fm_append(status_msg, ": failed", sizeof(status_msg));
    }
}

static void status_simple(const char *msg) {
    fm_copy(status_msg, msg, sizeof(status_msg));
}

static void clamp_selection(void) {
    int total = list_row_count();
    if (total <= 0) {
        selected = 0;
        scroll_top = 0;
        return;
    }
    if (selected >= total)
        selected = total - 1;
    if (selected < 0)
        selected = 0;
    if (selected < scroll_top)
        scroll_top = selected;
    if (scroll_top < 0)
        scroll_top = 0;
    if (selected >= scroll_top + visible_rows)
        scroll_top = selected - visible_rows + 1;
    if (scroll_top > total - visible_rows)
        scroll_top = total - visible_rows;
    if (scroll_top < 0)
        scroll_top = 0;
}

static void clamp_find_selection(void) {
    if (find_sel >= find_count)
        find_sel = find_count - 1;
    if (find_sel < 0)
        find_sel = 0;
    if (find_sel < find_scroll)
        find_scroll = find_sel;
    if (find_scroll < 0)
        find_scroll = 0;
    if (find_sel >= find_scroll + visible_rows)
        find_scroll = find_sel - visible_rows + 1;
    if (find_scroll > find_count - visible_rows)
        find_scroll = find_count - visible_rows;
    if (find_scroll < 0)
        find_scroll = 0;
}

static int fetch_dir(const char *path, struct fs_entry *dst, int *out_count) {
    int n = fs_call(FS_OP_LS, path, dst, (unsigned long)(FM_MAX_ENTRIES * 80));
    if (n < 0)
        return n;
    if (n > FM_MAX_ENTRIES)
        n = FM_MAX_ENTRIES;
    *out_count = n;
    return 0;
}

static int load_dir(const char *path) {
    int n = 0;
    int r = fetch_dir(path, scratch_entries, &n);
    int i;
    if (r < 0) {
        status_simple(r == -2 ? "Permission denied" : "Cannot open directory");
        return 0;
    }
    entry_count = n;
    for (i = 0; i < n; i++)
        entries[i] = scratch_entries[i];
    sort_entries();
    fm_copy(cwd, path, sizeof(cwd));
    selected = parent_row_count();
    scroll_top = 0;
    clamp_selection();
    clear_status();
    return 1;
}

static char *selected_name(void) {
    if (mode == MODE_LIST) {
        int idx;
        if (selected_is_parent())
            return 0;
        idx = selected - parent_row_count();
        if (idx >= 0 && idx < entry_count)
            return entries[idx].name;
    }
    if (mode == MODE_FIND && find_sel >= 0 && find_sel < find_count)
        return find_paths[find_sel];
    return 0;
}

static unsigned int selected_type(void) {
    if (mode == MODE_LIST) {
        int idx;
        if (selected_is_parent())
            return FT_DIR;
        idx = selected - parent_row_count();
        if (idx >= 0 && idx < entry_count)
            return entries[idx].type;
    }
    return FT_FILE;
}

static int selected_path(char *out, int cap) {
    char *name = selected_name();
    if (!name)
        return 0;
    if (mode == MODE_FIND)
        return normalize_path("/", name, out, cap);
    return make_path(name, out, cap);
}

static int refresh_keep_selection(void) {
    char keep[FM_NAME_MAX];
    int had = 0;
    int keep_parent = selected_is_parent();
    int i;
    if (!keep_parent && selected_name()) {
        fm_copy(keep, selected_name(), sizeof(keep));
        had = 1;
    }
    {
        int n = 0;
        int r = fetch_dir(cwd, scratch_entries, &n);
        if (r < 0) {
            status_simple(r == -2 ? "Permission denied" : "Cannot read directory");
            return 0;
        }
        entry_count = n;
        for (i = 0; i < n; i++)
            entries[i] = scratch_entries[i];
    }
    sort_entries();
    selected = parent_row_count();
    if (keep_parent && parent_row_count() > 0)
        selected = 0;
    else if (had) {
        for (i = 0; i < entry_count; i++) {
            if (fm_strcmp(entries[i].name, keep) == 0) {
                selected = parent_row_count() + i;
                break;
            }
        }
    }
    clamp_selection();
    return 1;
}

/* ─── Просмотр файла ───────────────────────────────────────────────────── */

static void build_view_lines(void) {
    int i, start = 0;
    view_line_count = 0;
    for (i = 0; i < file_len; i++) {
        if (file_buf[i] == '\n') {
            if (view_line_count < FM_MAX_LINES)
                view_line_off[view_line_count++] = start;
            start = i + 1;
        }
    }
    if (view_line_count < FM_MAX_LINES &&
        (start < file_len || view_line_count == 0))
        view_line_off[view_line_count++] = start;
}

static int is_text_buffer(const unsigned char *buf, int n) {
    int i;
    for (i = 0; i < n; i++) {
        unsigned char c = buf[i];
        if (c == 0 || c == 0x7F)
            return 0;
        if (c < 0x20 && c != '\t' && c != '\n' && c != '\r' && c != '\f')
            return 0;
    }
    return 1;
}

static int request_app_open(const char *exe, unsigned int kind,
                            const char *path) {
    unsigned int req;
    unsigned long long deadline;
    int i, slot;
    if (UI->magic != UI_MAGIC)
        return -1;
    if (exe && exe[0]) {
        for (i = 0; exe[i] && i < UI_OPEN_EXE_MAX - 1; i++)
            UI->open_exe[i] = exe[i];
        UI->open_exe[i] = 0;
    } else {
        UI->open_exe[0] = 0;
    }
    if (path && path[0]) {
        for (i = 0; path[i] && i < UI_OPEN_PATH_MAX - 1; i++)
            UI->open_path[i] = path[i];
        UI->open_path[i] = 0;
    } else {
        UI->open_path[0] = 0;
    }
    UI->open_kind = kind;
    req = UI->open_req + 1;
    UI->open_req = req;
    deadline = abi_ticks() + 1000;
    while (UI->open_done != req && abi_ticks() < deadline)
        abi_sleep(abi_ticks() + 1);
    if (UI->open_done != req)
        return -1;
    slot = (int)UI->open_slot;
    if (slot < 0 || slot == (int)0xFFFFFFFFu)
        return -1;
    return slot;
}

static int request_editor(const char *path) {
    int slot;
    const char *slot_str;
    char slot_buf[4];
    const char *args[4];
    slot = request_app_open("vitawm", UI_OPEN_APP, 0);
    if (slot < 0)
        return 0;
    slot_buf[0] = (char)('0' + (slot % 10));
    slot_buf[1] = 0;
    slot_str = slot_buf;
    args[0] = "vitawm";
    args[1] = slot_str;
    args[2] = path;
    args[3] = 0;
    return abi_exec("vitawm", 3, args) > 0;
}

static int execute_shortcut(const char *path) {
    char title[64], target[160], args[160];
    int app, slot;
    if (!desk_ends_with(path, ".shortcut")) {
        status_simple("Not a shortcut");
        return 0;
    }
    if (!desktop_shortcut_parse(path, title, sizeof(title),
                                target, sizeof(target), args, sizeof(args))) {
        status_simple("Invalid shortcut file");
        return 0;
    }
    app = desktop_target_app(target);
    if (app < 0) {
        status_simple("Not a graphical application");
        return 0;
    }
    slot = request_app_open(0, UI_OPEN_SHORTCUT, path);
    if (slot < 0) {
        status_simple("Cannot start shortcut");
        return 0;
    }
    status_simple("Opened shortcut");
    return 1;
}

static int open_as_text_abs(const char *path) {
    if (request_editor(path)) {
        status_simple("Opened in VITAWM");
        return 1;
    }
    status_simple("Cannot start VITAWM");
    return 0;
}

static int request_viewer(const char *path) {
    int slot;
    char slot_buf[4];
    const char *args[4];
    slot = request_app_open("viewer", UI_OPEN_APP, 0);
    if (slot < 0)
        return 0;
    slot_buf[0] = (char)('0' + (slot % 10));
    slot_buf[1] = 0;
    args[0] = "viewer";
    args[1] = slot_buf;
    args[2] = path;
    args[3] = 0;
    return abi_exec("viewer", 3, args) > 0;
}

static int open_as_image_abs(const char *path) {
    if (request_viewer(path)) {
        status_simple("Opened in Viewer");
        return 1;
    }
    status_simple("Cannot start Viewer");
    return 0;
}

static int launch_app_with_path(int app_idx, const char *path) {
    const char *exe;
    const char *args[4];
    char slot_buf[4];
    int slot;
    if (app_idx < 0 || app_idx >= DESK_APP_COUNT)
        return 0;
    exe = desk_apps[app_idx].exe;
    slot = request_app_open(exe, UI_OPEN_APP, 0);
    if (slot < 0)
        return 0;
    slot_buf[0] = (char)('0' + (slot % 10));
    slot_buf[1] = 0;
    args[0] = exe;
    args[1] = slot_buf;
    args[2] = path;
    args[3] = 0;
    return abi_exec(exe, 3, args) > 0;
}

static int request_openwith_dialog(const char *path, int *cands, int count) {
    const char *args[OW_MAX_CANDIDATES + 4];
    char slot_buf[4];
    int i, argc, slot;
    slot = request_app_open("openwith", UI_OPEN_APP, 0);
    if (slot < 0)
        return 0;
    slot_buf[0] = (char)('0' + (slot % 10));
    slot_buf[1] = 0;
    args[0] = "openwith";
    args[1] = slot_buf;
    args[2] = path;
    for (i = 0; i < count && i < OW_MAX_CANDIDATES; i++)
        args[3 + i] = desk_apps[cands[i]].exe;
    argc = 3 + i;
    args[argc] = 0;
    if (abi_exec("openwith", (unsigned int)argc, args) <= 0)
        return 0;
    status_simple("Open With");
    return 1;
}

static void path_parent_of(const char *path, char *out, int cap) {
    int n = fm_strlen(path);
    while (n > 1 && path[n - 1] != '/')
        n--;
    if (n > 1)
        n--;
    if (n < 1)
        n = 1;
    if (n >= cap)
        n = cap - 1;
    {
        int i;
        for (i = 0; i < n; i++)
            out[i] = path[i];
        out[n] = 0;
    }
}

static int request_terminal_cmd(const char *cmd) {
    int slot;
    char slot_buf[4];
    const char *args[4];
    slot = request_app_open("term", UI_OPEN_APP, 0);
    if (slot < 0) {
        status_simple("Cannot open terminal");
        return 0;
    }
    slot_buf[0] = (char)('0' + (slot % 10));
    slot_buf[1] = 0;
    args[0] = "term";
    args[1] = slot_buf;
    args[2] = cmd;
    args[3] = 0;
    if (abi_exec("term", 3, args) <= 0) {
        status_simple("Cannot start terminal");
        return 0;
    }
    status_simple("Opened in Terminal");
    return 1;
}

static int open_in_terminal_abs(const char *path, const char *name,
                                unsigned int type) {
    char cmd[256];
    char dir[FM_PATH_MAX];
    cmd[0] = 0;
    if (type == FT_DIR) {
        fm_copy(cmd, "cd ", sizeof(cmd));
        fm_append(cmd, path, sizeof(cmd));
        return request_terminal_cmd(cmd);
    }
    if (name && desk_ends_with(name, ".shortcut")) {
        char title[64], target[160], args[160];
        if (!desktop_shortcut_parse(path, title, sizeof(title),
                                    target, sizeof(target),
                                    args, sizeof(args))) {
            status_simple("Invalid shortcut file");
            return 0;
        }
        if (desktop_target_app(target) < 0) {
            status_simple("Not a graphical application");
            return 0;
        }
        path_parent_of(path, dir, sizeof(dir));
        fm_copy(cmd, "cd ", sizeof(cmd));
        fm_append(cmd, dir, sizeof(cmd));
        fm_append(cmd, " && ", sizeof(cmd));
        fm_append(cmd, target, sizeof(cmd));
        if (args[0]) {
            fm_append(cmd, " ", sizeof(cmd));
            fm_append(cmd, args, sizeof(cmd));
        }
        return request_terminal_cmd(cmd);
    }
    path_parent_of(path, dir, sizeof(dir));
    fm_copy(cmd, "cd ", sizeof(cmd));
    fm_append(cmd, dir, sizeof(cmd));
    return request_terminal_cmd(cmd);
}

static int open_view_abs(const char *path, const char *name) {
    int n = fs_read_path(path, file_buf,
                         (unsigned long)(FM_FILE_BUF - 1));
    if (n < 0) {
        status_simple(n == -2 ? "Permission denied" : "Cannot read file");
        return 0;
    }
    file_len = n;
    file_buf[file_len] = 0;
    fm_copy(view_name, name, sizeof(view_name));
    build_view_lines();
    view_scroll = 0;
    mode = MODE_VIEW;
    clear_status();
    return 1;
}

static int open_any_abs(const char *path, const char *name) {
    int n;
    int app = -1, cands[OW_MAX_CANDIDATES], count = 0, decided;
    if (name && desk_ends_with(name, ".shortcut"))
        return execute_shortcut(path);
    decided = ow_decide(path, &app, cands, &count);
    if (decided == OW_RESULT_DECIDED) {
        if (launch_app_with_path(app, path)) {
            status_simple("Opened");
            return 1;
        }
        status_simple("Cannot start application");
        return 0;
    }
    if (decided == OW_RESULT_CHOOSE)
        return request_openwith_dialog(path, cands, count);
    if ((name && desk_is_image_name(name)) || desk_is_image_name(path))
        return open_as_image_abs(path);
    n = fs_read_path(path, file_buf,
                     (unsigned long)(FM_FILE_BUF - 1));
    if (n < 0) {
        status_simple(n == -2 ? "Permission denied" : "Cannot read file");
        return 0;
    }
    if (is_text_buffer(file_buf, n)) {
        return open_as_text_abs(path);
    }
    file_len = n;
    file_buf[file_len] = 0;
    fm_copy(view_name, name, sizeof(view_name));
    build_view_lines();
    view_scroll = 0;
    mode = MODE_VIEW;
    clear_status();
    return 1;
}

/* ─── Поиск ────────────────────────────────────────────────────────────── */

static void do_find(const char *name) {
    unsigned char *raw = find_raw_buf;
    int n, i, pos;
    n = fs_call(FS_OP_FIND, name, raw, (unsigned long)(FM_FILE_BUF - 1));
    if (n < 0) {
        status_simple(n == -2 ? "Permission denied" : "Find failed");
        return;
    }
    raw[n] = 0;
    find_count = 0;
    pos = 0;
    for (i = 0; i <= n && find_count < FM_MAX_FIND; i++) {
        if (i == n || raw[i] == '\n') {
            int len = i - pos;
            if (len > 0) {
                if (len > FM_PATH_MAX - 1)
                    len = FM_PATH_MAX - 1;
                mem_copy(find_paths[find_count], (const char *)raw + pos, len);
                find_paths[find_count][len] = 0;
                find_count++;
            }
            pos = i + 1;
        }
    }
    find_sel = 0;
    find_scroll = 0;
    mode = MODE_FIND;
    if (find_count == 0)
        status_simple("No matches");
    else {
        char num[16];
        fm_int_str(num, (unsigned int)find_count, 0, 0);
        fm_copy(status_msg, num, sizeof(status_msg));
        fm_append(status_msg, " match(es)", sizeof(status_msg));
    }
    clamp_find_selection();
    redraw_all();
}

/* ─── Операции с файлами ───────────────────────────────────────────────── */

static void prompt_start(int pm, const char *label, const char *initial,
                         const char *src) {
    prompt_mode = pm;
    fm_copy(prompt_label, label, sizeof(prompt_label));
    fm_copy(prompt_buf, initial ? initial : "", sizeof(prompt_buf));
    prompt_len = fm_strlen(prompt_buf);
    prompt_cursor = prompt_len;
    if (src)
        fm_copy(prompt_src, src, sizeof(prompt_src));
    else
        prompt_src[0] = 0;
    redraw_status();
}

static void prompt_cancel(void) {
    prompt_mode = PM_NONE;
    status_simple("Cancelled");
    redraw_status();
}

static int parse_octal(const char *s) {
    int v = 0, n = 0;
    while (*s) {
        if (*s < '0' || *s > '7')
            return -1;
        v = v * 8 + (*s - '0');
        s++;
        n++;
        if (n > 6)
            return -1;
    }
    if (n == 0)
        return -1;
    return v;
}

static int parse_uint(const char *s) {
    int v = 0, n = 0;
    while (*s) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
        s++;
        n++;
        if (n > 9)
            return -1;
    }
    if (n == 0)
        return -1;
    return v;
}

static void prompt_confirm(void) {
    int pm = prompt_mode;
    char path[FM_PATH_MAX];
    char dst[FM_PATH_MAX];
    int r;

    prompt_mode = PM_NONE;

    if (pm == PM_TOUCH || pm == PM_MKDIR) {
        if (!make_path(prompt_buf, path, sizeof(path))) {
            status_simple("Bad path");
            redraw_status();
            return;
        }
        r = fs_call(pm == PM_TOUCH ? FS_OP_TOUCH : FS_OP_MKDIR, path, 0, 0);
        status_op(pm == PM_TOUCH ? "Touch" : "Mkdir", prompt_buf, r);
        if (r == 0) {
            refresh_keep_selection();
        }
        redraw_all();
        return;
    }
    if (pm == PM_DELETE) {
        int ok = (prompt_buf[0] == 'y' || prompt_buf[0] == 'Y');
        if (!ok) {
            status_simple("Cancelled");
            redraw_status();
            return;
        }
        r = fs_call(prompt_src_is_dir ? FS_OP_RMDIR : FS_OP_RM, prompt_src, 0, 0);
        status_op(prompt_src_is_dir ? "Rmdir" : "Rm", prompt_src, r);
        if (r == 0)
            refresh_keep_selection();
        redraw_all();
        return;
    }
    if (pm == PM_COPY || pm == PM_MOVE) {
        if (!make_path(prompt_buf, dst, sizeof(dst))) {
            status_simple("Bad destination");
            redraw_status();
            return;
        }
        r = fs_call(pm == PM_COPY ? FS_OP_COPY : FS_OP_MOVE,
                    prompt_src, dst, 0);
        status_op(pm == PM_COPY ? "Copy" : "Move", prompt_buf, r);
        if (r == 0)
            refresh_keep_selection();
        redraw_all();
        return;
    }
    if (pm == PM_GOTO) {
        if (!make_path(prompt_buf, path, sizeof(path)) || !load_dir(path)) {
            if (!status_msg[0])
                status_simple("Cannot open path");
            redraw_all();
        } else {
            redraw_all();
        }
        return;
    }
    if (pm == PM_FIND) {
        do_find(prompt_buf);
        return;
    }
    if (pm == PM_WRITE || pm == PM_APPEND) {
        int len = prompt_len;
        if (len < FM_PROMPT_MAX - 1) {
            prompt_buf[len++] = '\n';
            prompt_buf[len] = 0;
        }
        r = fs_write_path(pm == PM_APPEND, prompt_src, prompt_buf,
                          (unsigned long)len);
        status_op(pm == PM_WRITE ? "Write" : "Append", prompt_src, r);
        if (r == 0)
            refresh_keep_selection();
        redraw_all();
        return;
    }
    if (pm == PM_SYMLINK_TARGET) {
        fm_copy(prompt_link_target, prompt_buf, sizeof(prompt_link_target));
        {
            char init[FM_NAME_MAX];
            char *sn = selected_name();
            init[0] = 0;
            if (sn)
                fm_copy(init, sn, sizeof(init));
            prompt_start(PM_SYMLINK_LINK, "Link path:", init, 0);
        }
        return;
    }
    if (pm == PM_SYMLINK_LINK) {
        if (!make_path(prompt_buf, path, sizeof(path))) {
            status_simple("Bad link path");
            redraw_status();
            return;
        }
        r = fs_call(FS_OP_SYMLINK, prompt_link_target, path, 0);
        status_op("Symlink", prompt_buf, r);
        if (r == 0)
            refresh_keep_selection();
        redraw_all();
        return;
    }
    if (pm == PM_CHMOD) {
        int m = parse_octal(prompt_buf);
        if (m < 0) {
            status_simple("Bad octal mode");
            redraw_status();
            return;
        }
        r = fs_call(FS_OP_CHMOD, prompt_src, (const void *)(unsigned long)m, 0);
        status_op("Chmod", prompt_src, r);
        redraw_all();
        return;
    }
    if (pm == PM_CHOWN) {
        int uid = parse_uint(prompt_buf);
        if (uid < 0) {
            status_simple("Bad uid");
            redraw_status();
            return;
        }
        r = fs_call(FS_OP_CHOWN, prompt_src, (const void *)(unsigned long)uid, 0);
        status_op("Chown", prompt_src, r);
        redraw_all();
        return;
    }
    redraw_all();
}

static void prompt_key(unsigned int key) {
    if (key == '\r' || key == '\n') {
        prompt_confirm();
        return;
    }
    if (key == 0x1B) {
        prompt_cancel();
        return;
    }
    if (key == K_LEFT) {
        if (prompt_cursor > 0)
            prompt_cursor = utf8_prev(prompt_buf, prompt_cursor);
        redraw_status();
        return;
    }
    if (key == K_RIGHT) {
        if (prompt_cursor < prompt_len)
            prompt_cursor = utf8_next(prompt_buf, prompt_len, prompt_cursor);
        redraw_status();
        return;
    }
    if (key == K_HOME) {
        prompt_cursor = 0;
        redraw_status();
        return;
    }
    if (key == K_END) {
        prompt_cursor = prompt_len;
        redraw_status();
        return;
    }
    if (key == 0x08) {
        int prev;
        if (prompt_cursor <= 0)
            return;
        prev = utf8_prev(prompt_buf, prompt_cursor);
        mem_move(prompt_buf + prev, prompt_buf + prompt_cursor,
                 (unsigned long)(prompt_len - prompt_cursor + 1));
        prompt_len -= prompt_cursor - prev;
        prompt_cursor = prev;
        redraw_status();
        return;
    }
    if (key == K_DELETE || key == 0x7F) {
        int next;
        if (prompt_cursor >= prompt_len)
            return;
        next = utf8_next(prompt_buf, prompt_len, prompt_cursor);
        mem_move(prompt_buf + prompt_cursor, prompt_buf + next,
                 (unsigned long)(prompt_len - next + 1));
        prompt_len -= next - prompt_cursor;
        redraw_status();
        return;
    }
    if (key >= 0x20 && key <= 0x10FFFF) {
        char u[4];
        int n = 0;
        int i;
        if (key < 0x80) {
            u[0] = (char)key;
            n = 1;
        } else if (key < 0x800) {
            u[0] = (char)(0xC0 | (key >> 6));
            u[1] = (char)(0x80 | (key & 0x3F));
            n = 2;
        } else {
            u[0] = (char)(0xE0 | (key >> 12));
            u[1] = (char)(0x80 | ((key >> 6) & 0x3F));
            u[2] = (char)(0x80 | (key & 0x3F));
            n = 3;
        }
        if (prompt_len + n >= FM_PROMPT_MAX)
            return;
        mem_move(prompt_buf + prompt_cursor + n,
                 prompt_buf + prompt_cursor,
                 (unsigned long)(prompt_len - prompt_cursor + 1));
        for (i = 0; i < n; i++)
            prompt_buf[prompt_cursor + i] = u[i];
        prompt_len += n;
        prompt_cursor += n;
        redraw_status();
    }
}

/* ─── Клавиатура ───────────────────────────────────────────────────────── */

static void close_window(void) {
    if (win) {
        win->close_req = 1;
        win->dirty++;
    }
}

static void load_parent_dir(void) {
    char parent[FM_PATH_MAX];
    if (!make_parent_path(parent, sizeof(parent)))
        return;
    if (load_dir(parent)) {
        mode = MODE_LIST;
        redraw_all();
    } else {
        redraw_all();
    }
}

static void activate_selected(void) {
    char path[FM_PATH_MAX];
    if (mode == MODE_LIST && selected_is_parent()) {
        load_parent_dir();
        return;
    }
    if (mode == MODE_FIND) {
        if (find_sel < 0 || find_sel >= find_count)
            return;
        fm_copy(path, find_paths[find_sel], sizeof(path));
        if (load_dir(path)) {
            mode = MODE_LIST;
            redraw_all();
            return;
        }
        /* Не каталог — пробуем открыть как файл. */
        {
            char name[FM_NAME_MAX];
            const char *p = path;
            const char *last = p;
            while (*p) {
                if (*p == '/')
                    last = p + 1;
                p++;
            }
            fm_copy(name, last, sizeof(name));
            if (open_any_abs(path, name)) {
                redraw_all();
                return;
            }
        }
        redraw_all();
        return;
    }
    if (selected_path(path, sizeof(path))) {
        unsigned int t = selected_type();
        if (t == FT_DIR) {
            if (load_dir(path)) {
                mode = MODE_LIST;
                redraw_all();
            } else {
                redraw_all();
            }
        } else {
            if (open_any_abs(path, selected_name())) {
                redraw_all();
            } else {
                redraw_all();
            }
        }
    }
}

static int run_action(int action) {
    char path[FM_PATH_MAX];
    char *sn;
    if (action == ACT_OPEN) {
        activate_selected();
        return 1;
    }
    if (action == ACT_OPEN_EXEC) {
        if (!selected_path(path, sizeof(path)))
            return 0;
        if (selected_type() == FT_DIR) {
            status_simple("Is a directory");
            redraw_status();
            return 1;
        }
        if (execute_shortcut(path))
            redraw_all();
        else
            redraw_status();
        return 1;
    }
    if (action == ACT_OPEN_TEXT) {
        if (!selected_path(path, sizeof(path)))
            return 0;
        if (selected_type() == FT_DIR) {
            status_simple("Is a directory");
            redraw_status();
            return 1;
        }
        if (open_as_text_abs(path))
            redraw_all();
        else
            redraw_status();
        return 1;
    }
    if (action == ACT_OPEN_IMAGE) {
        if (!selected_path(path, sizeof(path)))
            return 0;
        if (selected_type() == FT_DIR) {
            status_simple("Is a directory");
            redraw_status();
            return 1;
        }
        if (open_as_image_abs(path))
            redraw_all();
        else
            redraw_status();
        return 1;
    }
    if (action == ACT_OPEN_TERM) {
        if (!selected_path(path, sizeof(path)))
            return 0;
        if (open_in_terminal_abs(path, selected_name(), selected_type()))
            redraw_all();
        else
            redraw_status();
        return 1;
    }
    if (action == ACT_TOUCH) {
        prompt_start(PM_TOUCH, "New file:", "", 0);
        return 1;
    }
    if (action == ACT_MKDIR) {
        prompt_start(PM_MKDIR, "New dir:", "", 0);
        return 1;
    }
    if (action == ACT_DELETE) {
        sn = selected_name();
        if (!sn)
            return 0;
        if (!selected_path(path, sizeof(path)))
            return 0;
        prompt_src_is_dir = (selected_type() == FT_DIR);
        prompt_start(PM_DELETE,
                     prompt_src_is_dir ? "Delete dir? (y/N):" : "Delete file? (y/N):",
                     "", path);
        return 1;
    }
    if (action == ACT_COPY) {
        sn = selected_name();
        if (!sn)
            return 0;
        if (!selected_path(path, sizeof(path)))
            return 0;
        prompt_start(PM_COPY, "Copy to:", sn, path);
        return 1;
    }
    if (action == ACT_MOVE) {
        sn = selected_name();
        if (!sn)
            return 0;
        if (!selected_path(path, sizeof(path)))
            return 0;
        prompt_start(PM_MOVE, "Move/rename to:", sn, path);
        return 1;
    }
    if (action == ACT_WRITE) {
        sn = selected_name();
        if (!sn)
            return 0;
        if (selected_type() == FT_DIR) {
            status_simple("Is a directory");
            redraw_status();
            return 1;
        }
        if (!selected_path(path, sizeof(path)))
            return 0;
        prompt_start(PM_WRITE, "Write text:", "", path);
        return 1;
    }
    if (action == ACT_APPEND) {
        sn = selected_name();
        if (!sn)
            return 0;
        if (selected_type() == FT_DIR) {
            status_simple("Is a directory");
            redraw_status();
            return 1;
        }
        if (!selected_path(path, sizeof(path)))
            return 0;
        prompt_start(PM_APPEND, "Append text:", "", path);
        return 1;
    }
    if (action == ACT_FIND) {
        prompt_start(PM_FIND, "Find:", "", 0);
        return 1;
    }
    if (action == ACT_GOTO) {
        prompt_start(PM_GOTO, "Go to:", "", 0);
        return 1;
    }
    if (action == ACT_SYMLINK) {
        prompt_start(PM_SYMLINK_TARGET, "Symlink target:", "", 0);
        return 1;
    }
    if (action == ACT_CHMOD) {
        if (!selected_path(path, sizeof(path)))
            return 0;
        prompt_start(PM_CHMOD, "Mode (octal):", "644", path);
        return 1;
    }
    if (action == ACT_CHOWN) {
        if (!selected_path(path, sizeof(path)))
            return 0;
        prompt_start(PM_CHOWN, "Owner uid:", "", path);
        return 1;
    }
    if (action == ACT_REFRESH) {
        if (refresh_keep_selection())
            clear_status();
        redraw_all();
        return 1;
    }
    if (action == ACT_HELP) {
        help_prev_mode = mode;
        mode = MODE_HELP;
        redraw_all();
        return 1;
    }
    if (action == ACT_CLOSE) {
        close_window();
        return 1;
    }
    return 0;
}

static void menu_activate(int idx) {
    int act;
    if (idx < 0 || idx >= FM_MENU_COUNT || !menu_item_enabled(idx))
        return;
    act = fm_menu_items[idx].action;
    menu_open = 0;
    menu_sel = -1;
    redraw_all();
    run_action(act);
}

static void menu_move(int dir) {
    int n = FM_MENU_COUNT;
    int i = menu_sel;
    int step;
    for (step = 0; step < n; step++) {
        i += dir;
        if (i < 0)
            i = n - 1;
        if (i >= n)
            i = 0;
        if (menu_item_enabled(i)) {
            if (menu_sel != i) {
                menu_sel = i;
                redraw_all();
            }
            return;
        }
    }
}

static void list_move(int delta) {
    int old_sel = selected;
    int old_scroll = scroll_top;
    if (list_row_count() <= 0)
        return;
    selected += delta;
    clamp_selection();
    if (selected == old_sel)
        return;
    clear_status();
    if (scroll_top != old_scroll) {
        redraw_list_full();
    } else {
        redraw_rows(old_sel - scroll_top, selected - scroll_top);
    }
    redraw_status();
}

static void find_move(int delta) {
    int old_sel = find_sel;
    int old_scroll = find_scroll;
    if (find_count == 0)
        return;
    find_sel += delta;
    clamp_find_selection();
    if (find_sel == old_sel)
        return;
    if (find_scroll != old_scroll) {
        redraw_list_full();
    } else {
        redraw_rows(old_sel - find_scroll, find_sel - find_scroll);
    }
    redraw_status();
}

static void view_scroll_by(int delta) {
    int maxs = view_line_count - view_rows;
    if (maxs < 0)
        maxs = 0;
    view_scroll += delta;
    if (view_scroll < 0)
        view_scroll = 0;
    if (view_scroll > maxs)
        view_scroll = maxs;
    clear_status();
    redraw_list_full();
    redraw_status();
}

static void handle_list_key(unsigned int key) {
    if (key == K_UP) { list_move(-1); return; }
    if (key == K_DOWN) { list_move(1); return; }
    if (key == K_PGUP) { list_move(-visible_rows); return; }
    if (key == K_PGDN) { list_move(visible_rows); return; }
    if (key == K_HOME) { list_move(-100000); return; }
    if (key == K_END) { list_move(100000); return; }
    if (key == '\r' || key == '\n') { run_action(ACT_OPEN); return; }
    if (key == 0x08 || key == K_LEFT) { load_parent_dir(); return; }
    if (key == 'r' || key == 'R' || key == K_F5) { run_action(ACT_REFRESH); return; }
    if (key == K_INSERT || key == 'n' || key == 'N') { run_action(ACT_TOUCH); return; }
    if (key == K_F7 || key == 'd' || key == 'D') { run_action(ACT_MKDIR); return; }
    if (key == K_DELETE || key == 'x' || key == 'X') { run_action(ACT_DELETE); return; }
    if (key == 'c' || key == 'C') { run_action(ACT_COPY); return; }
    if (key == K_F6 || key == 'm' || key == 'M') { run_action(ACT_MOVE); return; }
    if (key == 'v' || key == 'V') {
        char path[FM_PATH_MAX];
        char *sn = selected_name();
        if (!sn)
            return;
        if (!selected_path(path, sizeof(path)))
            return;
        if (selected_type() == FT_DIR)
            return;
        if (open_any_abs(path, sn))
            redraw_all();
        else
            redraw_status();
        return;
    }
    if (key == 'e' || key == 'E') { run_action(ACT_OPEN_EXEC); return; }
    if (key == 't') { run_action(ACT_OPEN_TEXT); return; }
    if (key == 'i' || key == 'I') { run_action(ACT_OPEN_IMAGE); return; }
    if (key == 'z' || key == 'Z') { run_action(ACT_OPEN_TERM); return; }
    if (key == 'w' || key == 'W') { run_action(ACT_WRITE); return; }
    if (key == 'a' || key == 'A') { run_action(ACT_APPEND); return; }
    if (key == 'f' || key == 'F') { run_action(ACT_FIND); return; }
    if (key == 'g' || key == 'G') { run_action(ACT_GOTO); return; }
    if (key == 'l' || key == 'L') { run_action(ACT_SYMLINK); return; }
    if (key == 'p' || key == 'P') { run_action(ACT_CHMOD); return; }
    if (key == 'o' || key == 'O') { run_action(ACT_CHOWN); return; }
    if (key == K_F1 || key == 'h' || key == 'H') { run_action(ACT_HELP); return; }
    if (key == K_F10 || key == 'q' || key == 'Q') { close_window(); return; }
}

static void handle_key(unsigned int key) {
    if (prompt_mode != PM_NONE) {
        menu_open = 0;
        menu_sel = -1;
        prompt_key(key);
        return;
    }
    if (menu_open) {
        if (key == K_UP) { menu_move(-1); return; }
        if (key == K_DOWN) { menu_move(1); return; }
        if (key == '\r' || key == '\n') {
            if (menu_sel >= 0)
                menu_activate(menu_sel);
            return;
        }
        if (key == 0x1B || key == 0x03) {
            menu_close();
            return;
        }
        menu_close();
    }
    if (key == 0x03) {
        if (mode == MODE_VIEW || mode == MODE_FIND) {
            mode = MODE_LIST;
            clear_status();
            redraw_all();
        } else if (mode == MODE_HELP) {
            mode = help_prev_mode;
            redraw_all();
        }
        return;
    }
    if (key == 0x11) { /* Ctrl+Q */
        close_window();
        return;
    }
    if (mode == MODE_HELP) {
        if (key == 0x1B || key == K_F1 || key == 'h' || key == 'H' ||
            key == 'q' || key == 'Q' || key == K_F10) {
            mode = help_prev_mode;
            redraw_all();
        }
        return;
    }
    if (mode == MODE_VIEW) {
        if (key == 0x1B || key == 'q' || key == 'Q' || key == K_F10) {
            mode = MODE_LIST;
            clear_status();
            redraw_all();
            return;
        }
        if (key == K_UP) { view_scroll_by(-1); return; }
        if (key == K_DOWN) { view_scroll_by(1); return; }
        if (key == K_PGUP) { view_scroll_by(-view_rows); return; }
        if (key == K_PGDN) { view_scroll_by(view_rows); return; }
        if (key == K_HOME) { view_scroll_by(-100000); return; }
        if (key == K_END) { view_scroll_by(100000); return; }
        if (key == K_F1 || key == 'h' || key == 'H') {
            help_prev_mode = MODE_VIEW;
            mode = MODE_HELP;
            redraw_all();
        }
        return;
    }
    if (mode == MODE_FIND) {
        if (key == 0x1B || key == 'q' || key == 'Q') {
            mode = MODE_LIST;
            clear_status();
            redraw_all();
            return;
        }
        if (key == K_UP) { find_move(-1); return; }
        if (key == K_DOWN) { find_move(1); return; }
        if (key == K_PGUP) { find_move(-visible_rows); return; }
        if (key == K_PGDN) { find_move(visible_rows); return; }
        if (key == K_HOME) { find_move(-100000); return; }
        if (key == K_END) { find_move(100000); return; }
        if (key == '\r' || key == '\n') { activate_selected(); return; }
        if (key == K_F1 || key == 'h' || key == 'H') {
            help_prev_mode = MODE_FIND;
            mode = MODE_HELP;
            redraw_all();
            return;
        }
        if (key == K_F10) {
            close_window();
            return;
        }
        return;
    }
    handle_list_key(key);
}

static int utf8_prev(const char *s, int pos) {
    int p;
    if (pos <= 0)
        return 0;
    p = pos - 1;
    while (p > 0 && ((unsigned char)s[p] & 0xC0) == 0x80)
        p--;
    return p;
}

static int utf8_next(const char *s, int len, int pos) {
    int p;
    if (pos >= len)
        return len;
    p = pos + 1;
    while (p < len && ((unsigned char)s[p] & 0xC0) == 0x80)
        p++;
    return p;
}

static void poll_keyboard(void) {
    while (abi_kbhit()) {
        unsigned int sc = (unsigned int)abi_kbread();
        unsigned int base = sc & 0x7Fu;
        int release = (sc & 0x80u) != 0;
        if (sc == 0xE0) {
            e0_state = 1;
            continue;
        }
        if (release) {
            if (base == 0x1D) ctrl_down = 0;
            if (base == 0x2A || base == 0x36) shift_down = 0;
            e0_state = 0;
            continue;
        }
        if (base == 0x1D) {
            ctrl_down = 1;
            e0_state = 0;
            continue;
        }
        if (base == 0x2A || base == 0x36) {
            shift_down = 1;
            e0_state = 0;
            continue;
        }
        if (base == 0x38) {
            e0_state = 0;
            continue;
        }
        {
            unsigned int key = 0;
            if (e0_state) {
                switch (base) {
                case 0x48: key = K_UP; break;
                case 0x50: key = K_DOWN; break;
                case 0x4B: key = K_LEFT; break;
                case 0x4D: key = K_RIGHT; break;
                case 0x47: key = K_HOME; break;
                case 0x4F: key = K_END; break;
                case 0x49: key = K_PGUP; break;
                case 0x51: key = K_PGDN; break;
                case 0x52: key = K_INSERT; break;
                case 0x53: key = K_DELETE; break;
                case 0x1C: key = '\r'; break;
                default: break;
                }
            } else {
                switch (base) {
                case 0x1C: key = '\r'; break;
                case 0x0E: key = 0x08; break;
                case 0x0F: key = '\t'; break;
                case 0x01: key = 0x1B; break;
                case 0x47: key = K_HOME; break;
                case 0x4F: key = K_END; break;
                case 0x48: key = K_UP; break;
                case 0x50: key = K_DOWN; break;
                case 0x4B: key = K_LEFT; break;
                case 0x4D: key = K_RIGHT; break;
                case 0x49: key = K_PGUP; break;
                case 0x51: key = K_PGDN; break;
                case 0x3B: key = K_F1; break;
                case 0x3F: key = K_F5; break;
                case 0x40: key = K_F6; break;
                case 0x41: key = K_F7; break;
                case 0x44: key = K_F10; break;
                default: break;
                }
            }
            if (!key && ctrl_down) {
                char letter = gfx_scancode_letter(base);
                if (letter)
                    key = (unsigned int)(letter & 0x1F);
            }
            if (!key) {
                unsigned int c = abi_kbtranslate_shift(base, shift_down);
                if (c != 0 && c <= 0x10FFFF)
                    key = c;
            }
            e0_state = 0;
            if (key)
                handle_key(key);
        }
    }
}

static void drain_keys(void) {
    while (abi_kbhit())
        (void)abi_kbread();
    ctrl_down = shift_down = e0_state = 0;
}

/* ─── Мышь ─────────────────────────────────────────────────────────────── */

static void poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    unsigned int b, seq;
    int local_x, local_y, row, idx, wheel_delta;
    int left_press, right_press;
    if (m->magic != MOUSE_MAGIC)
        return;
    /* Счётчик колеса читаем до проверки seq: прокрутка может прийти
     * отдельным событием, не меняющим кнопки. */
    wheel_delta = (int)m->wheel - (int)last_mouse_wheel;
    last_mouse_wheel = (unsigned int)m->wheel;
    seq = m->seq;
    if (seq == last_mouse_seq)
        return;
    last_mouse_seq = seq;
    b = m->buttons;
    local_x = m->x - win->x;
    local_y = m->y - (win->y + WIN_TITLE_H);
    if (wheel_delta != 0 && focused && !prompt_mode && !menu_open &&
        mode != MODE_HELP &&
        local_x >= 0 && local_x < client_w &&
        local_y >= 0 && local_y < client_h) {
        int rows = -wheel_delta * 3;
        if (mode == MODE_VIEW)
            view_scroll_by(rows);
        else if (mode == MODE_FIND)
            find_move(rows);
        else if (mode == MODE_LIST)
            list_move(rows);
        prev_mouse_buttons = b;
        return;
    }
    left_press = (b & MOUSE_LEFT) && !(prev_mouse_buttons & MOUSE_LEFT);
    right_press = (b & MOUSE_RIGHT) && !(prev_mouse_buttons & MOUSE_RIGHT);

    if (menu_open) {
        if (!left_press && !right_press) {
            int h = -1;
            if (fm_menu_height() > 0 &&
                local_x >= menu_x && local_x < menu_x + FM_MENU_W &&
                local_y >= menu_y &&
                local_y < menu_y + fm_menu_height()) {
                h = menu_hit(local_x, local_y);
                if (h >= 0 && !menu_item_enabled(h))
                    h = -1;
            }
            if (h != menu_sel) {
                menu_sel = h;
                redraw_all();
            }
            prev_mouse_buttons = b;
            return;
        }
        if (right_press) {
            if (local_x >= 0 && local_x < client_w &&
                local_y >= 0 && local_y < client_h)
                menu_open_at(local_x, local_y);
            else
                menu_close();
            prev_mouse_buttons = b;
            return;
        }
        if (left_press) {
            if (local_x >= menu_x && local_x < menu_x + FM_MENU_W &&
                local_y >= menu_y &&
                local_y < menu_y + fm_menu_height()) {
                int h = menu_hit(local_x, local_y);
                if (h >= 0 && menu_item_enabled(h))
                    menu_activate(h);
            } else {
                menu_close();
            }
            prev_mouse_buttons = b;
            return;
        }
    }

    if (right_press) {
        if (local_x >= 0 && local_x < client_w &&
            local_y >= 0 && local_y < client_h &&
            (mode == MODE_LIST || mode == MODE_FIND)) {
            if (local_x >= list_x && local_x < list_x + list_w &&
                local_y >= inner_y && local_y < list_y + list_h - 1) {
                row = (local_y - inner_y) / ROW_H;
                if (row >= 0 && row < visible_rows) {
                    idx = (mode == MODE_FIND ? find_scroll : scroll_top) + row;
                    if ((mode == MODE_FIND && idx < find_count) ||
                        (mode == MODE_LIST && idx < list_row_count())) {
                        if (mode == MODE_FIND) {
                            find_sel = idx;
                            clamp_find_selection();
                        } else {
                            selected = idx;
                            clamp_selection();
                        }
                        clear_status();
                    }
                }
            }
            menu_open_at(local_x, local_y);
        }
        prev_mouse_buttons = b;
        return;
    }

    if (left_press) {
        if (local_y >= 4 && local_y < 24 &&
            local_x >= menu_btn_x() && local_x < menu_btn_x() + FM_MENU_BTN_W &&
            (mode == MODE_LIST || mode == MODE_FIND)) {
            menu_open_at(menu_btn_x(), 26);
            prev_mouse_buttons = b;
            return;
        }
        if (mode == MODE_LIST || mode == MODE_FIND) {
            if (local_x >= list_x && local_x < list_x + list_w &&
                local_y >= inner_y && local_y < list_y + list_h - 1) {
                row = (local_y - inner_y) / ROW_H;
                if (row >= 0 && row < visible_rows) {
                    if (mode == MODE_FIND) {
                        idx = find_scroll + row;
                        if (idx >= 0 && idx < find_count) {
                            int old = find_sel;
                            int activated = 0;
                            find_sel = idx;
                            if (find_sel == old) {
                                unsigned long long now = abi_ticks();
                                if (click_row == idx && now - click_tick <= 400) {
                                    click_row = -1;
                                    activated = 1;
                                    activate_selected();
                                } else {
                                    click_row = idx;
                                    click_tick = now;
                                }
                            } else {
                                click_row = idx;
                                click_tick = abi_ticks();
                            }
                            if (!activated)
                                clear_status();
                            clamp_find_selection();
                            redraw_rows(old - find_scroll, find_sel - find_scroll);
                            redraw_status();
                        }
                    } else {
                        idx = scroll_top + row;
                        if (idx >= 0 && idx < list_row_count()) {
                            int old = selected;
                            int activated = 0;
                            selected = idx;
                            clamp_selection();
                            if (selected == old) {
                                unsigned long long now = abi_ticks();
                                if (click_row == idx && now - click_tick <= 400) {
                                    click_row = -1;
                                    activated = 1;
                                    activate_selected();
                                } else {
                                    click_row = idx;
                                    click_tick = now;
                                }
                            } else {
                                click_row = idx;
                                click_tick = abi_ticks();
                            }
                            if (!activated)
                                clear_status();
                            if (scroll_top != selected - row && old != selected) {
                                redraw_list_full();
                            } else {
                                redraw_rows(old - scroll_top, selected - scroll_top);
                            }
                            redraw_status();
                        }
                    }
                }
            }
        }
    }
    prev_mouse_buttons = b;
}

/* ─── Точка входа ──────────────────────────────────────────────────────── */

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int i;
    int last_w = -1, last_h = -1;
    (void)vga_offset;

    slot_id = 0;
    if (argc > 1 && argv[1][0] >= '0' && argv[1][0] <= '9')
        slot_id = (unsigned int)(argv[1][0] - '0');

    if (gfx_begin() != 0)
        return;

    win = 0;
    for (;;) {
        for (i = 0; i < MAX_WIN; i++) {
            if (WINS[i].magic == WIN_MAGIC && WINS[i].state != WIN_FREE &&
                WINS[i].slot == slot_id) {
                win = &WINS[i];
                break;
            }
        }
        if (win)
            break;
        abi_sleep(abi_ticks() + 1);
    }

    surf = gfx_surface_for(slot_id);
    if (!surf.px)
        return;

    win->pid = (unsigned int)abi_getpid();
    update_layout();

    {
        char user[64];
        char home[FM_PATH_MAX];
        int opened = 0;
        if (argc > 2 && argv[2] && argv[2][0]) {
            if (load_dir(argv[2]))
                opened = 1;
        }
        if (!opened && abi_whoami(user, sizeof(user)) > 0) {
            fm_copy(home, "/home/", sizeof(home));
            fm_append(home, user, sizeof(home));
            if (load_dir(home))
                opened = 1;
        }
        if (!opened && !load_dir("/")) {
            entry_count = 0;
            selected = 0;
            scroll_top = 0;
            status_simple("Cannot read filesystem");
        }
    }
    mode = MODE_LIST;
    prompt_mode = PM_NONE;
    last_w = (int)win->w;
    last_h = (int)win->h;
    redraw_all();

    focused = (win->flags & WIN_FOCUSED) != 0;
    last_mouse_seq = MOUSE->seq;
    last_mouse_wheel = (unsigned int)MOUSE->wheel;
    prev_mouse_buttons = MOUSE->buttons;

    for (;;) {
        int now_focused;
        if (win->close_req || win->magic != WIN_MAGIC)
            break;
        if ((int)win->w != last_w || (int)win->h != last_h) {
            last_w = (int)win->w;
            last_h = (int)win->h;
            update_layout();
            clamp_selection();
            clamp_find_selection();
            redraw_all();
        }
        now_focused = (win->flags & WIN_FOCUSED) != 0;
        if (now_focused != focused) {
            focused = now_focused;
            drain_keys();
            if (menu_open) {
                menu_open = 0;
                menu_sel = -1;
                redraw_all();
            } else {
                redraw_status();
            }
        }
        if (focused)
            poll_keyboard();
        if (win->close_req || win->magic != WIN_MAGIC)
            break;
        poll_mouse();
        if (!focused)
            abi_sleep(abi_ticks() + 1);
        else if (!abi_kbhit())
            abi_sleep(abi_ticks() + 1);
    }

    win->close_req = 1;
    win->dirty++;
}
