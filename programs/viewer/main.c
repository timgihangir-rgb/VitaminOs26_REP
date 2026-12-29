/* programs/viewer/main.c — графический просмотрщик изображений.
 *
 * Открывает BMP/PNG/JPEG (декодер в programs/common/image.h на базе
 * stb_image), показывает картинку с alpha-блендингом на тёмном фоне,
 * масштабирует nearest-neighbor. По умолчанию вписывает изображение в окно
 * с сохранением пропорций.
 *
 * Управление:
 *   + / =        увеличить
 *   -            уменьшить
 *   1            1:1
 *   f            вписать в окно
 *   arrows       панорамирование
 *   mouse drag   панорамирование
 *   q / F10      закрыть окно
 *
 * Аргументы: argv[1] — слот поверхности, argv[2] — путь к изображению.
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/openwith.h"

#define VITA_IMAGE_IMPLEMENTATION
#include "../common/image.h"

#define STATUS_H 24
#define VIEWER_BG RGB(0x20, 0x20, 0x20)
#define PATH_MAX 256
#define NAME_MAX 96
#define K_F10 0x11001Au

#define ZOOM_MIN_FP 512ULL
#define ZOOM_MAX_FP (32ULL << 16)
#define ZOOM_ONE_FP (1ULL << 16)
#define SRC_X_MAP_MAX 2048

static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;
static int focused;
static int cw, ch, view_h;
static int last_w = -1, last_h = -1;

static struct vimage img;
static int have_image;
static char img_path[PATH_MAX];
static char img_name[NAME_MAX];
static char status_msg[192];
static int has_error;

static unsigned long long zoom_fp;
static long long center_x_fp, center_y_fp;
static int fit_mode;

static int src_x_map[SRC_X_MAP_MAX];

static unsigned int last_mouse_seq, prev_buttons;
static int dragging, drag_last_x, drag_last_y;
static int e0_state;

static int vlen(const char *s) {
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static void vcopy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static void vappend(char *dst, int cap, const char *src) {
    int n = vlen(dst);
    int i = 0;
    if (n >= cap - 1 || !src)
        return;
    while (src[i] && n < cap - 1)
        dst[n++] = src[i++];
    dst[n] = 0;
}

static void vappend_int(char *dst, int cap, int v) {
    char tmp[16];
    int n = 0, i;
    unsigned int u;
    if (v < 0) {
        vappend(dst, cap, "-");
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
        vappend(dst, cap, s);
    }
}

static const char *path_base(const char *path) {
    const char *p = path, *last = path;
    if (!path)
        return "";
    while (*p) {
        if (*p == '/')
            last = p + 1;
        p++;
    }
    return last;
}

static void update_layout(void) {
    cw = (int)win->w;
    ch = (int)win->h - WIN_TITLE_H;
    if (cw > surf.w)
        cw = surf.w;
    if (ch > surf.h)
        ch = surf.h;
    if (cw < 1)
        cw = 1;
    if (ch < 1)
        ch = 1;
    view_h = ch - STATUS_H;
    if (view_h < 1)
        view_h = 1;
}

static void update_title(void) {
    char t[32];
    int i, n;
    int changed = 0;
    t[0] = 0;
    vappend(t, sizeof(t), "Viewer");
    if (img_name[0]) {
        vappend(t, sizeof(t), " - ");
        vappend(t, sizeof(t), img_name);
    }
    n = vlen(t);
    if (n > 31)
        n = 31;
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

static void set_error(const char *msg) {
    has_error = 1;
    vcopy(status_msg, sizeof(status_msg),
          msg && msg[0] ? msg : "Cannot open image");
}

static void draw_centered(int y, const char *text, unsigned int fg) {
    int maxc = (cw - 16) / 8;
    int len = vlen(text);
    int x;
    if (maxc < 1)
        return;
    if (len > maxc)
        len = maxc;
    x = (cw - len * 8) / 2;
    if (x < 0)
        x = 0;
    s_text_n(&surf, x, y, text, len, fg, VIEWER_BG);
}

static void clamp_center(void) {
    long long maxx, maxy;
    if (!have_image)
        return;
    maxx = (long long)img.width << 16;
    maxy = (long long)img.height << 16;
    if (center_x_fp < 0)
        center_x_fp = 0;
    if (center_x_fp > maxx)
        center_x_fp = maxx;
    if (center_y_fp < 0)
        center_y_fp = 0;
    if (center_y_fp > maxy)
        center_y_fp = maxy;
}

static void do_fit(void) {
    unsigned long long zx, zy;
    int avail_w = cw, avail_h = view_h;
    if (!have_image)
        return;
    if (avail_w < 1)
        avail_w = 1;
    if (avail_h < 1)
        avail_h = 1;
    zx = ((unsigned long long)avail_w << 16) /
         (unsigned long long)img.width;
    zy = ((unsigned long long)avail_h << 16) /
         (unsigned long long)img.height;
    zoom_fp = zx < zy ? zx : zy;
    if (zoom_fp < ZOOM_MIN_FP)
        zoom_fp = ZOOM_MIN_FP;
    if (zoom_fp > ZOOM_MAX_FP)
        zoom_fp = ZOOM_MAX_FP;
    center_x_fp = (long long)img.width << 15;
    center_y_fp = (long long)img.height << 15;
    fit_mode = 1;
    clamp_center();
}

static void draw_status(void) {
    char buf[192];
    int y = view_h;
    int maxc = (cw - 16) / 8;
    int len;
    if (maxc < 0)
        maxc = 0;
    s_hline(&surf, 0, y, cw, C_WHITE);
    s_hline(&surf, 0, y + 1, cw, C_BTN_SHADOW);
    s_fill(&surf, 0, y + 2, cw, STATUS_H - 2, C_BTN_FACE);
    buf[0] = 0;
    if (img_name[0])
        vappend(buf, sizeof(buf), img_name);
    else
        vappend(buf, sizeof(buf), "Viewer");
    if (have_image) {
        unsigned long long pct;
        vappend(buf, sizeof(buf), "  ");
        vappend_int(buf, sizeof(buf), img.width);
        vappend(buf, sizeof(buf), "x");
        vappend_int(buf, sizeof(buf), img.height);
        vappend(buf, sizeof(buf), "  ");
        pct = (zoom_fp * 100ULL + 32768ULL) / 65536ULL;
        vappend_int(buf, sizeof(buf), (int)pct);
        vappend(buf, sizeof(buf), "%");
        if (fit_mode)
            vappend(buf, sizeof(buf), "  Fit");
    } else if (status_msg[0]) {
        vappend(buf, sizeof(buf), "  ");
        vappend(buf, sizeof(buf), status_msg);
    } else {
        vappend(buf, sizeof(buf), "  No image");
    }
    len = vlen(buf);
    if (len > maxc)
        len = maxc;
    s_text_n(&surf, 8, y + 4, buf, len, C_BLACK, C_BTN_FACE);
}

static void render(void) {
    long long cx_q16, cy_q16;
    long long left_q16, top_q16;
    long long width_q16, height_q16;
    int x, y, i;

    if (!surf.px || !win)
        return;
    update_layout();
    s_fill(&surf, 0, 0, cw, ch, C_BTN_FACE);
    s_fill(&surf, 0, 0, cw, view_h, VIEWER_BG);

    if (have_image && zoom_fp > 0) {
        cx_q16 = ((long long)cw * 65536LL) / 2;
        cy_q16 = ((long long)view_h * 65536LL) / 2;
        left_q16 = cx_q16 -
            (center_x_fp * (long long)zoom_fp) / 65536LL;
        top_q16 = cy_q16 -
            (center_y_fp * (long long)zoom_fp) / 65536LL;
        width_q16 = (long long)img.width * (long long)zoom_fp;
        height_q16 = (long long)img.height * (long long)zoom_fp;

        for (i = 0; i < cw && i < SRC_X_MAP_MAX; i++) {
            long long xq = (long long)i * 65536LL - left_q16;
            if (xq < 0 || xq >= width_q16) {
                src_x_map[i] = -1;
            } else {
                long long sfp = (xq * 65536LL) / (long long)zoom_fp;
                int sx = (int)(sfp >> 16);
                src_x_map[i] = (sx >= 0 && sx < img.width) ? sx : -1;
            }
        }

        for (y = 0; y < view_h; y++) {
            long long yq = (long long)y * 65536LL - top_q16;
            long long ysfp;
            int sy;
            unsigned int *row;
            if (yq < 0 || yq >= height_q16)
                continue;
            ysfp = (yq * 65536LL) / (long long)zoom_fp;
            sy = (int)(ysfp >> 16);
            if (sy < 0 || sy >= img.height)
                continue;
            row = surf.px + (unsigned)y * (unsigned)surf.stride;
            for (x = 0; x < cw && x < SRC_X_MAP_MAX; x++) {
                int sx = src_x_map[x];
                unsigned char r, g, b, a;
                unsigned int c;
                if (sx < 0)
                    continue;
                image_get_rgb(&img, sx, sy, &r, &g, &b, &a);
                if (a == 255) {
                    c = ((unsigned int)r << 16) |
                        ((unsigned int)g << 8) | (unsigned int)b;
                } else if (a == 0) {
                    continue;
                } else {
                    unsigned int bg = row[x];
                    unsigned int inv = 255u - (unsigned int)a;
                    unsigned int br = (bg >> 16) & 255u;
                    unsigned int bgc = (bg >> 8) & 255u;
                    unsigned int bb = bg & 255u;
                    unsigned int rr = ((unsigned int)r * a + br * inv + 127u) / 255u;
                    unsigned int gg = ((unsigned int)g * a + bgc * inv + 127u) / 255u;
                    unsigned int b2 = ((unsigned int)b * a + bb * inv + 127u) / 255u;
                    c = (rr << 16) | (gg << 8) | b2;
                }
                row[x] = c;
            }
        }
    } else {
        const char *title = img_name[0] ? img_name : "Viewer";
        const char *detail = status_msg[0] ? status_msg : "No image";
        int mid = view_h / 2;
        draw_centered(mid - 16, title, C_WHITE);
        draw_centered(mid + 4, detail, C_TITLE_TEXT_OFF);
    }

    draw_status();
    win->dmg_x = 0;
    win->dmg_y = 0;
    win->dmg_w = (unsigned int)cw;
    win->dmg_h = (unsigned int)ch;
    win->dirty++;
}

static void pan_view_screen(int dx, int dy) {
    long long step = 65536LL * 65536LL;
    if (!have_image || zoom_fp == 0)
        return;
    center_x_fp += ((long long)dx * step) / (long long)zoom_fp;
    center_y_fp += ((long long)dy * step) / (long long)zoom_fp;
    clamp_center();
    render();
}

static void zoom_by(unsigned long long num, unsigned long long den) {
    if (!have_image)
        return;
    zoom_fp = zoom_fp * num / den;
    if (zoom_fp < ZOOM_MIN_FP)
        zoom_fp = ZOOM_MIN_FP;
    if (zoom_fp > ZOOM_MAX_FP)
        zoom_fp = ZOOM_MAX_FP;
    fit_mode = 0;
    clamp_center();
    render();
}

static void zoom_one_to_one(void) {
    if (!have_image)
        return;
    zoom_fp = ZOOM_ONE_FP;
    fit_mode = 0;
    clamp_center();
    render();
}

static void fit_view(void) {
    if (!have_image)
        return;
    do_fit();
    render();
}

static void viewer_load(const char *path) {
    struct vu_stat st;
    unsigned char *buf = 0;
    unsigned long pages = 0;
    int size, used = 0;
    char err[96];

    have_image = 0;
    has_error = 0;
    zoom_fp = 0;
    center_x_fp = 0;
    center_y_fp = 0;
    fit_mode = 1;
    status_msg[0] = 0;
    img_path[0] = 0;
    img_name[0] = 0;
    if (img.pixels)
        image_free(&img);

    if (!path || !path[0]) {
        set_error("Open an image from Files");
        update_title();
        render();
        return;
    }
    vcopy(img_path, sizeof(img_path), path);
    vcopy(img_name, sizeof(img_name), path_base(path));
    if (!img_name[0])
        vcopy(img_name, sizeof(img_name), "image");
    update_title();

    if (abi_stat(img_path, &st) != 0) {
        set_error("Cannot open file");
        render();
        return;
    }
    if (st.type != 1) {
        set_error("Not a regular file");
        render();
        return;
    }
    if (st.size == 0) {
        set_error("Empty file");
        render();
        return;
    }
    if (st.size > 64u * 1024u * 1024u) {
        set_error("File too large");
        render();
        return;
    }
    size = (int)st.size;
    pages = ((unsigned long)size + 4095UL) / 4096UL;
    buf = (unsigned char *)abi_mmap(pages);
    if (!buf || (long)buf < 0) {
        set_error("Out of memory");
        render();
        return;
    }
    while (used < size) {
        int chunk = size - used;
        unsigned long c;
        int r;
        if (chunk > 65536)
            chunk = 65536;
        r = abi_vfs_read_at(img_path, (unsigned long long)used,
                            buf + used, (unsigned int)chunk);
        if (r < 0) {
            set_error("Cannot read file");
            break;
        }
        if (r == 0)
            break;
        used += r;
    }
    if (!has_error && used <= 0) {
        set_error("Empty file");
    }
    if (!has_error) {
        err[0] = 0;
        if (!image_load_memory(buf, used, &img, err, sizeof(err))) {
            set_error(err[0] ? err : "Cannot decode image");
        } else {
            have_image = 1;
            has_error = 0;
        }
    }
    abi_munmap(buf, pages);
    if (have_image)
        do_fit();
    render();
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
            e0_state = 0;
            continue;
        }
        if (e0_state) {
            e0_state = 0;
            if (base == 0x48) { pan_view_screen(0, -48); continue; }
            if (base == 0x50) { pan_view_screen(0, 48); continue; }
            if (base == 0x4B) { pan_view_screen(-48, 0); continue; }
            if (base == 0x4D) { pan_view_screen(48, 0); continue; }
            continue;
        }
        if (base == 0x44) { /* F10: close */
            win->close_req = 1;
            win->dirty++;
            return;
        }
        if (base == 0x48) { pan_view_screen(0, -48); continue; }
        if (base == 0x50) { pan_view_screen(0, 48); continue; }
        if (base == 0x4B) { pan_view_screen(-48, 0); continue; }
        if (base == 0x4D) { pan_view_screen(48, 0); continue; }
        if (base == 0x0D || base == 0x4E) { zoom_by(5, 4); continue; }
        if (base == 0x0C || base == 0x4A) { zoom_by(4, 5); continue; }
        if (base == 0x02) { zoom_one_to_one(); continue; }
        if (base == 0x21) { fit_view(); continue; }
        if (base == 0x10) { /* q */
            win->close_req = 1;
            win->dirty++;
            return;
        }
    }
}

