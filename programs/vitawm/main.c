/* programs/vitawm/main.c — VITAWM, графический текстовый редактор.
 *
 * Обычный клиент WM: открывается из Files для текстовых файлов или с
 * рабочего стола (тогда документ пустой). Текст хранится в UTF-8, шрифт
 * 8x16 показывает ASCII и кириллицу через CP1251. Редактор поддерживает
 * курсор, выделение, вставку/замену, сохранение и простое текстовое
 * форматирование (разметка, заголовки, списки, регистр, отступы, перенос).
 *
 * Аргументы: argv[1] — слот поверхности, argv[2] — путь к файлу (необязателен).
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/openwith.h"

#define TEXT_MAX    65536
#define MAX_LINES   8192
#define TOOLBAR_H   28
#define STATUS_H    24
#define TAB_WIDTH   4
#define PATH_MAX    256
#define PROMPT_MAX  240
#define UNDO_MAX    8

/* Специальные клавиши. */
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
#define K_F10      0x11001Au

#define TB_COUNT 9
enum {
    TB_SAVE = 0, TB_BOLD, TB_ITALIC, TB_UNDER, TB_H1,
    TB_LIST, TB_UPPER, TB_LOWER, TB_WRAP
};

static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;

static char text[TEXT_MAX + 1];
static int text_len;
static int cur;
static int sel_anchor;
static int sel_active;
static int overwrite_mode;
static int wrap_on = 1;
static int modified;

static int line_off[MAX_LINES];
static int line_count;
static int prefer_col;
static int prefer_valid;

static char file_path[PATH_MAX];
static char status_msg[160];

static int client_w, client_h;
static int editor_y, editor_h;
static int gutter_w, text_x, text_w, text_cols, view_rows;
static int status_y;
static int top_line, top_sub, scroll_x;

static char clip_buf[TEXT_MAX + 1];
static int clip_len;

static char undo_buf[UNDO_MAX][TEXT_MAX + 1];
static int undo_len[UNDO_MAX];
static int undo_cur[UNDO_MAX];
static int undo_anchor[UNDO_MAX];
static int undo_sel[UNDO_MAX];
static int undo_mod[UNDO_MAX];
static int undo_head, undo_count;
static char redo_buf[UNDO_MAX][TEXT_MAX + 1];
static int redo_len[UNDO_MAX];
static int redo_cur[UNDO_MAX];
static int redo_anchor[UNDO_MAX];
static int redo_sel[UNDO_MAX];
static int redo_mod[UNDO_MAX];
static int redo_head, redo_count;

static int focused;
static int ctrl_down, shift_down, e0_state;
static int caret_drawn;
static int caret_sx, caret_sy;

static int tb_pressed = -1;
static int help_open;

#define PROMPT_SAVEAS 1
#define PROMPT_OPEN   2
#define DIALOG_BTN_W  72
#define DIALOG_BTN_H  22
#define WHEEL_ROWS    3

static int prompt_mode;
static char prompt_buf[PROMPT_MAX];
static int prompt_len;
static int prompt_cursor;
static char dialog_msg[96];

static unsigned int last_mouse_seq;
static unsigned int last_mouse_wheel;
static unsigned int prev_mouse_buttons;
static int mouse_selecting;
static int mouse_drag_anchor_active;
static int last_click_ok;
static int last_click_off;
static unsigned long long last_click_tick;
static int pending_click;
static int pending_click_x, pending_click_y;

static const char *tb_labels[TB_COUNT] = {
    "Save", "Bold", "Italic", "Under", "H1",
    "List", "Upper", "Lower", "Wrap"
};

static void render_editor(void);
static void draw_status(void);
static void update_title(void);
static void save_action(void);
static void prompt_start_saveas(void);
static void prompt_start_open(void);
static void erase_caret(void);
static void undo_push(void);
static void do_undo(void);
static void do_redo(void);
static void copy_selection_to_clip(int cut);
static void paste_clipboard(void);

/* ─── Строки и мелочи ─────────────────────────────────────────────────── */

static int vt_strlen(const char *s) {
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static void vt_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0)
        return;
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static void vt_append(char *dst, const char *src, int cap) {
    int n = vt_strlen(dst);
    int i = 0;
    if (n >= cap - 1)
        return;
    while (src[i] && n < cap - 1)
        dst[n++] = src[i++];
    dst[n] = 0;
}

static void append_int(char *dst, int v, int cap) {
    char tmp[16];
    int n = 0, i;
    unsigned int u;
    if (v < 0) {
        vt_append(dst, "-", cap);
        u = (unsigned int)(-v);
    } else {
        u = (unsigned int)v;
    }
    if (u == 0) {
        tmp[n++] = '0';
    } else {
        while (u > 0 && n < 15) {
            tmp[n++] = (char)('0' + (u % 10));
            u /= 10;
        }
    }
    for (i = n - 1; i >= 0; i--) {
        char s[2];
        s[0] = tmp[i];
        s[1] = 0;
        vt_append(dst, s, cap);
    }
}

static void mem_copy_bytes(char *dst, const char *src, int n) {
    int i;
    for (i = 0; i < n; i++)
        dst[i] = src[i];
}

static void mem_move_bytes(char *dst, const char *src, int n) {
    int i;
    if (n <= 0)
        return;
    if (dst < src) {
        for (i = 0; i < n; i++)
            dst[i] = src[i];
    } else if (dst > src) {
        for (i = n - 1; i >= 0; i--)
            dst[i] = src[i];
    }
}

/* ─── UTF-8 и CP1251 ──────────────────────────────────────────────────── */

static int encode_utf8(unsigned int cp, char out[4]) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int decode_utf8_at(int pos, int limit, unsigned int *out) {
    const unsigned char *p = (const unsigned char *)text;
    int end = pos + 4;
    unsigned int c;
    if (pos < 0)
        pos = 0;
    if (limit > text_len)
        limit = text_len;
    if (end > limit)
        end = limit;
    if (pos >= limit) {
        *out = 0;
        return pos;
    }
    c = p[pos];
    if (c < 0x80) {
        *out = c;
        return pos + 1;
    }
    if (c >= 0xC2 && c <= 0xDF && pos + 1 < end &&
        (p[pos + 1] & 0xC0) == 0x80) {
        *out = ((c & 0x1Fu) << 6) | (p[pos + 1] & 0x3Fu);
        return pos + 2;
    }
    if (c >= 0xE0 && c <= 0xEF && pos + 2 < end &&
        (p[pos + 1] & 0xC0) == 0x80 && (p[pos + 2] & 0xC0) == 0x80) {
        *out = ((c & 0x0Fu) << 12) | ((p[pos + 1] & 0x3Fu) << 6) |
               (p[pos + 2] & 0x3Fu);
        return pos + 3;
    }
    if (c >= 0xF0 && c <= 0xF4 && pos + 3 < end &&
        (p[pos + 1] & 0xC0) == 0x80 && (p[pos + 2] & 0xC0) == 0x80 &&
        (p[pos + 3] & 0xC0) == 0x80) {
        *out = ((c & 0x07u) << 18) | ((p[pos + 1] & 0x3Fu) << 12) |
               ((p[pos + 2] & 0x3Fu) << 6) | (p[pos + 3] & 0x3Fu);
        return pos + 4;
    }
    *out = c;
    return pos + 1;
}

static unsigned int cp_at(int pos, int *next) {
    unsigned int cp = 0;
    int n = decode_utf8_at(pos, text_len, &cp);
    if (next)
        *next = n;
    return cp;
}

static int utf8_prev_byte(int pos) {
    int p;
    if (pos <= 0)
        return 0;
    p = pos - 1;
    while (p > 0 && (((unsigned char)text[p]) & 0xC0) == 0x80)
        p--;
    return p;
}

static int utf8_next_byte(int pos, int limit) {
    unsigned int cp;
    if (pos >= limit)
        return limit;
    return decode_utf8_at(pos, limit, &cp);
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

static unsigned int cp_to_upper(unsigned int cp) {
    if (cp >= 'a' && cp <= 'z')
        return cp - 'a' + 'A';
    if (cp >= 0x0430 && cp <= 0x044F)
        return cp - 0x20;
    if (cp == 0x0451)
        return 0x0401;
    return cp;
}

static unsigned int cp_to_lower(unsigned int cp) {
    if (cp >= 'A' && cp <= 'Z')
        return cp - 'A' + 'a';
    if (cp >= 0x0410 && cp <= 0x042F)
        return cp + 0x20;
    if (cp == 0x0401)
        return 0x0451;
    return cp;
}

static int is_space_cp(unsigned int cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r';
}

static int is_word_cp(unsigned int cp) {
    if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
        (cp >= '0' && cp <= '9') || cp == '_')
        return 1;
    return cp >= 0x80;
}

/* ─── Строки текста ───────────────────────────────────────────────────── */

static void rebuild_lines(void) {
    int i, n = 1;
    line_off[0] = 0;
    for (i = 0; i < text_len && n < MAX_LINES; i++) {
        if (text[i] == '\n') {
            line_off[n++] = i + 1;
        }
    }
    line_count = n;
}

static int line_of_offset(int off) {
    int lo = 0, hi = line_count - 1;
    if (off <= 0)
        return 0;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (line_off[mid] <= off)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
}

static int line_start(int line) {
    if (line < 0) line = 0;
    if (line >= line_count) line = line_count - 1;
    if (line < 0) return 0;
    return line_off[line];
}

static int line_end(int line) {
    if (line < 0) return 0;
    if (line + 1 < line_count)
        return line_off[line + 1] - 1;
    if (line >= line_count)
        return text_len;
    return text_len;
}

static int cells_upto(int start, int off) {
    int p = start, cells = 0;
    if (off > text_len) off = text_len;
    while (p < off) {
        int next;
        unsigned int cp = cp_at(p, &next);
        if (next <= p)
            break;
        if (cp == '\t')
            cells += TAB_WIDTH - (cells % TAB_WIDTH);
        else if (cp != '\r')
            cells++;
        p = next;
    }
    return cells;
}

static int line_cells(int line) {
    return cells_upto(line_start(line), line_end(line));
}

static int offset_from_cell(int line, int target) {
    int ls = line_start(line);
    int le = line_end(line);
    int p = ls, cells = 0;
    if (target <= 0)
        return ls;
    while (p < le) {
        int next;
        unsigned int cp = cp_at(p, &next);
        int w;
        if (next <= p)
            break;
        if (cp == '\t')
            w = TAB_WIDTH - (cells % TAB_WIDTH);
        else if (cp == '\r')
            w = 0;
        else
            w = 1;
        if (cells + w > target)
            return p;
        cells += w;
        p = next;
    }
    return le;
}

