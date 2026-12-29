/* programs/term/vt.c — UTF-8 декодер, VT-парсер и экранная модель. */

#include "vt.h"

static struct vt_screen *active_screen(struct vt *vt) {
    return vt->alt_active ? &vt->alt : &vt->main;
}

void vt_mark_row(struct vt *vt, int row) {
    if (row >= 0 && row < VT_MAX_ROWS)
        vt->dirty_rows[row] = 1;
}

void vt_dirty_all(struct vt *vt) {
    int i;
    vt->dirty_all = 1;
    for (i = 0; i < VT_MAX_ROWS; i++)
        vt->dirty_rows[i] = 1;
}

unsigned char vt_glyph(unsigned int cp) {
    if (cp >= 0x20 && cp <= 0x7E) return (unsigned char)cp;
    if (cp == 0x0401) return 0xA8;
    if (cp == 0x0451) return 0xB8;
    if (cp >= 0x0410 && cp <= 0x044F)
        return (unsigned char)(cp - 0x0410 + 0xC0);
    if (cp >= 0xA0 && cp <= 0xFF) return (unsigned char)cp;
    return '?';
}

static unsigned char current_attr(struct vt *vt) {
    unsigned int fg = vt->cur_fg;
    unsigned int bg = vt->cur_bg;
    if (vt->bold && fg < 8)
        fg += 8;
    if (vt->inverse) {
        unsigned int t = fg;
        fg = bg;
        bg = t;
    }
    return (unsigned char)((bg << 4) | fg);
}

static void blank_cells(struct vt_cell *line, int from, int to, unsigned char attr) {
    int c;
    for (c = from; c < to; c++) {
        line[c].ch = ' ';
        line[c].attr = attr;
    }
}

static void reset_screen(struct vt_screen *s, int cols, int rows, unsigned char attr) {
    int r;
    for (r = 0; r < VT_MAX_ROWS; r++)
        blank_cells(s->cells[r], 0, VT_MAX_COLS, attr);
    s->cx = 0;
    s->cy = 0;
    s->wrap_pending = 0;
    s->scroll_top = 0;
    s->scroll_bot = rows - 1;
    s->cur_attr = attr;
    s->saved_x = 0;
    s->saved_y = 0;
    s->saved_attr = attr;
    (void)cols;
}

void vt_init(struct vt *vt, int cols, int rows) {
    int i;
    if (cols < 8) cols = 8;
    if (cols > VT_MAX_COLS) cols = VT_MAX_COLS;
    if (rows < 2) rows = 2;
    if (rows > VT_MAX_ROWS) rows = VT_MAX_ROWS;
    vt->cols = cols;
    vt->rows = rows;
    vt->cur_fg = 7;
    vt->cur_bg = 0;
    vt->bold = 0;
    vt->inverse = 0;
    vt->cur_attr = current_attr(vt);
    reset_screen(&vt->main, cols, rows, vt->cur_attr);
    reset_screen(&vt->alt, cols, rows, vt->cur_attr);
    vt->alt_active = 0;
    vt->sb_head = 0;
    vt->sb_count = 0;
    if (vt->sb_limit < 1 || vt->sb_limit > SB_LINES)
        vt->sb_limit = SB_LINES;
    vt->view_offset = 0;
    vt->cursor_visible = 1;
    vt->app_cursor_keys = 0;
    vt->state = VT_GROUND;
    vt->nparams = 0;
    vt->have_param = 0;
    vt->private_marker = 0;
    vt->csi_inter = 0;
    vt->ignore_next = 0;
    vt->osc_len = 0;
    vt->utf8_need = 0;
    vt->utf8_cp = 0;
    vt->reply_len = 0;
    vt->rendered_cx = -1;
    vt->rendered_cy = -1;
    for (i = 0; i < SB_LINES; i++)
        blank_cells(vt->sb[i].cells, 0, VT_MAX_COLS, vt->cur_attr);
    vt_dirty_all(vt);
}