static void poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    unsigned int b;
    int lx, ly;
    if (m->magic != MOUSE_MAGIC || m->seq == last_mouse_seq)
        return;
    last_mouse_seq = m->seq;
    b = m->buttons;
    lx = m->x - win->x;
    ly = m->y - (win->y + WIN_TITLE_H);
    if ((b & MOUSE_LEFT) && !(prev_buttons & MOUSE_LEFT)) {
        if (focused && lx >= 0 && ly >= 0 && lx < cw && ly < view_h) {
            dragging = 1;
            drag_last_x = lx;
            drag_last_y = ly;
        }
    } else if ((b & MOUSE_LEFT) && dragging) {
        int dx = lx - drag_last_x;
        int dy = ly - drag_last_y;
        drag_last_x = lx;
        drag_last_y = ly;
        if (dx || dy)
            pan_view_screen(-dx, -dy);
    } else if (!(b & MOUSE_LEFT)) {
        dragging = 0;
    }
    prev_buttons = b;
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int i;
    (void)vga_offset;

    if (argc > 2 && argv[1] && vu_streq(argv[1], "--can-open")) {
        VU_EXIT_CODE((argv[2] && ow_is_image_path(argv[2])) ? 0 : 1);
    }

    slot_id = 0;
    if (argc > 1 && argv[1] && argv[1][0] >= '0' && argv[1][0] <= '9')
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

    if (argc > 2 && argv[2] && argv[2][0])
        viewer_load(argv[2]);
    else
        viewer_load(0);

    focused = (win->flags & WIN_FOCUSED) != 0;
    last_mouse_seq = MOUSE->seq;
    prev_buttons = MOUSE->buttons;
    last_w = (int)win->w;
    last_h = (int)win->h;
    e0_state = 0;

    for (;;) {
        int now_focused;
        if (win->close_req || win->magic != WIN_MAGIC)
            break;
        if ((int)win->w != last_w || (int)win->h != last_h) {
            last_w = (int)win->w;
            last_h = (int)win->h;
            update_layout();
            if (fit_mode && have_image)
                do_fit();
            else
                clamp_center();
            render();
        }
        now_focused = (win->flags & WIN_FOCUSED) != 0;
        if (now_focused != focused) {
            focused = now_focused;
            dragging = 0;
            e0_state = 0;
        }
        if (focused) {
            poll_keyboard();
            if (win->close_req || win->magic != WIN_MAGIC)
                break;
            poll_mouse();
        }
        if (!focused)
            abi_sleep(abi_ticks() + 1);
        else if (!abi_kbhit())
            abi_sleep(abi_ticks() + 1);
    }
    win->close_req = 1;
    win->dirty++;
}