static int line_visual_rows(int line) {
    int cells;
    if (!wrap_on)
        return 1;
    cells = line_cells(line);
    return cells / text_cols + 1;
}

static void get_selection(int *lo, int *hi) {
    int a = cur, b = sel_anchor;
    if (!sel_active) {
        *lo = 0;
        *hi = 0;
        return;
    }
    if (a > b) {
        int t = a;
        a = b;
        b = t;
    }
    *lo = a;
    *hi = b;
}

/* ─── Повреждения ─────────────────────────────────────────────────────── */

static void ed_damage(int x, int y, int w, int h) {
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

/* ─── Раскладка ───────────────────────────────────────────────────────── */

static int digits_for(int v) {
    int d = 1;
    while (v >= 10) {
        v /= 10;
        d++;
    }
    return d;
}

static void update_layout(void) {
    int digits;
    client_w = (int)win->w;
    client_h = (int)win->h - WIN_TITLE_H;
    if (client_w > surf.w) client_w = surf.w;
    if (client_h > surf.h) client_h = surf.h;
    if (client_w < 200) client_w = 200;
    if (client_h < 120) client_h = 120;
    if (client_w > surf.w) client_w = surf.w;
    if (client_h > surf.h) client_h = surf.h;

    editor_y = TOOLBAR_H;
    status_y = client_h - STATUS_H;
    editor_h = status_y - editor_y;
    if (editor_h < 16) editor_h = 16;
    view_rows = editor_h / 16;
    if (view_rows < 1) view_rows = 1;

    digits = digits_for(line_count);
    if (digits < 3) digits = 3;
    if (digits > 7) digits = 7;
    gutter_w = 10 + digits * 8;
    if (gutter_w > client_w / 3) gutter_w = client_w / 3;
    text_x = gutter_w + 4;
    text_w = client_w - text_x - 4;
    if (text_w < 8) text_w = 8;
    text_cols = text_w / 8;
    if (text_cols < 1) text_cols = 1;
}

static void ensure_cursor_visible(void) {
    int cl, cell, seg, l;

    if (cur < 0) cur = 0;
    if (cur > text_len) cur = text_len;
    cl = line_of_offset(cur);
    cell = cells_upto(line_start(cl), cur);
    if (wrap_on) {
        seg = cell / text_cols;
        if (cl < top_line ||
            (cl == top_line && seg < top_sub)) {
            top_line = cl;
            top_sub = seg;
        } else {
            int dist;
            if (cl == top_line) {
                dist = seg - top_sub;
            } else {
                dist = line_visual_rows(top_line) - top_sub;
                for (l = top_line + 1; l < cl; l++)
                    dist += line_visual_rows(l);
                dist += seg;
            }
            if (dist >= view_rows) {
                int need = dist - (view_rows - 1);
                while (need > 0 && top_line < line_count) {
                    int rows = line_visual_rows(top_line);
                    if (top_sub + 1 < rows) {
                        top_sub++;
                        need--;
                    } else if (top_line + 1 < line_count) {
                        top_line++;
                        top_sub = 0;
                        need--;
                    } else {
                        break;
                    }
                }
            }
        }
        scroll_x = 0;
    } else {
        top_sub = 0;
        if (cl < top_line)
            top_line = cl;
        if (cl >= top_line + view_rows)
            top_line = cl - view_rows + 1;
        if (top_line < 0) top_line = 0;
        if (cell < scroll_x)
            scroll_x = cell;
        if (cell >= scroll_x + text_cols)
            scroll_x = cell - text_cols + 1;
        if (scroll_x < 0) scroll_x = 0;
    }
    if (line_count > 0 && top_line >= line_count)
        top_line = line_count - 1;
    if (top_line < 0)
        top_line = 0;
}

/* Не даём прокрутке уйти ниже конца документа: последняя страница должна
 * оставаться заполненной строками (в переносе это визуальные ряды). */
static void clamp_view_top(void) {
    int l, total = 0, need, lr, sub;
    if (line_count <= 0) {
        top_line = 0;
        top_sub = 0;
        return;
    }
    if (top_line < 0) {
        top_line = 0;
        top_sub = 0;
    }
    if (top_line >= line_count) {
        top_line = line_count - 1;
        top_sub = 0;
    }
    if (!wrap_on) {
        int max_top = line_count - view_rows;
        top_sub = 0;
        if (max_top < 0) max_top = 0;
        if (top_line > max_top) top_line = max_top;
        return;
    }
    lr = line_visual_rows(top_line);
    if (lr < 1) lr = 1;
    if (top_sub < 0) top_sub = 0;
    if (top_sub >= lr) top_sub = lr - 1;
    for (l = 0; l < line_count; l++) {
        total += line_visual_rows(l);
        if (total > view_rows)
            break;
    }
    if (total <= view_rows) {
        top_line = 0;
        top_sub = 0;
        return;
    }
    need = view_rows - 1;
    l = line_count - 1;
    sub = 0;
    while (l >= 0) {
        lr = line_visual_rows(l);
        if (need >= lr) {
            need -= lr;
            l--;
        } else {
            sub = lr - 1 - need;
            break;
        }
    }
    if (l < 0) {
        l = 0;
        sub = 0;
    }
    if (top_line > l || (top_line == l && top_sub > sub)) {
        top_line = l;
        top_sub = sub;
    }
}

/* Прокрутка видимой области редактора. delta > 0 — вверх (к началу файла). */
static void scroll_view_rows(int delta) {
    int guard = 0;
    if (line_count <= 0 || delta == 0)
        return;
    while (delta > 0 && guard++ < 100000) {
        if (wrap_on) {
            if (top_sub > 0) {
                top_sub--;
            } else if (top_line > 0) {
                int lr;
                top_line--;
                lr = line_visual_rows(top_line);
                top_sub = lr > 1 ? lr - 1 : 0;
            } else {
                break;
            }
        } else {
            if (top_line > 0)
                top_line--;
            else
                break;
        }
        delta--;
    }
    while (delta < 0 && guard++ < 100000) {
        if (wrap_on) {
            int lr = line_visual_rows(top_line);
            if (top_sub + 1 < lr) {
                top_sub++;
            } else if (top_line + 1 < line_count) {
                top_line++;
                top_sub = 0;
            } else {
                break;
            }
        } else {
            int max_top = line_count - view_rows;
            if (max_top < 0) max_top = 0;
            if (top_line < max_top)
                top_line++;
            else
                break;
        }
        delta++;
    }
    if (!wrap_on)
        top_sub = 0;
    clamp_view_top();
}

/* ─── Отрисовка ───────────────────────────────────────────────────────── */

static void draw_sunken_box(int x, int y, int w, int h, unsigned int bg) {
    s_fill(&surf, x, y, w, h, bg);
    s_hline(&surf, x, y, w, C_BTN_SHADOW);
    s_vline(&surf, x, y, h, C_BTN_SHADOW);
    s_hline(&surf, x, y + h - 1, w, C_WHITE);
    s_vline(&surf, x + w - 1, y, h, C_WHITE);
}

static void draw_button_face(int x, int y, int w, int h, int pressed) {
    s_fill(&surf, x, y, w, h, C_BTN_FACE);
    if (pressed) {
        s_hline(&surf, x, y, w, C_BTN_SHADOW);
        s_vline(&surf, x, y, h, C_BTN_SHADOW);
        s_hline(&surf, x, y + h - 1, w, C_BTN_LIGHT);
        s_vline(&surf, x + w - 1, y, h, C_BTN_LIGHT);
    } else {
        s_hline(&surf, x, y, w, C_WHITE);
        s_vline(&surf, x, y, h, C_WHITE);
        s_hline(&surf, x + 1, y + h - 1, w - 1, C_BTN_DARK);
        s_vline(&surf, x + w - 1, y + 1, h - 1, C_BTN_DARK);
        s_hline(&surf, x + 1, y + 1, w - 2, C_BTN_LIGHT);
        s_vline(&surf, x + 1, y + 1, h - 2, C_BTN_LIGHT);
    }
}

static void tb_get_rect(int idx, int *rx, int *ry, int *rw, int *rh) {
    int x = 4, i;
    for (i = 0; i < idx; i++)
        x += vt_strlen(tb_labels[i]) * 8 + 12 + 4;
    *rx = x;
    *ry = 4;
    *rw = vt_strlen(tb_labels[idx]) * 8 + 12;
    *rh = 20;
}

static int tb_hit(int lx, int ly) {
    int i;
    if (ly < 4 || ly >= 24)
        return -1;
    for (i = 0; i < TB_COUNT; i++) {
        int x, y, w, h;
        tb_get_rect(i, &x, &y, &w, &h);
        if (x + w > client_w - 2)
            break;
        if (lx >= x && lx < x + w && ly >= y && ly < y + h)
            return i;
    }
    return -1;
}

static void draw_toolbar(void) {
    int i;
    s_fill(&surf, 0, 0, client_w, TOOLBAR_H, C_BTN_FACE);
    s_hline(&surf, 0, TOOLBAR_H - 1, client_w, C_BTN_SHADOW);
    for (i = 0; i < TB_COUNT; i++) {
        int x, y, w, h, len;
        int pressed;
        tb_get_rect(i, &x, &y, &w, &h);
        if (x + w > client_w - 2)
            break;
        pressed = (i == tb_pressed) || (i == TB_WRAP && wrap_on);
        draw_button_face(x, y, w, h, pressed);
        len = vt_strlen(tb_labels[i]);
        s_text(&surf, x + (w - len * 8) / 2 + (pressed ? 1 : 0),
               y + 2 + (pressed ? 1 : 0), tb_labels[i], C_BLACK, C_BTN_FACE);
    }
    ed_damage(0, 0, client_w, TOOLBAR_H);
}

static int cursor_screen_pos(int *sx, int *sy) {
    int cl, cell, seg, col, rows = 0, l;
    cl = line_of_offset(cur);
    cell = cells_upto(line_start(cl), cur);
    if (wrap_on) {
        seg = cell / text_cols;
        col = cell % text_cols;
        if (cl < top_line)
            return 0;
        if (cl == top_line) {
            if (seg < top_sub)
                return 0;
            rows = seg - top_sub;
        } else {
            rows = line_visual_rows(top_line) - top_sub;
            for (l = top_line + 1; l < cl; l++)
                rows += line_visual_rows(l);
            rows += seg;
        }
    } else {
        col = cell - scroll_x;
        if (cl < top_line)
            return 0;
        rows = cl - top_line;
    }
    if (rows < 0 || rows >= view_rows)
        return 0;
    if (col < 0 || col >= text_cols)
        return 0;
    *sx = text_x + col * 8;
    *sy = editor_y + rows * 16;
    return 1;
}

static int offset_at_screen(int lx, int ly) {
    int col = 0;
    int row_index;
    int line, sub, row;

    if (ly < editor_y)
        return -1;
    row_index = (ly - editor_y) / 16;
    if (row_index < 0 || row_index >= view_rows)
        return -1;
    if (lx >= text_x)
        col = (lx - text_x) / 8;
    if (col < 0) col = 0;
    if (col > text_cols) col = text_cols;

    if (wrap_on) {
        line = top_line;
        sub = top_sub;
        row = 0;
        while (line < line_count) {
            int lr = line_visual_rows(line);
            int avail = lr - sub;
            if (avail < 1) avail = 1;
            if (row_index < row + avail) {
                int vrow = sub + (row_index - row);
                int cell = vrow * text_cols + col;
                int maxc = line_cells(line);
                if (cell > maxc) cell = maxc;
                return offset_from_cell(line, cell);
            }
            row += avail;
            line++;
            sub = 0;
        }
        return text_len;
    }
    line = top_line + row_index;
    if (line >= line_count)
        return text_len;
    {
        int cell = col + scroll_x;
        int maxc = line_cells(line);
        if (cell > maxc) cell = maxc;
        return offset_from_cell(line, cell);
    }
}

static void draw_cell_for_cursor(void) {
    int lo, hi, selected = 0;
    unsigned int cp = 0;
    unsigned char ch = ' ';
    unsigned int fg = C_BLACK, bg = C_WHITE;
    int next;

    get_selection(&lo, &hi);
    if (sel_active && cur >= lo && cur < hi)
        selected = 1;
    if (selected) {
        fg = C_HILITE_TEXT;
        bg = C_HILITE;
    }
    if (cur < text_len && text[cur] != '\n' && text[cur] != '\r') {
        cp = cp_at(cur, &next);
        if (cp == '\t') {
            ch = ' ';
        } else if (cp < 0x20 || cp == 0x7F) {
            ch = '.';
        } else {
            ch = cp_to_cp1251(cp);
        }
    }
    s_glyph(&surf, caret_sx, caret_sy, ch, fg, bg);
}

static void paint_caret(void) {
    int sx, sy;
    if (!focused || prompt_mode || help_open || !cursor_screen_pos(&sx, &sy)) {
        caret_drawn = 0;
        return;
    }
    caret_sx = sx;
    caret_sy = sy;
    if (overwrite_mode)
        s_fill(&surf, sx, sy + 13, 8, 2, C_BLACK);
    else
        s_fill(&surf, sx, sy + 1, 2, 15, C_BLACK);
    ed_damage(sx, sy, 8, 16);
    caret_drawn = 1;
}

static void erase_caret(void) {
    if (!caret_drawn)
        return;
    draw_cell_for_cursor();
    ed_damage(caret_sx, caret_sy, 8, 16);
    caret_drawn = 0;
}

static void render_editor_lines(void) {
    int lo, hi;
    int line, sub, draw_row;
    int cur_line = line_of_offset(cur);

    get_selection(&lo, &hi);
    s_fill(&surf, 0, editor_y, client_w, editor_h, C_WHITE);
    s_fill(&surf, 0, editor_y, gutter_w, editor_h, C_BTN_FACE);
    s_vline(&surf, gutter_w, editor_y, editor_h, C_BTN_SHADOW);

    if (line_count <= 0) {
        caret_drawn = 0;
        return;
    }
    if (top_line >= line_count)
        top_line = line_count - 1;
    if (top_line < 0)
        top_line = 0;

    line = top_line;
    sub = wrap_on ? top_sub : 0;
    draw_row = 0;
    while (draw_row < view_rows && line < line_count) {
        int ls = line_start(line);
        int le = line_end(line);
        int rows = line_visual_rows(line);
        int visible;
        int p;
        int cell_abs = 0;
        int numlen;
        char numbuf[16];
        int num_x;

        if (sub >= rows) sub = 0;
        visible = rows - sub;
        if (visible < 1) visible = 1;

        /* Номер строки в желобе. */
        {
            int v = line + 1;
            int n = 0, i;
            unsigned int fg = (line == cur_line) ? C_HILITE : C_BTN_SHADOW;
            if (v == 0) numbuf[n++] = '0';
            while (v > 0 && n < 15) {
                numbuf[n++] = (char)('0' + (v % 10));
                v /= 10;
            }
            numlen = n;
            num_x = gutter_w - 6 - numlen * 8;
            if (num_x < 2) num_x = 2;
            for (i = 0; i < numlen; i++)
                s_glyph(&surf, num_x + i * 8, editor_y + draw_row * 16,
                        (unsigned char)numbuf[numlen - 1 - i], fg,
                        C_BTN_FACE);
        }

        p = ls;
        while (p < le) {
            int next;
            unsigned int cp = cp_at(p, &next);
            int selected, fg_color, bg_color;
            int cp_cells;
            int cp_w;
            if (next <= p)
                break;
            cp_w = 1;
            if (cp == '\t')
                cp_w = TAB_WIDTH - (cell_abs % TAB_WIDTH);
            else if (cp == '\r')
                cp_w = 0;
            if (cp_w > 0) {
                int cell;
                int k;
                selected = sel_active && p >= lo && p < hi;
                for (k = 0; k < cp_w; k++) {
                    int vrow, col, y;
                    cell = cell_abs + k;
                    if (wrap_on) {
                        vrow = cell / text_cols;
                        col = cell % text_cols;
                    } else {
                        vrow = 0;
                        col = cell - scroll_x;
                    }
                    if (vrow < sub)
                        continue;
                    if (vrow - sub + draw_row >= view_rows)
                        continue;
                    y = editor_y + (draw_row + (vrow - sub)) * 16;
                    if (col < 0 || col >= text_cols)
                        continue;
                    fg_color = selected ? (int)C_HILITE_TEXT : (int)C_BLACK;
                    bg_color = selected ? (int)C_HILITE : (int)C_WHITE;
                    if (k == 0) {
                        unsigned char ch;
                        if (cp == '\t' || cp == ' ' || cp < 0x20 || cp == 0x7F)
                            ch = ' ';
                        else if (cp == '\t')
                            ch = ' ';
                        else
                            ch = cp_to_cp1251(cp);
                        if (cp == '\t')
                            ch = ' ';
                        if (cp < 0x20 && cp != '\t' && cp != '\r')
                            ch = '.';
                        if (selected || ch != ' ') {
                            s_glyph(&surf, text_x + col * 8, y, ch,
                                    (unsigned int)fg_color,
                                    (unsigned int)bg_color);
                        }
                    } else if (selected) {
                        s_glyph(&surf, text_x + col * 8, y, ' ',
                                (unsigned int)fg_color,
                                (unsigned int)bg_color);
                    }
                }
            }
            (void)cp_cells;
            cell_abs += cp_w;
            p = next;
        }
        draw_row += visible;
        line++;
        sub = 0;
    }
}

static void open_dialog_layout(int *dx, int *dy, int *dw, int *dh) {
    *dw = client_w - 80;
    if (*dw > 460)
        *dw = 460;
    if (*dw < 220)
        *dw = client_w - 16;
    if (*dw < 180)
        *dw = client_w;
    *dh = 140;
    *dx = (client_w - *dw) / 2;
    *dy = editor_y + (editor_h - *dh) / 2;
    if (*dy < editor_y + 4)
        *dy = editor_y + 4;
    if (*dy + *dh > editor_y + editor_h - 4)
        *dy = editor_y + editor_h - *dh - 4;
}

static int open_dialog_button_at(int lx, int ly) {
    int dx, dy, dw, dh, by, open_x, cancel_x;
    if (prompt_mode != PROMPT_OPEN)
        return 0;
    open_dialog_layout(&dx, &dy, &dw, &dh);
    by = dy + dh - 32;
    open_x = dx + dw - 16 - DIALOG_BTN_W;
    cancel_x = open_x - 8 - DIALOG_BTN_W;
    if (ly >= by && ly < by + DIALOG_BTN_H) {
        if (lx >= open_x && lx < open_x + DIALOG_BTN_W)
            return 1;
        if (lx >= cancel_x && lx < cancel_x + DIALOG_BTN_W)
            return 2;
    }
    return 0;
}

static void draw_dialog_input(int bx, int by, int bw, int bh, int show_cursor) {
    int max_cells = (bw - 8) / 8;
    int cur_cell = 0, start_cell = 0;
    int i = 0, p_byte = 0;
    int cursor_x;
    if (max_cells < 1)
        max_cells = 1;
    while (p_byte < prompt_len) {
        unsigned char c = (unsigned char)prompt_buf[p_byte];
        int adv = 1;
        if (c >= 0xF0 && p_byte + 3 < prompt_len) adv = 4;
        else if (c >= 0xE0 && p_byte + 2 < prompt_len) adv = 3;
        else if (c >= 0xC0 && p_byte + 1 < prompt_len) adv = 2;
        if (p_byte < prompt_cursor)
            cur_cell++;
        p_byte += adv;
    }
    if (cur_cell >= max_cells)
        start_cell = cur_cell - max_cells + 1;
    p_byte = 0;
    while (p_byte < prompt_len) {
        unsigned char c = (unsigned char)prompt_buf[p_byte];
        int adv = 1;
        if (c >= 0xF0 && p_byte + 3 < prompt_len) adv = 4;
        else if (c >= 0xE0 && p_byte + 2 < prompt_len) adv = 3;
        else if (c >= 0xC0 && p_byte + 1 < prompt_len) adv = 2;
        if (i >= start_cell && i < start_cell + max_cells) {
            int cp = c;
            if (adv == 2)
                cp = ((c & 0x1F) << 6) |
                     ((unsigned char)prompt_buf[p_byte + 1] & 0x3F);
            else if (adv == 3)
                cp = ((c & 0x0F) << 12) |
                     (((unsigned char)prompt_buf[p_byte + 1] & 0x3F) << 6) |
                     ((unsigned char)prompt_buf[p_byte + 2] & 0x3F);
            s_glyph(&surf, bx + 4 + (i - start_cell) * 8, by + 3,
                    cp < 0x20 ? ' ' : cp_to_cp1251((unsigned int)cp),
                    C_BLACK, C_WHITE);
        }
        i++;
        p_byte += adv;
    }
    cursor_x = bx + 4 + (cur_cell - start_cell) * 8;
    if (show_cursor && cursor_x >= bx + 2 && cursor_x + 1 < bx + bw - 2)
        s_fill(&surf, cursor_x, by + 3, 2, 16, C_BLACK);
}

static void draw_dialog_button(int x, int y, int w, const char *label) {
    int len = vt_strlen(label);
    draw_button_face(x, y, w, DIALOG_BTN_H, 0);
    s_text(&surf, x + (w - len * 8) / 2, y + 3, label, C_BLACK, C_BTN_FACE);
}

static void draw_open_dialog(void) {
    int dx, dy, dw, dh, by, open_x, cancel_x;
    open_dialog_layout(&dx, &dy, &dw, &dh);
    s_fill(&surf, dx + 2, dy + 2, dw, dh, C_BTN_SHADOW);
    s_fill(&surf, dx, dy, dw, dh, C_BTN_FACE);
    s_frame(&surf, dx, dy, dw, dh, C_BTN_DARK);
    s_hline(&surf, dx + 1, dy + 1, dw - 2, C_WHITE);
    s_vline(&surf, dx + 1, dy + 1, dh - 2, C_WHITE);
    s_fill(&surf, dx + 2, dy + 2, dw - 4, 20, C_HILITE);
    s_text(&surf, dx + 8, dy + 4, "Open File", C_HILITE_TEXT, C_HILITE);
    s_text(&surf, dx + 16, dy + 32, "File path:", C_BLACK, C_BTN_FACE);
    draw_sunken_box(dx + 16, dy + 50, dw - 32, 22, C_WHITE);
    draw_dialog_input(dx + 16, dy + 50, dw - 32, 22, focused);
    if (dialog_msg[0])
        s_text(&surf, dx + 16, dy + 80, dialog_msg, C_BLACK, C_BTN_FACE);
    by = dy + dh - 32;
    open_x = dx + dw - 16 - DIALOG_BTN_W;
    cancel_x = open_x - 8 - DIALOG_BTN_W;
    draw_dialog_button(open_x, by, DIALOG_BTN_W, "Open");
    draw_dialog_button(cancel_x, by, DIALOG_BTN_W, "Cancel");
}

static void render_editor(void) {
    caret_drawn = 0;
    render_editor_lines();

    if (prompt_mode == PROMPT_OPEN)
        draw_open_dialog();

    if (help_open) {
        static const char *lines[] = {
            "VITAWM - Text Editor",
            "",
            "Ctrl+S Save    Ctrl+Shift+S Save As    Ctrl+Q Close",
            "Ctrl+O Open file",
            "Ctrl+B Bold  (**text**)    Ctrl+I Italic  (*text*)",
            "Ctrl+U Underline (_text_)  Ctrl+1 Heading (# )",
            "Ctrl+L List (- )   Ctrl+T Toggle wrap",
            "Ctrl+Shift+U UPPER   Ctrl+Shift+L lower",
            "Ctrl+C/X/V Copy Cut Paste   Ctrl+Z Undo  Ctrl+Y Redo",
            "Ctrl+A Select all   Shift+Arrows extend selection",
            "Ctrl+Left/Right word jump   Ctrl+Home/End document",
            "Home/End line   PgUp/PgDn page   Insert overwrite",
            "Tab indent selection   Shift+Tab outdent",
            "Mouse: click cursor, drag select, double-click word, wheel scroll",
            "",
            "F1 / Esc closes help.",
        };
        int n = (int)(sizeof(lines) / sizeof(lines[0]));
        int px = 24, py = editor_y + 14;
        int pw = client_w - 48, ph = n * 16 + 20;
        int i;
        if (pw < 160) pw = client_w - 8;
        if (ph > editor_h - 8) ph = editor_h - 8;
        s_fill(&surf, px, py, pw, ph, C_BTN_FACE);
        s_frame(&surf, px, py, pw, ph, C_BTN_DARK);
        s_hline(&surf, px + 1, py + 1, pw - 2, C_WHITE);
        s_vline(&surf, px + 1, py + 1, ph - 2, C_WHITE);
        for (i = 0; i < n; i++) {
            int y = py + 10 + i * 16;
            if (y + 16 > py + ph - 4)
                break;
            s_text(&surf, px + 12, y, lines[i],
                   i == 0 ? C_HILITE : C_BLACK, C_BTN_FACE);
        }
    }

    ed_damage(0, editor_y, client_w, editor_h);
    if (focused && !prompt_mode && !help_open)
        paint_caret();
    else
        caret_drawn = 0;
}

static void draw_status(void) {
    int sy = status_y;
    s_fill(&surf, 0, sy, client_w, STATUS_H, C_BTN_FACE);
    s_hline(&surf, 0, sy, client_w, C_WHITE);
    s_hline(&surf, 0, sy + 1, client_w, C_BTN_LIGHT);

    if (prompt_mode == PROMPT_SAVEAS) {
        int box_x = 80;
        int box_w = client_w - box_x - 8;
        int max_cells, cur_cell, start_cell;
        int i = 0, p_byte = 0;
        int cursor_x;
        s_text(&surf, 8, sy + 4, "Save as:", C_BLACK, C_BTN_FACE);
        if (box_w < 100) {
            box_x = 8;
            box_w = client_w - 16;
        }
        draw_sunken_box(box_x, sy + 2, box_w, 20, C_WHITE);
        max_cells = (box_w - 8) / 8;
        if (max_cells < 1) max_cells = 1;
        /* Считаем ячейки UTF-8-строки вручную, чтобы не зависеть от text. */
        cur_cell = 0;
        p_byte = 0;
        while (p_byte < prompt_len) {
            unsigned char c = (unsigned char)prompt_buf[p_byte];
            int adv = 1;
            if (c >= 0xF0 && p_byte + 3 < prompt_len) adv = 4;
            else if (c >= 0xE0 && p_byte + 2 < prompt_len) adv = 3;
            else if (c >= 0xC0 && p_byte + 1 < prompt_len) adv = 2;
            if (p_byte < prompt_cursor)
                cur_cell++;
            p_byte += adv;
        }
        start_cell = 0;
        if (cur_cell >= max_cells)
            start_cell = cur_cell - max_cells + 1;
        p_byte = 0;
        while (p_byte < prompt_len) {
            unsigned char c = (unsigned char)prompt_buf[p_byte];
            int adv = 1;
            if (c >= 0xF0 && p_byte + 3 < prompt_len) adv = 4;
            else if (c >= 0xE0 && p_byte + 2 < prompt_len) adv = 3;
            else if (c >= 0xC0 && p_byte + 1 < prompt_len) adv = 2;
            if (i >= start_cell && i < start_cell + max_cells) {
                int cp = c;
                if (adv == 2)
                    cp = ((c & 0x1F) << 6) |
                         ((unsigned char)prompt_buf[p_byte + 1] & 0x3F);
                else if (adv == 3)
                    cp = ((c & 0x0F) << 12) |
                         (((unsigned char)prompt_buf[p_byte + 1] & 0x3F) << 6) |
                         ((unsigned char)prompt_buf[p_byte + 2] & 0x3F);
                s_glyph(&surf, box_x + 4 + (i - start_cell) * 8, sy + 4,
                        cp < 0x20 ? ' ' : cp_to_cp1251((unsigned int)cp),
                        C_BLACK, C_WHITE);
            }
            i++;
            p_byte += adv;
        }
        cursor_x = box_x + 4 + (cur_cell - start_cell) * 8;
        if (cursor_x >= box_x + 2 && cursor_x + 1 < box_x + box_w - 2)
            s_fill(&surf, cursor_x, sy + 4, 2, 16, C_BLACK);
        ed_damage(0, sy, client_w, STATUS_H);
        return;
    }

    {
        char line[160];
        int cl = line_of_offset(cur);
        int col = cells_upto(line_start(cl), cur) + 1;
        line[0] = 0;
        vt_append(line, "Ln ", sizeof(line));
        append_int(line, cl + 1, sizeof(line));
        vt_append(line, ", Col ", sizeof(line));
        append_int(line, col, sizeof(line));
        vt_append(line, "  ", sizeof(line));
        vt_append(line, overwrite_mode ? "OVR" : "INS", sizeof(line));
        vt_append(line, "  ", sizeof(line));
        vt_append(line, wrap_on ? "Wrap" : "NoWrap", sizeof(line));
        vt_append(line, "  ", sizeof(line));
        append_int(line, text_len, sizeof(line));
        vt_append(line, " B", sizeof(line));
        if (modified)
            vt_append(line, " *", sizeof(line));
        if (status_msg[0]) {
            vt_append(line, "  | ", sizeof(line));
            vt_append(line, status_msg, sizeof(line));
        }
        s_text(&surf, 8, sy + 4, line, C_BLACK, C_BTN_FACE);
    }
    ed_damage(0, sy, client_w, STATUS_H);
}

static void render_all(void) {
    update_layout();
    render_editor();
    draw_toolbar();
    draw_status();
    win->dmg_x = 0;
    win->dmg_y = 0;
    win->dmg_w = 0;
    win->dmg_h = 0;
    win->dirty++;
}

/* ─── Заголовок ───────────────────────────────────────────────────────── */

static const char *base_name(const char *path) {
    const char *p = path;
    const char *last = path;
    while (*p) {
        if (*p == '/')
            last = p + 1;
        p++;
    }
    return last;
}

static void update_title(void) {
    char t[32];
    const char *base = file_path[0] ? base_name(file_path) : "untitled";
    int i, n;
    int changed = 0;
    if (!base[0])
        base = "untitled";
    t[0] = 0;
    vt_append(t, "VITAWM - ", sizeof(t));
    if (modified)
        vt_append(t, "*", sizeof(t));
    vt_append(t, base, sizeof(t));
    n = vt_strlen(t);
    if (n > 31) n = 31;
    for (i = 0; i < 32; i++) {
        char c = i < n ? t[i] : 0;
        if (win->title[i] != c) {
            win->title[i] = c;
            changed = 1;
        }
    }
    if (changed)
        win->dirty++;
}

/* ─── Редактирование файла ────────────────────────────────────────────── */

static int raw_insert(int at, const char *s, int n) {
    if (at < 0 || at > text_len || n < 0 || text_len + n > TEXT_MAX)
        return 0;
    mem_move_bytes(text + at + n, text + at, text_len - at + 1);
    mem_copy_bytes(text + at, s, n);
    text_len += n;
    text[text_len] = 0;
    return 1;
}

static int raw_remove(int at, int n) {
    if (at < 0 || n < 0 || at + n > text_len)
        return 0;
    mem_move_bytes(text + at, text + at + n, text_len - at - n + 1);
    text_len -= n;
    text[text_len] = 0;
    return 1;
}

static void after_edit(void) {
    rebuild_lines();
    update_layout();
    if (cur < 0) cur = 0;
    if (cur > text_len) cur = text_len;
    if (sel_anchor < 0) sel_anchor = 0;
    if (sel_anchor > text_len) sel_anchor = text_len;
    if (!sel_active)
        sel_anchor = cur;
    prefer_valid = 0;
    ensure_cursor_visible();
    render_editor();
    draw_status();
    update_title();
}

static int remove_selection_raw(void) {
    int lo, hi;
    get_selection(&lo, &hi);
    if (lo >= hi)
        return 0;
    raw_remove(lo, hi - lo);
    cur = lo;
    sel_active = 0;
    sel_anchor = lo;
    modified = 1;
    return 1;
}

static void restore_state(const char *buf, int len, int c, int anch,
                          int sel, int mod, const char *msg) {
    if (len < 0) len = 0;
    if (len > TEXT_MAX) len = TEXT_MAX;
    mem_copy_bytes(text, buf, len);
    text_len = len;
    text[len] = 0;
    cur = c;
    if (cur < 0) cur = 0;
    if (cur > text_len) cur = text_len;
    sel_anchor = anch;
    if (sel_anchor < 0) sel_anchor = 0;
    if (sel_anchor > text_len) sel_anchor = text_len;
    sel_active = sel;
    modified = mod;
    prefer_valid = 0;
    rebuild_lines();
    update_layout();
    ensure_cursor_visible();
    vt_copy(status_msg, msg, sizeof(status_msg));
    render_editor();
    draw_status();
    update_title();
}

static void push_current_to_undo(void) {
    int h = undo_head;
    mem_copy_bytes(undo_buf[h], text, text_len);
    undo_len[h] = text_len;
    undo_cur[h] = cur;
    undo_anchor[h] = sel_anchor;
    undo_sel[h] = sel_active;
    undo_mod[h] = modified;
    undo_head = (h + 1) % UNDO_MAX;
    if (undo_count < UNDO_MAX) undo_count++;
}

static void push_current_to_redo(void) {
    int h = redo_head;
    mem_copy_bytes(redo_buf[h], text, text_len);
    redo_len[h] = text_len;
    redo_cur[h] = cur;
    redo_anchor[h] = sel_anchor;
    redo_sel[h] = sel_active;
    redo_mod[h] = modified;
    redo_head = (h + 1) % UNDO_MAX;
    if (redo_count < UNDO_MAX) redo_count++;
}

static void undo_push(void) {
    push_current_to_undo();
    redo_head = 0;
    redo_count = 0;
}

static void do_undo(void) {
    int h;
    if (undo_count <= 0) {
        vt_copy(status_msg, "Nothing to undo", sizeof(status_msg));
        draw_status();
        return;
    }
    push_current_to_redo();
    undo_head = (undo_head - 1 + UNDO_MAX) % UNDO_MAX;
    undo_count--;
    h = undo_head;
    restore_state(undo_buf[h], undo_len[h], undo_cur[h], undo_anchor[h],
                  undo_sel[h], undo_mod[h], "Undo");
}

static void do_redo(void) {
    int h;
    if (redo_count <= 0) {
        vt_copy(status_msg, "Nothing to redo", sizeof(status_msg));
        draw_status();
        return;
    }
    push_current_to_undo();
    redo_head = (redo_head - 1 + UNDO_MAX) % UNDO_MAX;
    redo_count--;
    h = redo_head;
    restore_state(redo_buf[h], redo_len[h], redo_cur[h], redo_anchor[h],
                  redo_sel[h], redo_mod[h], "Redo");
}

static void copy_selection_to_clip(int cut) {
    int lo, hi, n, i;
    get_selection(&lo, &hi);
    if (lo >= hi) {
        vt_copy(status_msg, "No selection", sizeof(status_msg));
        draw_status();
        return;
    }
    n = hi - lo;
    if (n > TEXT_MAX) n = TEXT_MAX;
    for (i = 0; i < n; i++)
        clip_buf[i] = text[lo + i];
    clip_len = n;
    clip_buf[n] = 0;
    if (cut) {
        undo_push();
        raw_remove(lo, n);
        cur = lo;
        sel_anchor = lo;
        sel_active = 0;
        modified = 1;
        vt_copy(status_msg, "Cut", sizeof(status_msg));
        after_edit();
    } else {
        vt_copy(status_msg, "Copied to clipboard", sizeof(status_msg));
        draw_status();
    }
}

static void paste_clipboard(void) {
    int lo, hi, seln, base;
    if (clip_len <= 0) {
        vt_copy(status_msg, "Clipboard empty", sizeof(status_msg));
        draw_status();
        return;
    }
    get_selection(&lo, &hi);
    seln = (lo < hi) ? (hi - lo) : 0;
    base = text_len - seln;
    if (base + clip_len > TEXT_MAX) {
        vt_copy(status_msg, "File too large", sizeof(status_msg));
        draw_status();
        return;
    }
    undo_push();
    if (seln > 0)
        remove_selection_raw();
    if (!raw_insert(cur, clip_buf, clip_len)) {
        vt_copy(status_msg, "Paste failed", sizeof(status_msg));
        draw_status();
        return;
    }
    cur += clip_len;
    sel_active = 0;
    sel_anchor = cur;
    modified = 1;
    vt_copy(status_msg, "Pasted", sizeof(status_msg));
    after_edit();
}

static void insert_codepoint(unsigned int cp) {
    char bytes[4];
    int n, next;
    if (cp == '\r')
        cp = '\n';
    if (cp < 0x20 && cp != '\n' && cp != '\t')
        return;
    if (cp == 0x7F)
        return;
    undo_push();
    if (sel_active)
        remove_selection_raw();
    if (overwrite_mode && cur < text_len && text[cur] != '\n' && cp != '\n') {
        unsigned int oldcp;
        next = decode_utf8_at(cur, text_len, &oldcp);
        if (next > cur)
            raw_remove(cur, next - cur);
    }
    n = encode_utf8(cp, bytes);
    if (raw_insert(cur, bytes, n)) {
        cur += n;
        sel_active = 0;
        sel_anchor = cur;
        modified = 1;
        status_msg[0] = 0;
        after_edit();
    }
}

static int load_file(const char *path) {
    int n, r, w, fd;
    if (!path || !path[0]) {
        undo_count = undo_head = 0;
        redo_count = redo_head = 0;
        clip_len = 0;
        text_len = 0;
        text[0] = 0;
        file_path[0] = 0;
        modified = 0;
        status_msg[0] = 0;
        return 1;
    }
    fd = (int)abi_open(path, O_RDONLY);
    if (fd < 0) {
        vt_copy(status_msg, fd == -2 ? "Permission denied" : "Cannot read file",
                sizeof(status_msg));
        return 0;
    }
    n = (int)abi_read(fd, text, (unsigned long)TEXT_MAX);
    abi_close(fd);
    if (n < 0) {
        vt_copy(status_msg, n == -2 ? "Permission denied" : "Cannot read file",
                sizeof(status_msg));
        return 0;
    }
    undo_count = undo_head = 0;
    redo_count = redo_head = 0;
    clip_len = 0;
    status_msg[0] = 0;
    vt_copy(file_path, path, sizeof(file_path));
    text_len = n;
    text[text_len] = 0;
    /* Нормализуем переводы строк CRLF/CR -> LF. */
    r = 0;
    w = 0;
    while (r < text_len) {
        char c = text[r++];
        if (c == '\r') {
            if (r < text_len && text[r] == '\n')
                r++;
            text[w++] = '\n';
        } else {
            text[w++] = c;
        }
    }
    text_len = w;
    text[text_len] = 0;
    modified = 0;
    if (n >= TEXT_MAX)
        vt_copy(status_msg, "File truncated to 64 KiB", sizeof(status_msg));
    return 1;
}

static int resolve_save_path(const char *in, char *out, int cap) {
    if (in[0] == '/') {
        vt_copy(out, in, cap);
        return out[0] != 0;
    }
    {
        char user[64];
        if (abi_whoami(user, sizeof(user)) > 0 && user[0]) {
            out[0] = 0;
            vt_append(out, "/home/", cap);
            vt_append(out, user, cap);
            vt_append(out, "/", cap);
            vt_append(out, in, cap);
            return 1;
        }
    }
    vt_copy(out, "/", cap);
    vt_append(out, in, cap);
    return 1;
}

static int save_to_path(const char *path) {
    int r, fd;
    fd = (int)abi_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        vt_copy(status_msg, fd == -2 ? "Permission denied" : "Save failed",
                sizeof(status_msg));
        return 0;
    }
    r = (int)abi_write(fd, text, (unsigned long)text_len);
    abi_close(fd);
    if (r < 0 || r != text_len) {
        vt_copy(status_msg, r == -2 ? "Permission denied" : "Save failed",
                sizeof(status_msg));
        return 0;
    }
    modified = 0;
    vt_copy(status_msg, "Saved", sizeof(status_msg));
    return 1;
}