void vt_resize(struct vt *vt, int cols, int rows) {
    struct vt_screen *s;
    int i, r, c, old_cols = vt->cols, old_rows = vt->rows;
    unsigned char attr = vt->cur_attr;
    if (cols < 8) cols = 8;
    if (cols > VT_MAX_COLS) cols = VT_MAX_COLS;
    if (rows < 2) rows = 2;
    if (rows > VT_MAX_ROWS) rows = VT_MAX_ROWS;
    if (cols == old_cols && rows == old_rows)
        return;

    /* Простой reflow: обрезаем/дополняем каждую строку, курсор зажимаем.
     * Полный пересчёт переносов при смене ширины в v1 не требуется. */
    for (i = 0; i < 2; i++) {
        s = i ? &vt->alt : &vt->main;
        struct vt_screen old;
        int keep_rows = old_rows < rows ? old_rows : rows;
        int keep_cols = old_cols < cols ? old_cols : cols;
        for (r = 0; r < VT_MAX_ROWS; r++)
            for (c = 0; c < VT_MAX_COLS; c++)
                old.cells[r][c] = s->cells[r][c];
        for (r = 0; r < rows; r++) {
            for (c = 0; c < keep_cols; c++)
                s->cells[r][c] = old.cells[r][c];
            blank_cells(s->cells[r], keep_cols, cols, attr);
        }
        if (s->cx >= cols) s->cx = cols - 1;
        if (s->cy >= rows) s->cy = rows - 1;
        s->scroll_top = 0;
        s->scroll_bot = rows - 1;
        s->wrap_pending = 0;
    }
    vt->cols = cols;
    vt->rows = rows;
    vt->view_offset = 0;
    vt_dirty_all(vt);
}

void vt_scroll_view(struct vt *vt, int delta) {
    int next;
    if (vt->alt_active) {
        vt->view_offset = 0;
        return;
    }
    next = vt->view_offset + delta;
    if (next < 0) next = 0;
    if (next > vt->sb_count) next = vt->sb_count;
    if (next != vt->view_offset) {
        vt->view_offset = next;
        vt_dirty_all(vt);
    }
}

void vt_set_scroll_limit(struct vt *vt, int lines) {
    if (lines < 1) lines = 1;
    if (lines > SB_LINES) lines = SB_LINES;
    vt->sb_limit = lines;
    if (vt->sb_count > lines)
        vt->sb_count = lines;
    if (vt->view_offset > vt->sb_count)
        vt->view_offset = vt->sb_count;
}

static void push_scrollback(struct vt *vt, struct vt_cell *line) {
    int idx;
    int limit = vt->sb_limit > 0 && vt->sb_limit <= SB_LINES ?
                vt->sb_limit : SB_LINES;
    if (vt->alt_active)
        return;
    idx = (vt->sb_head - 1 + SB_LINES) % SB_LINES;
    for (int c = 0; c < vt->cols; c++)
        vt->sb[idx].cells[c] = line[c];
    vt->sb_head = idx;
    if (vt->sb_count < limit)
        vt->sb_count++;
    if (vt->view_offset > 0 && vt->view_offset < vt->sb_count)
        vt->view_offset++;
}

static void scroll_up(struct vt *vt, int n) {
    struct vt_screen *s = active_screen(vt);
    int k, r, c;
    for (k = 0; k < n; k++) {
        int top = s->scroll_top, bot = s->scroll_bot;
        if (top == 0 && bot == vt->rows - 1)
            push_scrollback(vt, s->cells[top]);
        for (r = top; r < bot; r++)
            for (c = 0; c < vt->cols; c++)
                s->cells[r][c] = s->cells[r + 1][c];
        blank_cells(s->cells[bot], 0, vt->cols, vt->cur_attr);
    }
    vt_dirty_all(vt);
}

static void scroll_down(struct vt *vt, int n) {
    struct vt_screen *s = active_screen(vt);
    int k, r, c;
    for (k = 0; k < n; k++) {
        int top = s->scroll_top, bot = s->scroll_bot;
        for (r = bot; r > top; r--)
            for (c = 0; c < vt->cols; c++)
                s->cells[r][c] = s->cells[r - 1][c];
        blank_cells(s->cells[top], 0, vt->cols, vt->cur_attr);
    }
    vt_dirty_all(vt);
}

static void line_feed(struct vt *vt) {
    struct vt_screen *s = active_screen(vt);
    s->wrap_pending = 0;
    s->cy++;
    if (s->cy > s->scroll_bot) {
        scroll_up(vt, s->cy - s->scroll_bot);
        s->cy = s->scroll_bot;
    }
    vt_mark_row(vt, s->cy);
}

static void reverse_index(struct vt *vt) {
    struct vt_screen *s = active_screen(vt);
    s->wrap_pending = 0;
    if (s->cy == s->scroll_top) {
        scroll_down(vt, 1);
    } else {
        s->cy--;
    }
    vt_mark_row(vt, s->cy);
}

