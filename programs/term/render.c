/* programs/term/render.c — отрисовка экранной модели VT в поверхность окна. */

#include "../common/gfx.h"
#include "vt.h"

static const struct vt_cell *row_cells(struct vt *vt, int row) {
    if (vt->alt_active)
        return vt->alt.cells[row];
    if (vt->view_offset > 0) {
        if (row < vt->view_offset) {
            int back = vt->view_offset - 1 - row;
            int idx = vt->sb_head + back;
            if (idx >= SB_LINES)
                idx -= SB_LINES;
            return vt->sb[idx].cells;
        }
        return vt->main.cells[row - vt->view_offset];
    }
    return vt->main.cells[row];
}

/* Рисует только грязные строки; возвращает диапазон изменённых строк в
 * [row0, row1]. Курсор рисуется отдельно инверсией атрибута ячейки. */
void vt_render(struct vt *vt, struct gfx_surface *surf, int focused,
               int *row0, int *row1) {
    static int prev_cx = -1, prev_cy = -1, prev_view = -1;
    static int prev_alt = -1;
    struct vt_screen *s = vt->alt_active ? &vt->alt : &vt->main;
    int first = -1, last = -1;
    int r, c;

    *row0 = 0;
    *row1 = -1;
    if (!surf->px)
        return;

    if (prev_cy >= 0 && prev_cy < vt->rows) {
        int cx = s->wrap_pending ? vt->cols - 1 : s->cx;
        if (prev_view != vt->view_offset || prev_alt != vt->alt_active ||
            prev_cx != cx || prev_cy != s->cy) {
            vt_mark_row(vt, prev_cy);
            vt_mark_row(vt, s->cy);
        }
    }

    for (r = 0; r < vt->rows; r++) {
        const struct vt_cell *line;
        if (!vt->dirty_all && !vt->dirty_rows[r])
            continue;
        line = row_cells(vt, r);
        s_fill(surf, 0, r * 16, vt->cols * 8, 16, C_TERM_BG);
        for (c = 0; c < vt->cols; c++) {
            s_vga_cell(surf, c * 8, r * 16, vt_glyph(line[c].ch), line[c].attr);
        }
        vt->dirty_rows[r] = 0;
        if (first < 0) first = r;
        last = r;
    }
    vt->dirty_all = 0;

    /* Курсор перерисовываем только если в этом проходе что-то менялось:
     * иначе term каждый тик помечал бы строку курсора грязной, и gfxsrv
     * постоянно перерисовывал бы её вместе с курсором мыши. */
    if (first >= 0 && focused && vt->view_offset == 0 && vt->cursor_visible) {
        int cx = s->wrap_pending ? vt->cols - 1 : s->cx;
        int cy = s->cy;
        if (cx >= 0 && cx < vt->cols && cy >= 0 && cy < vt->rows) {
            unsigned char attr = s->cells[cy][cx].attr;
            unsigned char inv = (unsigned char)(((attr & 0xF0) >> 4) | ((attr & 0x0F) << 4));
            s_vga_cell(surf, cx * 8, cy * 16, vt_glyph(s->cells[cy][cx].ch), inv);
            if (cy < first) first = cy;
            if (cy > last) last = cy;
        }
    }

    prev_cx = s->cx;
    prev_cy = s->cy;
    prev_view = vt->view_offset;
    prev_alt = vt->alt_active;
    (void)prev_cx;
    if (first >= 0) {
        *row0 = first;
        *row1 = last;
    }
}