static void save_action(void) {
    if (!file_path[0]) {
        prompt_start_saveas();
        return;
    }
    save_to_path(file_path);
    draw_status();
    update_title();
}

/* ─── Строка ввода пути (Save As) ─────────────────────────────────────── */

static void prompt_start_saveas(void) {
    char def[PATH_MAX];
    int i;
    erase_caret();
    prompt_mode = PROMPT_SAVEAS;
    dialog_msg[0] = 0;
    if (file_path[0]) {
        vt_copy(prompt_buf, file_path, sizeof(prompt_buf));
    } else {
        char user[64];
        def[0] = 0;
        if (abi_whoami(user, sizeof(user)) > 0 && user[0]) {
            vt_append(def, "/home/", sizeof(def));
            vt_append(def, user, sizeof(def));
            vt_append(def, "/untitled.txt", sizeof(def));
        } else {
            vt_append(def, "/untitled.txt", sizeof(def));
        }
        vt_copy(prompt_buf, def, sizeof(prompt_buf));
    }
    prompt_len = vt_strlen(prompt_buf);
    prompt_cursor = prompt_len;
    for (i = 0; i < prompt_len; i++) {
        if (prompt_buf[i] == 0) {
            prompt_len = i;
            prompt_cursor = i;
            break;
        }
    }
    draw_status();
}