static void put_char(struct vt *vt, unsigned int cp) {
    struct vt_screen *s = active_screen(vt);
    if (cp < 0x20 || cp == 0x7F) {
        /* Управляющие приходят через vt_control(). */
        return;
    }
    if (s->wrap_pending) {
        s->cx = 0;
        line_feed(vt);
    }
    if (s->cy < 0) s->cy = 0;
    if (s->cy >= vt->rows) s->cy = vt->rows - 1;
    s->cells[s->cy][s->cx].ch = cp;
    s->cells[s->cy][s->cx].attr = vt->cur_attr;
    vt_mark_row(vt, s->cy);
    if (s->cx == vt->cols - 1) {
        s->wrap_pending = 1;
    } else {
        s->cx++;
    }
}

static void vt_control(struct vt *vt, unsigned char b) {
    struct vt_screen *s = active_screen(vt);
    switch (b) {
    case 0x1B:
        vt->state = VT_ESC;
        vt->utf8_need = 0;
        break;
    case 0x0D:
        s->cx = 0;
        s->wrap_pending = 0;
        break;
    case 0x0A:
    case 0x0B:
    case 0x0C:
        line_feed(vt);
        break;
    case 0x08:
        if (s->cx > 0) s->cx--;
        s->wrap_pending = 0;
        break;
    case 0x09:
        s->cx = (s->cx + 8) & ~7;
        if (s->cx >= vt->cols) s->cx = vt->cols - 1;
        s->wrap_pending = 0;
        break;
    case 0x18:
    case 0x1A:
        vt->state = VT_GROUND;
        vt->utf8_need = 0;
        break;
    default:
        break;
    }
}

static void save_cursor(struct vt *vt) {
    struct vt_screen *s = active_screen(vt);
    s->saved_x = s->cx;
    s->saved_y = s->cy;
    s->saved_attr = vt->cur_attr;
}

static void restore_cursor(struct vt *vt) {
    struct vt_screen *s = active_screen(vt);
    s->cx = s->saved_x;
    s->cy = s->saved_y;
    if (s->cx >= vt->cols) s->cx = vt->cols - 1;
    if (s->cy >= vt->rows) s->cy = vt->rows - 1;
    vt->cur_attr = s->saved_attr;
    vt_dirty_all(vt);
}

static void enter_alt(struct vt *vt, int on) {
    if (on == vt->alt_active)
        return;
    if (on) {
        save_cursor(vt);
        reset_screen(&vt->alt, vt->cols, vt->rows, vt->cur_attr);
        vt->alt_active = 1;
    } else {
        vt->alt_active = 0;
        restore_cursor(vt);
    }
    vt->view_offset = 0;
    vt_dirty_all(vt);
}

static void vt_esc(struct vt *vt, unsigned char b) {
    struct vt_screen *s = active_screen(vt);
    int i;
    switch (b) {
    case '[':
        vt->state = VT_CSI;
        vt->nparams = 0;
        vt->have_param = 0;
        vt->private_marker = 0;
        vt->csi_inter = 0;
        for (i = 0; i < VT_PARAM_MAX; i++) vt->params[i] = 0;
        break;
    case ']':
        vt->state = VT_OSC;
        vt->osc_len = 0;
        break;
    case 'P': case 'X': case '^': case '_':
        vt->state = VT_DCS_SKIP;
        break;
    case '(' : case ')': case '*': case '+':
        vt->ignore_next = 1;
        vt->state = VT_GROUND;
        break;
    case '7':
        save_cursor(vt);
        vt->state = VT_GROUND;
        break;
    case '8':
        restore_cursor(vt);
        vt->state = VT_GROUND;
        break;
    case 'D':
        line_feed(vt);
        vt->state = VT_GROUND;
        break;
    case 'M':
        reverse_index(vt);
        vt->state = VT_GROUND;
        break;
    case 'E':
        s->cx = 0;
        line_feed(vt);
        vt->state = VT_GROUND;
        break;
    case 'c':
        vt_init(vt, vt->cols, vt->rows);
        break;
    case '=': case '>': case '\\':
        vt->state = VT_GROUND;
        break;
    default:
        vt->state = VT_GROUND;
        break;
    }
}

static int csi_param(struct vt *vt, int idx, int def) {
    if (vt->nparams == 0 || idx >= vt->nparams)
        return def;
    return vt->params[idx];
}

