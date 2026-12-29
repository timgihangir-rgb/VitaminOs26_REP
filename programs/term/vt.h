/* programs/term/vt.h — экранная модель и VT-парсер терминала. */

#ifndef VITA_TERM_VT_H
#define VITA_TERM_VT_H

#define VT_MAX_COLS 160
#define VT_MAX_ROWS 50
#define SB_LINES 4096
#define VT_PARAM_MAX 16

struct gfx_surface;

struct vt_cell {
    unsigned int ch : 24;   /* Unicode codepoint */
    unsigned int attr : 8;  /* VGA-атрибут: (bg << 4) | fg, как gfx_vga[] */
};

struct vt_screen {
    struct vt_cell cells[VT_MAX_ROWS][VT_MAX_COLS];
    int cx, cy;
    int wrap_pending;
    int scroll_top, scroll_bot;
    unsigned char cur_attr;
    int saved_x, saved_y;
    unsigned char saved_attr;
};

struct vt_sb_line {
    struct vt_cell cells[VT_MAX_COLS];
};

enum {
    VT_GROUND = 0,
    VT_ESC,
    VT_CSI,
    VT_OSC,
    VT_DCS_SKIP
};

struct vt {
    struct vt_screen main;
    struct vt_screen alt;
    int alt_active;
    struct vt_sb_line sb[SB_LINES];
    int sb_head, sb_count;
    int sb_limit;          /* сколько строк истории разрешено хранить */
    int view_offset;       /* 0 = live, >0 = просмотр истории */

    int cols, rows;
    unsigned char cur_attr;
    int cursor_visible;
    int app_cursor_keys;

    unsigned int cur_fg, cur_bg;
    int bold, inverse;

    unsigned char dirty_rows[VT_MAX_ROWS];
    int dirty_all;
    int rendered_cx, rendered_cy;

    int state;
    int params[VT_PARAM_MAX];
    int nparams;
    int have_param;
    char private_marker;
    int csi_inter;
    int ignore_next;
    int osc_len;
    char osc_buf[80];

    unsigned int utf8_cp;
    int utf8_need;

    unsigned char reply[64];
    int reply_len;
};

void vt_init(struct vt *vt, int cols, int rows);
void vt_resize(struct vt *vt, int cols, int rows);
void vt_feed(struct vt *vt, const unsigned char *data, int len);
void vt_dirty_all(struct vt *vt);
void vt_scroll_view(struct vt *vt, int delta);
void vt_set_scroll_limit(struct vt *vt, int lines);
unsigned char vt_glyph(unsigned int cp);
void vt_mark_row(struct vt *vt, int row);
void vt_render(struct vt *vt, struct gfx_surface *surf, int focused,
               int *row0, int *row1);

#endif /* VITA_TERM_VT_H */