static void prompt_start_open(void) {
    char def[PATH_MAX];
    char user[64];
    erase_caret();
    prompt_mode = PROMPT_OPEN;
    dialog_msg[0] = 0;
    def[0] = 0;
    if (abi_whoami(user, sizeof(user)) > 0 && user[0]) {
        vt_append(def, "/home/", sizeof(def));
        vt_append(def, user, sizeof(def));
        vt_append(def, "/", sizeof(def));
    } else {
        vt_append(def, "/", sizeof(def));
    }
    vt_copy(prompt_buf, def, sizeof(prompt_buf));
    prompt_len = vt_strlen(prompt_buf);
    prompt_cursor = prompt_len;
    render_editor();
    draw_status();
}

static void prompt_cancel(void) {
    prompt_mode = 0;
    dialog_msg[0] = 0;
    vt_copy(status_msg, "Cancelled", sizeof(status_msg));
    render_editor();
    draw_status();
}

static void reset_after_load(void) {
    rebuild_lines();
    update_layout();
    cur = 0;
    sel_anchor = 0;
    sel_active = 0;
    prefer_valid = 0;
    top_line = 0;
    top_sub = 0;
    scroll_x = 0;
    update_title();
}

static void prompt_confirm(void) {
    char out[PATH_MAX];
    if (prompt_mode == PROMPT_OPEN) {
        if (!prompt_buf[0]) {
            vt_copy(dialog_msg, "Empty path", sizeof(dialog_msg));
            render_editor();
            draw_status();
            return;
        }
        if (!resolve_save_path(prompt_buf, out, sizeof(out))) {
            vt_copy(dialog_msg, "Bad path", sizeof(dialog_msg));
            render_editor();
            draw_status();
            return;
        }
        if (!load_file(out)) {
            vt_copy(dialog_msg, "Cannot open file", sizeof(dialog_msg));
            render_editor();
            draw_status();
            return;
        }
        prompt_mode = 0;
        dialog_msg[0] = 0;
        reset_after_load();
        render_all();
        return;
    }
    prompt_mode = 0;
    if (!prompt_buf[0]) {
        vt_copy(status_msg, "Empty path", sizeof(status_msg));
        render_editor();
        draw_status();
        return;
    }
    if (!resolve_save_path(prompt_buf, out, sizeof(out))) {
        vt_copy(status_msg, "Bad path", sizeof(status_msg));
        render_editor();
        draw_status();
        return;
    }
    if (save_to_path(out))
        vt_copy(file_path, out, sizeof(file_path));
    render_editor();
    draw_status();
    update_title();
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
            prompt_cursor = utf8_prev_byte(prompt_cursor);
        draw_status();
        return;
    }
    if (key == K_RIGHT) {
        if (prompt_cursor < prompt_len) {
            int next = prompt_cursor + 1;
            while (next < prompt_len &&
                   (((unsigned char)prompt_buf[next]) & 0xC0) == 0x80)
                next++;
            prompt_cursor = next;
        }
        draw_status();
        return;
    }
    if (key == K_HOME) {
        prompt_cursor = 0;
        draw_status();
        return;
    }
    if (key == K_END) {
        prompt_cursor = prompt_len;
        draw_status();
        return;
    }
    if (key == 0x08) {
        int prev;
        int i;
        if (prompt_cursor <= 0)
            return;
        prev = prompt_cursor - 1;
        while (prev > 0 &&
               (((unsigned char)prompt_buf[prev]) & 0xC0) == 0x80)
            prev--;
        for (i = prev; i + (prompt_cursor - prev) < prompt_len; i++)
            prompt_buf[i] = prompt_buf[i + (prompt_cursor - prev)];
        prompt_len -= prompt_cursor - prev;
        prompt_buf[prompt_len] = 0;
        prompt_cursor = prev;
        draw_status();
        return;
    }
    if (key == K_DELETE || key == 0x7F) {
        int next, i, bytes;
        if (prompt_cursor >= prompt_len)
            return;
        next = prompt_cursor + 1;
        while (next < prompt_len &&
               (((unsigned char)prompt_buf[next]) & 0xC0) == 0x80)
            next++;
        bytes = next - prompt_cursor;
        for (i = prompt_cursor; i + bytes <= prompt_len; i++)
            prompt_buf[i] = prompt_buf[i + bytes];
        prompt_len -= bytes;
        if (prompt_len < 0) prompt_len = 0;
        prompt_buf[prompt_len] = 0;
        draw_status();
        return;
    }
    if (ctrl_down)
        return;
    if (key >= 0x20 && key <= 0x10FFFF) {
        char u[4];
        int n = encode_utf8(key, u);
        int i;
        if (prompt_len + n >= PROMPT_MAX)
            return;
        for (i = prompt_len; i >= prompt_cursor; i--)
            prompt_buf[i + n] = prompt_buf[i];
        for (i = 0; i < n; i++)
            prompt_buf[prompt_cursor + i] = u[i];
        prompt_len += n;
        prompt_cursor += n;
        draw_status();
    }
}