static void csi_sgr(struct vt *vt) {
    int i;
    for (i = 0; i < vt->nparams; i++) {
        int p = vt->params[i];
        if (p == 0) {
            vt->cur_fg = 7; vt->cur_bg = 0;
            vt->bold = 0; vt->inverse = 0;
        } else if (p == 1) {
            vt->bold = 1;
        } else if (p == 2) {
            vt->bold = 0;
        } else if (p == 7) {
            vt->inverse = 1;
        } else if (p == 22) {
            vt->bold = 0;
        } else if (p == 27) {
            vt->inverse = 0;
        } else if (p >= 30 && p <= 37) {
            static const unsigned char map[8] = {0,4,2,6,1,5,3,7};
            vt->cur_fg = map[p - 30];
        } else if (p == 39) {
            vt->cur_fg = 7;
        } else if (p >= 40 && p <= 47) {
            static const unsigned char map[8] = {0,4,2,6,1,5,3,7};
            vt->cur_bg = map[p - 40];
        } else if (p == 49) {
            vt->cur_bg = 0;
        } else if (p >= 90 && p <= 97) {
            static const unsigned char map[8] = {8,12,10,14,9,13,11,15};
            vt->cur_fg = map[p - 90];
        } else if (p >= 100 && p <= 107) {
            static const unsigned char map[8] = {8,12,10,14,9,13,11,15};
            vt->cur_bg = map[p - 100];
        }
        /* 38;5;N, 38;2;... и прочие неподдерживаемые — пропускаем. */
        if (p == 38 || p == 48)
            i += (p == 38 || p == 48) ? 2 : 0;
    }
    vt->cur_attr = current_attr(vt);
}

static int fmt_u32(unsigned char *dst, unsigned int v) {
    char tmp[10];
    int n = 0, i;
    if (v == 0) {
        dst[0] = '0';
        return 1;
    }
    while (v > 0 && n < 10) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    for (i = 0; i < n; i++)
        dst[i] = (unsigned char)tmp[n - 1 - i];
    return n;
}