/* ─── Движение курсора ────────────────────────────────────────────────── */

static void move_cursor_to(int pos, int extend, int keep_prefer) {
    int old = cur;
    if (pos < 0) pos = 0;
    if (pos > text_len) pos = text_len;
    if (extend) {
        if (!sel_active) {
            sel_anchor = old;
            sel_active = 1;
        }
    } else {
        sel_active = 0;
        sel_anchor = pos;
    }
    cur = pos;
    if (cur == old && !extend && !sel_active) {
        /* всё равно перерисуем статус/каретку */
    }
    if (!keep_prefer)
        prefer_valid = 0;
    ensure_cursor_visible();
    render_editor();
    draw_status();
}

static void move_horizontal(int dir, int extend) {
    int pos = cur;
    if (dir < 0)
        pos = utf8_prev_byte(cur);
    else
        pos = utf8_next_byte(cur, text_len);
    move_cursor_to(pos, extend, 0);
}

static int word_left_pos(int pos) {
    int p = pos;
    while (p > 0) {
        int prev = utf8_prev_byte(p);
        unsigned int cp = cp_at(prev, 0);
        if (is_space_cp(cp))
            p = prev;
        else
            break;
    }
    while (p > 0) {
        int prev = utf8_prev_byte(p);
        unsigned int cp = cp_at(prev, 0);
        if (!is_space_cp(cp))
            p = prev;
        else
            break;
    }
    return p;
}