static void csi_final(struct vt *vt, unsigned char b) {
    struct vt_screen *s = active_screen(vt);
    int n = csi_param(vt, 0, 1);
    int m = csi_param(vt, 1, 1);
    int r, c;

    if (vt->csi_inter)
        return;

    if (b == 'm') {
        csi_sgr(vt);
        return;
    }
    if (b == 'h' || b == 'l') {
        int on = (b == 'h');
        if (vt->private_marker == '?') {
            int p = csi_param(vt, 0, 0);
            if (p == 25) {
                if (vt->cursor_visible != on) {
                    vt->cursor_visible = on;
                    vt_mark_row(vt, s->cy);
                }
            } else if (p == 1)
                vt->app_cursor_keys = on;
            else if (p == 1049 || p == 47 || p == 1047)
                enter_alt(vt, on);
        }
        return;
    }
    if (b == 'n') {
        int p = csi_param(vt, 0, 0);
        if (p == 6) {
            int len = 0;
            vt->reply[len++] = 0x1B;
            vt->reply[len++] = '[';
            len += (int)fmt_u32(vt->reply + len, (unsigned)(s->cy + 1));
            vt->reply[len++] = ';';
            len += (int)fmt_u32(vt->reply + len, (unsigned)(s->cx + 1));
            vt->reply[len++] = 'R';
            vt->reply_len = len;
        } else if (p == 5) {
            vt->reply[0] = 0x1B; vt->reply[1] = '[';
            vt->reply[2] = '0'; vt->reply[3] = 'n';
            vt->reply_len = 4;
        }
        return;
    }
    if (b == 'c') {
        static const unsigned char da[] = { 0x1B, '[', '?', '1', ';', '2', 'c' };
        for (r = 0; r < 7; r++) vt->reply[r] = da[r];
        vt->reply_len = 7;
        return;
    }
    if (vt->private_marker)
        return;

    switch (b) {
    case 'A': /* CUU */
        s->cy -= n;
        if (s->cy < s->scroll_top) s->cy = s->scroll_top;
        s->wrap_pending = 0;
        break;
    case 'B': /* CUD */
        s->cy += n;
        if (s->cy > s->scroll_bot) s->cy = s->scroll_bot;
        s->wrap_pending = 0;
        break;
    case 'C': /* CUF */
        s->cx += n;
        if (s->cx >= vt->cols) s->cx = vt->cols - 1;
        s->wrap_pending = 0;
        break;
    case 'D': /* CUB */
        s->cx -= n;
        if (s->cx < 0) s->cx = 0;
        s->wrap_pending = 0;
        break;
    case 'E': /* CNL */
        s->cy += n;
        if (s->cy > s->scroll_bot) s->cy = s->scroll_bot;
        s->cx = 0;
        s->wrap_pending = 0;
        break;
    case 'F': /* CPL */
        s->cy -= n;
        if (s->cy < s->scroll_top) s->cy = s->scroll_top;
        s->cx = 0;
        s->wrap_pending = 0;
        break;
    case 'G': /* CHA */
        s->cx = n - 1;
        if (s->cx < 0) s->cx = 0;
        if (s->cx >= vt->cols) s->cx = vt->cols - 1;
        s->wrap_pending = 0;
        break;
    case 'd': /* VPA */
        s->cy = n - 1;
        if (s->cy < 0) s->cy = 0;
        if (s->cy >= vt->rows) s->cy = vt->rows - 1;
        s->wrap_pending = 0;
        break;
    case 'H': case 'f': /* CUP */
        s->cy = n - 1;
        s->cx = m - 1;
        if (s->cy < 0) s->cy = 0;
        if (s->cy >= vt->rows) s->cy = vt->rows - 1;
        if (s->cx < 0) s->cx = 0;
        if (s->cx >= vt->cols) s->cx = vt->cols - 1;
        s->wrap_pending = 0;
        break;
    case 's':
        save_cursor(vt);
        break;
    case 'u':
        restore_cursor(vt);
        break;
    case 'J': /* ED */
        r = csi_param(vt, 0, 0);
        if (r == 2 || r == 3) {
            for (int row = 0; row < vt->rows; row++)
                blank_cells(s->cells[row], 0, vt->cols, vt->cur_attr);
            if (r == 3) {
                vt->sb_count = 0;
                vt->view_offset = 0;
            }
            vt_dirty_all(vt);
        } else if (r == 1) {
            for (int row = 0; row < s->cy; row++)
                blank_cells(s->cells[row], 0, vt->cols, vt->cur_attr);
            blank_cells(s->cells[s->cy], 0, s->cx + 1, vt->cur_attr);
            vt_dirty_all(vt);
        } else {
            blank_cells(s->cells[s->cy], s->cx, vt->cols, vt->cur_attr);
            for (int row = s->cy + 1; row < vt->rows; row++)
                blank_cells(s->cells[row], 0, vt->cols, vt->cur_attr);
            vt_dirty_all(vt);
        }
        break;
    case 'K': /* EL */
        r = csi_param(vt, 0, 0);
        if (r == 2)
            blank_cells(s->cells[s->cy], 0, vt->cols, vt->cur_attr);
        else if (r == 1)
            blank_cells(s->cells[s->cy], 0, s->cx + 1, vt->cur_attr);
        else
            blank_cells(s->cells[s->cy], s->cx, vt->cols, vt->cur_attr);
        vt_mark_row(vt, s->cy);
        break;
    case 'L': /* IL */
        if (n > vt->rows) n = vt->rows;
        if (s->cy >= s->scroll_top && s->cy <= s->scroll_bot) {
            for (int k = 0; k < n; k++) {
                for (r = s->scroll_bot; r > s->cy; r--)
                    for (c = 0; c < vt->cols; c++)
                        s->cells[r][c] = s->cells[r - 1][c];
                blank_cells(s->cells[s->cy], 0, vt->cols, vt->cur_attr);
            }
            vt_dirty_all(vt);
        }
        break;
    case 'M': /* DL */
        if (n > vt->rows) n = vt->rows;
        if (s->cy >= s->scroll_top && s->cy <= s->scroll_bot) {
            for (int k = 0; k < n; k++) {
                for (r = s->cy; r < s->scroll_bot; r++)
                    for (c = 0; c < vt->cols; c++)
                        s->cells[r][c] = s->cells[r + 1][c];
                blank_cells(s->cells[s->scroll_bot], 0, vt->cols, vt->cur_attr);
            }
            vt_dirty_all(vt);
        }
        break;
    case '@': /* ICH */
        for (c = vt->cols - 1; c >= s->cx + n; c--)
            s->cells[s->cy][c] = s->cells[s->cy][c - n];
        blank_cells(s->cells[s->cy], s->cx,
                    s->cx + n > vt->cols ? vt->cols : s->cx + n, vt->cur_attr);
        vt_mark_row(vt, s->cy);
        break;
    case 'P': /* DCH */
        for (c = s->cx; c + n < vt->cols; c++)
            s->cells[s->cy][c] = s->cells[s->cy][c + n];
        blank_cells(s->cells[s->cy],
                    vt->cols - n > s->cx ? vt->cols - n : s->cx, vt->cols, vt->cur_attr);
        vt_mark_row(vt, s->cy);
        break;
    case 'X': /* ECH */
        for (c = s->cx; c < vt->cols && c < s->cx + n; c++) {
            s->cells[s->cy][c].ch = ' ';
            s->cells[s->cy][c].attr = vt->cur_attr;
        }
        vt_mark_row(vt, s->cy);
        break;
    case 'S': /* SU */
        scroll_up(vt, n);
        break;
    case 'T': /* SD */
        scroll_down(vt, n);
        break;
    case 'r': /* DECSTBM */
        if (vt->nparams == 0) {
            s->scroll_top = 0;
            s->scroll_bot = vt->rows - 1;
        } else {
            int top = n - 1;
            int bot = m - 1;
            if (bot >= vt->rows) bot = vt->rows - 1;
            if (top < 0) top = 0;
            if (top < bot) {
                s->scroll_top = top;
                s->scroll_bot = bot;
            }
        }
        s->cx = 0;
        s->cy = 0;
        s->wrap_pending = 0;
        vt_dirty_all(vt);
        break;
    default:
        break;
    }
}