static int word_right_pos(int pos) {
    int p = pos;
    while (p < text_len) {
        int next;
        unsigned int cp = cp_at(p, &next);
        if (is_space_cp(cp))
            p = next;
        else
            break;
    }
    while (p < text_len) {
        int next;
        unsigned int cp = cp_at(p, &next);
        if (!is_space_cp(cp))
            p = next;
        else
            break;
    }
    return p;
}

static void move_vertical(int dir, int extend) {
    int cl = line_of_offset(cur);
    int cell;
    int target_line;
    int target_cell;
    int target;
    if (!prefer_valid) {
        prefer_col = cells_upto(line_start(cl), cur);
        prefer_valid = 1;
    }
    cell = prefer_col;
    if (dir < 0) {
        if (cl <= 0)
            target_line = 0;
        else
            target_line = cl - 1;
    } else {
        if (cl + 1 >= line_count)
            target_line = line_count - 1;
        else
            target_line = cl + 1;
    }
    target_cell = cell;
    target = offset_from_cell(target_line, target_cell);
    move_cursor_to(target, extend, 1);
}

static void move_page(int dir, int extend) {
    int cl = line_of_offset(cur);
    int cell = cells_upto(line_start(cl), cur);
    int step = view_rows > 1 ? view_rows - 1 : 1;
    int target_line;
    if (!prefer_valid) {
        prefer_col = cell;
        prefer_valid = 1;
    }
    if (wrap_on) {
        int abs = 0, total = 0, l;
        int col = cell % text_cols;
        int seg = cell / text_cols;
        int target_seg = 0;
        int acc = 0;
        for (l = 0; l < cl; l++)
            abs += line_visual_rows(l);
        abs += seg;
        for (l = 0; l < line_count; l++)
            total += line_visual_rows(l);
        abs += dir * step;
        if (abs < 0)
            abs = 0;
        if (abs >= total)
            abs = total > 0 ? total - 1 : 0;
        target_line = 0;
        for (l = 0; l < line_count; l++) {
            int lr = line_visual_rows(l);
            if (abs < acc + lr) {
                target_line = l;
                target_seg = abs - acc;
                break;
            }
            acc += lr;
        }
        {
            int target_cell = target_seg * text_cols + col;
            int maxc = line_cells(target_line);
            if (target_cell > maxc)
                target_cell = maxc;
            move_cursor_to(offset_from_cell(target_line, target_cell), extend, 1);
        }
        return;
    }
    target_line = cl + dir * step;
    if (target_line < 0) target_line = 0;
    if (target_line >= line_count) target_line = line_count - 1;
    move_cursor_to(offset_from_cell(target_line, prefer_col), extend, 1);
}

/* ─── Операции форматирования ─────────────────────────────────────────── */

static int starts_with(int at, const char *s) {
    int i = 0;
    while (s[i]) {
        if (at + i >= text_len || text[at + i] != s[i])
            return 0;
        i++;
    }
    return 1;
}

static void toggle_wrap_inline(const char *open, const char *close) {
    int ol = vt_strlen(open), cl = vt_strlen(close);
    int lo, hi;
    get_selection(&lo, &hi);
    undo_push();
    if (lo < hi) {
        int wrapped = 0;
        if (hi - lo >= ol + cl && starts_with(lo, open) &&
            starts_with(hi - cl, close)) {
            raw_remove(hi - cl, cl);
            raw_remove(lo, ol);
            cur = hi - cl - ol;
            sel_anchor = lo;
            sel_active = 1;
            wrapped = 1;
        } else if (lo >= ol && hi + cl <= text_len &&
                   starts_with(lo - ol, open) &&
                   starts_with(hi, close)) {
            raw_remove(hi, cl);
            raw_remove(lo - ol, ol);
            cur = hi - ol;
            sel_anchor = lo - ol;
            sel_active = 1;
            wrapped = 1;
        }
        if (wrapped) {
            vt_copy(status_msg, "Removed formatting", sizeof(status_msg));
        } else {
            if (text_len + ol + cl > TEXT_MAX) {
                vt_copy(status_msg, "File too large", sizeof(status_msg));
                draw_status();
                return;
            }
            raw_insert(hi, close, cl);
            raw_insert(lo, open, ol);
            sel_anchor = lo;
            cur = hi + ol + cl;
            sel_active = 1;
            vt_copy(status_msg, "Formatted", sizeof(status_msg));
        }
        modified = 1;
        after_edit();
    } else {
        char both[16];
        int n = 0, i;
        if (ol + cl >= (int)sizeof(both))
            return;
        if (cur >= ol && cur + cl <= text_len &&
            starts_with(cur - ol, open) && starts_with(cur, close)) {
            raw_remove(cur, cl);
            raw_remove(cur - ol, ol);
            cur -= ol;
            sel_anchor = cur;
            sel_active = 0;
            modified = 1;
            vt_copy(status_msg, "Removed formatting", sizeof(status_msg));
            after_edit();
            return;
        }
        for (i = 0; i < ol; i++) both[n++] = open[i];
        for (i = 0; i < cl; i++) both[n++] = close[i];
        if (raw_insert(cur, both, n)) {
            cur += ol;
            sel_anchor = cur;
            sel_active = 0;
            modified = 1;
            vt_copy(status_msg, "Inserted formatting marks", sizeof(status_msg));
            after_edit();
        }
    }
}

static void toggle_line_prefix(const char *prefix) {
    int plen = vt_strlen(prefix);
    int lo, hi;
    int start_line, end_line;
    int had_sel = sel_active;
    int old_cell;
    int all_have = 1;
    int idx;

    get_selection(&lo, &hi);
    if (had_sel && lo < hi) {
        start_line = line_of_offset(lo);
        if (hi > lo && hi > 0 && text[hi - 1] == '\n')
            end_line = line_of_offset(hi - 1);
        else
            end_line = line_of_offset(hi);
    } else {
        start_line = line_of_offset(cur);
        end_line = start_line;
        had_sel = 0;
    }
    if (end_line >= line_count) end_line = line_count - 1;
    for (idx = start_line; idx <= end_line; idx++) {
        int ls = line_start(idx);
        int le = line_end(idx);
        if (le - ls < plen || !starts_with(ls, prefix)) {
            all_have = 0;
            break;
        }
    }
    old_cell = cells_upto(line_start(start_line), cur);
    undo_push();

    if (all_have) {
        for (idx = end_line; idx >= start_line; idx--) {
            int ls = line_off[idx];
            raw_remove(ls, plen);
        }
        vt_copy(status_msg, "Prefix removed", sizeof(status_msg));
    } else {
        for (idx = end_line; idx >= start_line; idx--) {
            int ls = line_off[idx];
            raw_insert(ls, prefix, plen);
        }
        vt_copy(status_msg, "Prefix added", sizeof(status_msg));
    }
    modified = 1;
    rebuild_lines();
    update_layout();
    if (had_sel && lo < hi) {
        int new_lo = line_start(start_line);
        int new_hi = line_end(end_line);
        sel_anchor = new_lo;
        cur = new_hi;
        sel_active = 1;
    } else {
        int delta = all_have ? -plen : plen;
        int new_cell = old_cell + delta;
        int cl = start_line;
        if (cl >= line_count) cl = line_count - 1;
        if (new_cell < 0) new_cell = 0;
        cur = offset_from_cell(cl, new_cell);
        sel_anchor = cur;
        sel_active = 0;
    }
    prefer_valid = 0;
    ensure_cursor_visible();
    render_editor();
    draw_status();
    update_title();
}

static void change_case(int upper) {
    int lo, hi;
    int changed = 0;
    int p;
    get_selection(&lo, &hi);
    if (!(lo < hi)) {
        int cl = line_of_offset(cur);
        lo = line_start(cl);
        hi = line_end(cl);
        if (lo == hi) {
            vt_copy(status_msg, "Nothing to change", sizeof(status_msg));
            draw_status();
            return;
        }
    }
    p = lo;
    while (p < hi) {
        int next;
        unsigned int cp = cp_at(p, &next);
        unsigned int ncp = upper ? cp_to_upper(cp) : cp_to_lower(cp);
        if (ncp != cp) {
            char enc[4];
            int en = encode_utf8(ncp, enc);
            if (en == next - p) {
                changed = 1;
                break;
            }
        }
        p = next;
    }
    if (!changed) {
        vt_copy(status_msg, "No letters changed", sizeof(status_msg));
        draw_status();
        return;
    }
    undo_push();
    p = lo;
    while (p < hi) {
        int next;
        unsigned int cp = cp_at(p, &next);
        unsigned int ncp = upper ? cp_to_upper(cp) : cp_to_lower(cp);
        if (ncp != cp) {
            char enc[4];
            int en = encode_utf8(ncp, enc);
            if (en == next - p) {
                int i;
                for (i = 0; i < en; i++)
                    text[p + i] = enc[i];
            }
        }
        p = next;
    }
    modified = 1;
    vt_copy(status_msg, upper ? "UPPERCASE" : "lowercase",
            sizeof(status_msg));
    after_edit();
}

static void indent_lines(int outdent) {
    int lo, hi;
    int start_line, end_line;
    int idx;
    int had_sel;
    int old_cell;
    int cur_line;
    get_selection(&lo, &hi);
    had_sel = (lo < hi);
    if (had_sel) {
        start_line = line_of_offset(lo);
        if (hi > 0 && text[hi - 1] == '\n')
            end_line = line_of_offset(hi - 1);
        else
            end_line = line_of_offset(hi);
    } else {
        start_line = line_of_offset(cur);
        end_line = start_line;
    }
    cur_line = line_of_offset(cur);
    old_cell = cells_upto(line_start(cur_line), cur);
    undo_push();

    if (!outdent) {
        for (idx = end_line; idx >= start_line; idx--) {
            int ls = line_off[idx];
            raw_insert(ls, "\t", 1);
        }
        vt_copy(status_msg, "Indented", sizeof(status_msg));
    } else {
        for (idx = end_line; idx >= start_line; idx--) {
            int ls = line_off[idx];
            int le = line_end(idx);
            if (ls < le && text[ls] == '\t') {
                raw_remove(ls, 1);
            } else {
                int n = 0;
                while (ls + n < le && n < TAB_WIDTH && text[ls + n] == ' ')
                    n++;
                if (n > 0)
                    raw_remove(ls, n);
            }
        }
        vt_copy(status_msg, "Outdented", sizeof(status_msg));
    }
    modified = 1;
    rebuild_lines();
    update_layout();
    if (had_sel) {
        sel_anchor = line_start(start_line);
        cur = line_end(end_line);
        sel_active = 1;
    } else {
        int new_cell = old_cell + (outdent ? -TAB_WIDTH : TAB_WIDTH);
        if (new_cell < 0) new_cell = 0;
        if (cur_line >= line_count) cur_line = line_count - 1;
        cur = offset_from_cell(cur_line, new_cell);
        sel_anchor = cur;
        sel_active = 0;
    }
    prefer_valid = 0;
    ensure_cursor_visible();
    render_editor();
    draw_status();
    update_title();
}

static void toolbar_action(int idx) {
    if (help_open)
        help_open = 0;
    switch (idx) {
    case TB_SAVE:
        save_action();
        break;
    case TB_BOLD:
        toggle_wrap_inline("**", "**");
        break;
    case TB_ITALIC:
        toggle_wrap_inline("*", "*");
        break;
    case TB_UNDER:
        toggle_wrap_inline("_", "_");
        break;
    case TB_H1:
        toggle_line_prefix("# ");
        break;
    case TB_LIST:
        toggle_line_prefix("- ");
        break;
    case TB_UPPER:
        change_case(1);
        break;
    case TB_LOWER:
        change_case(0);
        break;
    case TB_WRAP:
        wrap_on = !wrap_on;
        if (!wrap_on)
            top_sub = 0;
        vt_copy(status_msg, wrap_on ? "Word wrap on" : "Word wrap off",
                sizeof(status_msg));
        ensure_cursor_visible();
        render_editor();
        draw_toolbar();
        draw_status();
        break;
    default:
        break;
    }
}

/* ─── Клавиатура ──────────────────────────────────────────────────────── */

static void close_window(void) {
    if (win) {
        win->close_req = 1;
        win->dirty++;
    }
}

static void handle_key(unsigned int key) {
    if (help_open) {
        if (key == 0x1B || key == K_F1 || key == K_F10) {
            help_open = 0;
            render_editor();
        }
        return;
    }
    if (prompt_mode) {
        prompt_key(key);
        return;
    }
    if (key == 0x1B) {
        if (sel_active) {
            sel_active = 0;
            sel_anchor = cur;
            render_editor();
            draw_status();
        }
        return;
    }
    if (key == K_F1) {
        help_open = 1;
        render_editor();
        return;
    }
    if (key == K_F10) {
        close_window();
        return;
    }
    if (ctrl_down) {
        unsigned int lk = key;
        if (lk >= 'A' && lk <= 'Z')
            lk = lk - 'A' + 'a';
        if (lk == 'q') {
            close_window();
            return;
        }
        if (lk == 'o') {
            prompt_start_open();
            return;
        }
        if (lk == 's') {
            if (shift_down)
                prompt_start_saveas();
            else
                save_action();
            return;
        }
        if (lk == 'a') {
            sel_anchor = 0;
            cur = text_len;
            sel_active = (text_len > 0);
            prefer_valid = 0;
            ensure_cursor_visible();
            render_editor();
            draw_status();
            return;
        }
        if (lk == 'b') { toggle_wrap_inline("**", "**"); return; }
        if (lk == 'i') { toggle_wrap_inline("*", "*"); return; }
        if (lk == 'c') { copy_selection_to_clip(0); return; }
        if (lk == 'x') { copy_selection_to_clip(1); return; }
        if (lk == 'v') { paste_clipboard(); return; }
        if (lk == 'z') {
            if (shift_down)
                do_redo();
            else
                do_undo();
            return;
        }
        if (lk == 'y') { do_redo(); return; }
        if (lk == 'u') {
            if (shift_down) {
                change_case(1);
            } else {
                toggle_wrap_inline("_", "_");
            }
            return;
        }
        if (lk == 'l') {
            if (shift_down)
                change_case(0);
            else
                toggle_line_prefix("- ");
            return;
        }
        if (key == '1' || key == '!') {
            toggle_line_prefix("# ");
            return;
        }
        if (lk == 't') {
            toolbar_action(TB_WRAP);
            return;
        }
        if (key == K_HOME) { move_cursor_to(0, shift_down, 0); return; }
        if (key == K_END) { move_cursor_to(text_len, shift_down, 0); return; }
        if (key == K_LEFT) { move_cursor_to(word_left_pos(cur), shift_down, 0); return; }
        if (key == K_RIGHT) { move_cursor_to(word_right_pos(cur), shift_down, 0); return; }
        if (key == K_UP) { move_vertical(-1, shift_down); return; }
        if (key == K_DOWN) { move_vertical(1, shift_down); return; }
        return;
    }
    if (key == K_LEFT) { move_horizontal(-1, shift_down); return; }
    if (key == K_RIGHT) { move_horizontal(1, shift_down); return; }
    if (key == K_UP) { move_vertical(-1, shift_down); return; }
    if (key == K_DOWN) { move_vertical(1, shift_down); return; }
    if (key == K_HOME) {
        int cl = line_of_offset(cur);
        move_cursor_to(line_start(cl), shift_down, 0);
        return;
    }
    if (key == K_END) {
        int cl = line_of_offset(cur);
        move_cursor_to(line_end(cl), shift_down, 0);
        return;
    }
    if (key == K_PGUP) { move_page(-1, shift_down); return; }
    if (key == K_PGDN) { move_page(1, shift_down); return; }
    if (key == K_INSERT) {
        overwrite_mode = !overwrite_mode;
        draw_status();
        if (focused) {
            erase_caret();
            paint_caret();
        }
        return;
    }
    if (key == 0x08) {
        int lo, hi;
        get_selection(&lo, &hi);
        if (lo < hi) {
            undo_push();
            remove_selection_raw();
            after_edit();
            return;
        }
        if (cur > 0) {
            int p = utf8_prev_byte(cur);
            undo_push();
            raw_remove(p, cur - p);
            cur = p;
            modified = 1;
            after_edit();
        }
        return;
    }
    if (key == K_DELETE || key == 0x7F) {
        int lo, hi;
        get_selection(&lo, &hi);
        if (lo < hi) {
            undo_push();
            remove_selection_raw();
            after_edit();
            return;
        }
        if (cur < text_len) {
            int next = utf8_next_byte(cur, text_len);
            if (next > cur) {
                undo_push();
                raw_remove(cur, next - cur);
                modified = 1;
                after_edit();
            }
        }
        return;
    }
    if (key == '\r' || key == '\n') {
        insert_codepoint('\n');
        return;
    }
    if (key == '\t') {
        if (shift_down) {
            indent_lines(1);
        } else if (sel_active) {
            indent_lines(0);
        } else {
            insert_codepoint('\t');
        }
        return;
    }
    if (key >= 0x20 && key <= 0x10FFFF) {
        insert_codepoint(key);
        return;
    }
}