void vt_feed(struct vt *vt, const unsigned char *data, int len) {
    int i;
    for (i = 0; i < len; i++) {
        unsigned char b = data[i];

        if (vt->state == VT_OSC) {
            if (b == 0x07)
                vt->state = VT_GROUND;
            else if (b == 0x1B)
                vt->ignore_next = 2; /* ждём '\' (ST) */
            else if (vt->osc_len < 79)
                vt->osc_buf[vt->osc_len++] = (char)b;
            continue;
        }
        if (vt->state == VT_DCS_SKIP) {
            if (b == 0x1B)
                vt->ignore_next = 2;
            continue;
        }
        if (vt->ignore_next) {
            if (vt->ignore_next == 2 && b != '\\')
                continue;
            if (vt->ignore_next == 2 && b == '\\') {
                vt->ignore_next = 0;
                vt->state = VT_GROUND;
                continue;
            }
            vt->ignore_next = 0;
            continue;
        }
        if (vt->state == VT_ESC) {
            vt_esc(vt, b);
            continue;
        }
        if (vt->state == VT_CSI) {
            if (b >= 0x20 && b <= 0x2F) {
                vt->csi_inter = 1;
            } else if (b == '?' || b == '>' || b == '<' || b == '=') {
                vt->private_marker = (char)b;
            } else if (b >= '0' && b <= '9') {
                vt->have_param = 1;
                if (vt->nparams >= VT_PARAM_MAX) vt->nparams = VT_PARAM_MAX - 1;
                vt->params[vt->nparams] = vt->params[vt->nparams] * 10 + (b - '0');
                if (vt->params[vt->nparams] > 65535) vt->params[vt->nparams] = 65535;
            } else if (b == ';') {
                if (vt->nparams < VT_PARAM_MAX - 1) vt->nparams++;
                vt->have_param = 0;
            } else if (b >= 0x40 && b <= 0x7E) {
                if (vt->have_param || vt->nparams == 0)
                    vt->nparams++;
                csi_final(vt, b);
                vt->state = VT_GROUND;
            } else {
                vt->state = VT_GROUND;
            }
            continue;
        }

        /* GROUND */
        if (b < 0x80) {
            if (b < 0x20 || b == 0x7F)
                vt_control(vt, b);
            else
                put_char(vt, b);
            continue;
        }
        /* Инкрементальный UTF-8 декодер */
        if (vt->utf8_need == 0) {
            if (b >= 0xC2 && b <= 0xDF) {
                vt->utf8_cp = b & 0x1F;
                vt->utf8_need = 1;
            } else if (b >= 0xE0 && b <= 0xEF) {
                vt->utf8_cp = b & 0x0F;
                vt->utf8_need = 2;
            } else if (b >= 0xF0 && b <= 0xF4) {
                vt->utf8_cp = b & 0x07;
                vt->utf8_need = 3;
            } else {
                put_char(vt, 0xFFFD);
            }
        } else if ((b & 0xC0) == 0x80) {
            vt->utf8_cp = (vt->utf8_cp << 6) | (b & 0x3F);
            vt->utf8_need--;
            if (vt->utf8_need == 0) {
                put_char(vt, vt->utf8_cp);
                vt->utf8_cp = 0;
            }
        } else {
            put_char(vt, 0xFFFD);
            vt->utf8_need = 0;
            i--; /* переразобрать текущий байт как начало новой последовательности */
        }
    }
}