static void handle_scancode(unsigned int sc, int e0) {
    int base = (int)(sc & 0x7F);
    unsigned int key = 0;

    if (e0) {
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
        case 0x52: key = K_INSERT; break;
        case 0x53: key = K_DELETE; break;
        case 0x3B: key = K_F1; break;
        case 0x44: key = K_F10; break;
        default: break;
        }
    }
    if (!key && ctrl_down) {
        char letter = gfx_scancode_letter((unsigned int)base);
        if (letter)
            key = (unsigned int)letter;
    }
    if (!key) {
        unsigned int c = abi_kbtranslate_shift((unsigned int)base, shift_down);
        if (c != 0 && c <= 0x10FFFF)
            key = c;
    }
    if (key)
        handle_key(key);
}

static void drain_keys(void) {
    while (abi_kbhit())
        (void)abi_kbread();
    (void)abi_hotkey(HOTKEY_CTRL_C);
    (void)abi_hotkey(HOTKEY_DESK);
    ctrl_down = shift_down = e0_state = 0;
}

static void poll_keyboard(void) {
    if (abi_hotkey(HOTKEY_DESK))
        (void)0;
    if (abi_hotkey(HOTKEY_CTRL_C)) {
        if (!help_open && !prompt_mode)
            copy_selection_to_clip(0);
    }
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
        handle_scancode(sc, e0_state);
        e0_state = 0;
        if (win->close_req || win->magic != WIN_MAGIC)
            break;
    }
}

/* ─── Мышь ────────────────────────────────────────────────────────────── */

static void select_word_at(int off) {
    int start = off;
    int end = off;
    int old;
    unsigned int cp;
    if (start < text_len) {
        cp = cp_at(start, 0);
        if (!is_word_cp(cp)) {
            if (start > 0) {
                old = utf8_prev_byte(start);
                cp = cp_at(old, 0);
                if (is_word_cp(cp))
                    start = old;
            }
        }
    } else if (start > 0) {
        old = utf8_prev_byte(start);
        cp = cp_at(old, 0);
        if (is_word_cp(cp))
            start = old;
    }
    end = start;
    while (start > 0) {
        old = utf8_prev_byte(start);
        cp = cp_at(old, 0);
        if (!is_word_cp(cp))
            break;
        start = old;
    }
    while (end < text_len) {
        int next;
        cp = cp_at(end, &next);
        if (!is_word_cp(cp))
            break;
        end = next;
    }
    if (start < end) {
        sel_anchor = start;
        cur = end;
        sel_active = 1;
        prefer_valid = 0;
        ensure_cursor_visible();
        render_editor();
        draw_status();
    }
}

static void mouse_click(int lx, int ly) {
    int off;
    unsigned long long now = (unsigned long long)abi_ticks();
    if (help_open) {
        help_open = 0;
        render_editor();
        return;
    }
    if (prompt_mode) {
        if (prompt_mode == PROMPT_OPEN) {
            int btn = open_dialog_button_at(lx, ly);
            if (btn == 1)
                prompt_confirm();
            else if (btn == 2)
                prompt_cancel();
        }
        return;
    }
    if (ly < TOOLBAR_H) {
        int idx = tb_hit(lx, ly);
        if (idx >= 0) {
            tb_pressed = idx;
            draw_toolbar();
            toolbar_action(idx);
        }
        return;
    }
    if (ly < editor_y || ly >= editor_y + editor_h)
        return;
    off = offset_at_screen(lx, ly);
    if (off < 0)
        return;
    if (shift_down) {
        if (!sel_active) {
            sel_anchor = cur;
            sel_active = 1;
        }
    } else {
        sel_anchor = off;
        sel_active = 0;
    }
    cur = off;
    prefer_valid = 0;
    if (!shift_down && last_click_ok && last_click_off == off &&
        now - last_click_tick <= 400) {
        last_click_ok = 0;
        select_word_at(off);
        mouse_selecting = 0;
        return;
    }
    last_click_ok = 1;
    last_click_off = off;
    last_click_tick = now;
    mouse_selecting = 1;
    mouse_drag_anchor_active = sel_active;
    ensure_cursor_visible();
    render_editor();
    draw_status();
}

static void mouse_drag(int lx, int ly) {
    int off;
    if (!mouse_selecting || prompt_mode || help_open)
        return;
    if (ly < editor_y || ly >= editor_y + editor_h)
        return;
    off = offset_at_screen(lx, ly);
    if (off < 0)
        return;
    if (off == cur)
        return;
    if (!sel_active) {
        sel_anchor = cur;
        sel_active = 1;
    }
    cur = off;
    prefer_valid = 0;
    ensure_cursor_visible();
    render_editor();
    draw_status();
}

static void poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    unsigned int b, seq;
    int lx, ly, wheel_delta;
    if (m->magic != MOUSE_MAGIC)
        return;
    wheel_delta = (int)m->wheel - (int)last_mouse_wheel;
    last_mouse_wheel = (unsigned int)m->wheel;
    lx = m->x - win->x;
    ly = m->y - (win->y + WIN_TITLE_H);
    if (wheel_delta != 0 && focused && !prompt_mode && !help_open &&
        lx >= 0 && ly >= editor_y && ly < editor_y + editor_h &&
        lx < client_w) {
        scroll_view_rows(wheel_delta * WHEEL_ROWS);
        render_editor();
        draw_status();
    }
    seq = m->seq;
    if (seq == last_mouse_seq)
        return;
    last_mouse_seq = seq;
    b = m->buttons;
    if ((b & MOUSE_LEFT) && !(prev_mouse_buttons & MOUSE_LEFT)) {
        if (lx >= 0 && ly >= 0 && lx < client_w && ly < client_h) {
            if (focused) {
                mouse_click(lx, ly);
            } else {
                pending_click = 1;
                pending_click_x = lx;
                pending_click_y = ly;
            }
        }
    } else if ((b & MOUSE_LEFT) && mouse_selecting) {
        if (focused)
            mouse_drag(lx, ly);
    } else if (!(b & MOUSE_LEFT)) {
        mouse_selecting = 0;
        pending_click = 0;
        if (tb_pressed >= 0) {
            tb_pressed = -1;
            draw_toolbar();
        }
    }
    prev_mouse_buttons = b;
}

/* ─── Точка входа ─────────────────────────────────────────────────────── */

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int i;
    int last_w, last_h;
    int need_open_prompt = 0;
    int launched_by_wm;
    (void)vga_offset;

    if (argc > 2 && argv[1] && vu_streq(argv[1], "--can-open")) {
        VU_EXIT_CODE((argv[2] && ow_is_text_path(argv[2])) ? 0 : 1);
    }

    launched_by_wm = (argc > 1 && argv[1] && argv[1][0] >= '0' &&
                      argv[1][0] <= '9' && argv[1][1] == 0);
    if (!launched_by_wm) {
        /* Запуск без готового слота: просим WM создать окно по имени
         * приложения и запускаем себя уже с номером слота. */
        if (UI->magic == UI_MAGIC) {
            const char *p = (argc > 1 && argv[1]) ? argv[1] : "";
            const char *exe = "vitawm";
            const char *slot_str;
            const char *args[4];
            char slot_buf[4];
            int slot;
            unsigned int req;
            unsigned long long deadline;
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
            slot = (int)UI->open_slot;
            if (UI->open_done == req && slot >= 0 &&
                slot != (int)0xFFFFFFFFu) {
                slot_buf[0] = (char)('0' + (slot % 10));
                slot_buf[1] = 0;
                slot_str = slot_buf;
                args[0] = "vitawm";
                args[1] = slot_str;
                args[2] = p;
                args[3] = 0;
                abi_exec("vitawm", 3, args);
            }
        }
        return;
    }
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
    if (argc > 2 && argv[2] && argv[2][0])
        load_file(argv[2]);
    else {
        load_file(0);
        need_open_prompt = 1;
    }

    rebuild_lines();
    update_layout();
    cur = 0;
    sel_anchor = 0;
    sel_active = 0;
    prefer_valid = 0;
    top_line = 0;
    top_sub = 0;
    scroll_x = 0;
    update_title();
    focused = (win->flags & WIN_FOCUSED) != 0;
    last_w = (int)win->w;
    last_h = (int)win->h;
    last_mouse_seq = MOUSE->seq;
    last_mouse_wheel = MOUSE->wheel;
    prev_mouse_buttons = MOUSE->buttons;
    render_all();
    if (need_open_prompt)
        prompt_start_open();

    for (;;) {
        int now_focused;
        if (win->close_req || win->magic != WIN_MAGIC)
            break;
        if ((int)win->w != last_w || (int)win->h != last_h) {
            last_w = (int)win->w;
            last_h = (int)win->h;
            update_layout();
            ensure_cursor_visible();
            render_all();
        }
        now_focused = (win->flags & WIN_FOCUSED) != 0;
        if (now_focused != focused) {
            focused = now_focused;
            drain_keys();
            mouse_selecting = 0;
            if (focused && pending_click) {
                int px = pending_click_x, py = pending_click_y;
                pending_click = 0;
                mouse_click(px, py);
            } else if (!focused) {
                pending_click = 0;
            }
            render_editor();
            draw_status();
        }
        if (focused) {
            poll_keyboard();
            if (win->close_req || win->magic != WIN_MAGIC)
                break;
        }
        poll_mouse();
        if (!focused)
            abi_sleep(abi_ticks() + 1);
        else if (!abi_kbhit())
            abi_sleep(abi_ticks() + 1);
    }

    win->close_req = 1;
    win->dirty++;
}
