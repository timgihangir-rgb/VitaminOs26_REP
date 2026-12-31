/* programs/browser/main.c — графический браузер VitaminOS26.
 *
 * Окно WM: панель навигации (Back/Forward/Reload/Home + адресная строка),
 * прокручиваемая страница с HTML 3.2 и базовым CSS, изображения BMP/PNG/JPEG,
 * локальные файлы (путь или file://) и HTTP/HTTPS (TLS 1.3 из web).
 *
 * Поддерживается ввод текста: адресная строка и HTML-формы (input
 * text/password/hidden, textarea, checkbox/radio, select, submit/reset/button,
 * GET/POST application/x-www-form-urlencoded).
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/openwith.h"

#define VITA_IMAGE_IMPLEMENTATION
#define VITA_IMAGE_NO_MEM_FUNCS
#include "../common/image.h"
#include "tls_client.h"

/* ─── ABI сети ─────────────────────────────────────────────────────────── */
#define NET_EAGAIN (-2)
#define NET_EOF    (-1)
#define NET_ERR    (-3)

static int cursock = -1;
#define abi_connect(h, p)    vita_net_connect((h), (p))
#define abi_state(s)         vita_net_state((s))
#define abi_send(b, l)       vita_net_send(cursock, (b), (l))
#define abi_recv(b, m)       vita_net_recv(cursock, (b), (m))
#define abi_net_close()      vita_net_close(cursock)
#define abi_resolve(h, o, m) vita_net_resolve((h), (o), (m))

/* ─── Константы ────────────────────────────────────────────────────────── */
#define TOOLBAR_H    34
#define STATUS_H     20
#define SCROLLBAR_W  12

#define BR_MENU_W      212
#define BR_MENU_ITEM_H 20
#define BR_MENU_SEP_H  8
#define BR_MENU_PAD    4
#define PATH_CAP       384

#define TRANSPARENT  0xFFFFFFFFu

#define PAGE_CAP     (2 * 1024 * 1024)
#define IMG_CAP      (1024 * 1024)
#define TEXT_CAP     (512 * 1024)
#define TITLE_CAP    96
#define URL_CAP      512
#define HOST_CAP     128
#define PATH_CAP     384
#define CSS_CAP      (512 * 1024)

#define MAX_NODES    12288
#define MAX_OPS      32768
#define MAX_HOTS     8192
#define MAX_FIELDS   128
#define MAX_IMAGES   10
#define MAX_LINKS    1024
#define MAX_RULES    8192
#define MAX_DECLS    32
#define RULE_BUCKETS 1024
#define MAX_ANCHORS  128
#define MAX_HIST     32
#define MAX_FRAGS    1024
#define MAX_COOKIES  48

#define HOT_LINK  1
#define HOT_FIELD 2

#define FLD_TEXT     1
#define FLD_PASSWORD 2
#define FLD_TEXTAREA 3
#define FLD_CHECKBOX 4
#define FLD_RADIO    5
#define FLD_SUBMIT   6
#define FLD_RESET    7
#define FLD_BUTTON   8
#define FLD_SELECT   9
#define FLD_HIDDEN   10
#define FLD_FILE     11

#define K_UP     0x110001u
#define K_DOWN   0x110002u
#define K_LEFT   0x110003u
#define K_RIGHT  0x110004u
#define K_HOME   0x110005u
#define K_END    0x110006u
#define K_PGUP   0x110007u
#define K_PGDN   0x110008u
#define K_DELETE 0x110009u
#define K_F5     0x110015u
#define K_F10    0x11001Au

/* ─── Состояние окна ───────────────────────────────────────────────────── */
static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;
static int focused;
static int cw, ch;
static int last_w = -1, last_h = -1;
static int content_view_h;

static unsigned int last_mouse_seq, prev_mouse_buttons;
static int need_render = 1;
static unsigned int last_mouse_wheel;
static int e0_state, shift_down, ctrl_down;

/* Адресная строка. */
static char addr_buf[URL_CAP];
static int addr_len, addr_cursor, addr_sel_all;
static int addr_focused;
static int focused_field = -1;

static char status_msg[160];
static char hover_url[160];
static char clip_buf[URL_CAP];

/* Контекстное меню и диалог сохранения. */
static int menu_open, menu_x, menu_y, menu_sel;
static int ctx_link = -1, ctx_image = -1;
static int prompt_action;
static char prompt_title[48];
static char prompt_url[URL_CAP];
static char prompt_buf[PATH_CAP];
static int prompt_len, prompt_cursor, prompt_sel_all;
static char prompt_err[96];
/* История. */
static char hist[MAX_HIST][URL_CAP];
static int hist_count, hist_pos;

static char current_url[URL_CAP];
static char doc_base[URL_CAP];
static char doc_title[TITLE_CAP];
static char home_url[URL_CAP];
static int pending_frag_scroll;
static char pending_frag[64];

/* ─── Буферы страницы ──────────────────────────────────────────────────── */
static unsigned char html_buf[PAGE_CAP];
static int html_len;
static unsigned char img_buf[IMG_CAP];
static char text_pool[TEXT_CAP];
static int text_used;
static char aux_pool[256 * 1024];
static int aux_used;
static int page_cp1251;

/* ─── DOM ──────────────────────────────────────────────────────────────── */
struct Style {
    unsigned int fg, bg, border_color;
    int bold, italic, underline, strike;
    int scale;
    int align;      /* 0 left, 1 center, 2 right */
    int display;    /* 0 auto, 1 block, 2 inline, 3 none */
    int margin_t, margin_b, margin_l, margin_r;
    int pad_t, pad_b, pad_l, pad_r;
    int border_w;
    int width, height; /* -1 auto */
    int pre;
    int clip;
};

struct Node {
    int parent, first, last, next;
    char name[12];
    int tag_off, tag_len;
    int text_off, text_len;
    unsigned char is_text;
    struct Style style;
    int style_done;
    int link_id;
    int field_id;
    int img_id;
    int img_w, img_h;
    int cls_off, cls_len;
    int id_off, id_len;
    unsigned long long anc_bloom;
};

static struct Node nodes[MAX_NODES];
static int node_count;
static int root_node;

static char css_text[CSS_CAP];
static int css_len;

struct Decl {
    short prop;
    int val;
    unsigned int color;
};
struct Rule {
    char sel[256];
    char key[48];
    int key_len;
    int key_kind;
    int bucket;
    int spec;
    int nd;
    short part_off[12];
    short part_len[12];
    unsigned char part_comb[12];
    unsigned char part_count;
    unsigned char bloom_ok;
    unsigned long long need_bits;
    struct Decl decl[MAX_DECLS];
};
static struct Rule rules[MAX_RULES];
static int rule_count;
static int rule_bucket_head[RULE_BUCKETS];
static short rule_next[MAX_RULES];

enum {
    P_COLOR = 1, P_BG, P_BOLD, P_ITALIC, P_UNDERLINE, P_STRIKE, P_ALIGN,
    P_DISPLAY, P_MT, P_MB, P_ML, P_MR, P_PT, P_PB, P_PL, P_PR, P_BW, P_BC,
    P_WIDTH, P_HEIGHT, P_SCALE, P_PRE, P_OVERFLOW
};

/* ─── Ссылки, якоря, поля ──────────────────────────────────────────────── */
struct LinkInfo {
    char url[URL_CAP];
    char frag[64];
};
static struct LinkInfo links[MAX_LINKS];
static int link_count;

static char anchor_name[MAX_ANCHORS][48];
static int anchor_y[MAX_ANCHORS];
static int anchor_count;

struct Field {
    int node;
    int form_node;
    int type;
    char name[48];
    char value[192];
    char submit_value[192];
    char def_value[192];
    int len;
    int cursor;
    int checked;
    int def_checked;
    int sel_index;
    int def_sel_index;
    int opt_count;
    int x, y, w, h;
};
static struct Field fields[MAX_FIELDS];
static int field_count;

/* ─── Операции отрисовки ───────────────────────────────────────────────── */
enum { OP_RECT = 1, OP_TEXT = 2, OP_IMAGE = 3 };
struct Op {
    int type;
    int x, y, w, h;
    unsigned int color, bg;
    int text_off, text_len;
    int image_id;
    unsigned char bold, italic, underline, strike, scale;
    unsigned char pad1, pad2;
};
static struct Op ops[MAX_OPS];
static int op_count;

struct Hot {
    int x, y, w, h;
    int kind;
    int id;
};
static struct Hot hots[MAX_HOTS];
static int hot_count;

struct ImageSlot {
    int used;
    int ok;
    struct vimage img;
    int fail_w, fail_h;
    char url[URL_CAP];
};
static struct ImageSlot images[MAX_IMAGES];
static int image_count;

struct Frag {
    int type; /* 1 text, 2 image, 3 field */
    int x, w, h;
    int text_off, text_len;
    unsigned int fg, bg;
    int image_id;
    int field_id;
    int hot_kind, hot_id;
    int bold, italic, underline, strike, scale;
};
static struct Frag line_frags[MAX_FRAGS];
static int line_frag_count;

static int page_height;
static int scroll_y;

/* Тулбар/скроллбар геометрия. */
static int btn_back_x, btn_fwd_x, btn_reload_x, btn_home_x, btn_y, btn_w, btn_h;
static int addr_x, addr_y, addr_w, addr_h;
static int sb_dragging;
static int sb_drag_off;

/* ─── Строковые помощники ──────────────────────────────────────────────── */
static int slen(const char *s) { int n = 0; while (s && s[n]) n++; return n; }
static void scopy(char *d, int cap, const char *s) {
    int i = 0;
    if (!d || cap <= 0) return;
    while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static void sappend(char *d, int cap, const char *s) {
    int n = slen(d), i = 0;
    if (n >= cap - 1 || !s) return;
    while (s[i] && n < cap - 1) d[n++] = s[i++];
    d[n] = 0;
}
static void sappend_ch(char *d, int cap, char c) {
    int n = slen(d);
    if (n < cap - 1) { d[n] = c; d[n + 1] = 0; }
}
static int lower_c(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (lower_c((unsigned char)*a) != lower_c((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == *b;
}
static int is_space(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f'; }
static const char *skip_spaces(const char *s) { while (*s && is_space((unsigned char)*s)) s++; return s; }
static int parse_int_s(const char *s, int *out) {
    int v = 0, any = 0;
    s = skip_spaces(s);
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); any = 1; s++; }
    if (any) *out = v;
    return any;
}
static int color_named(const char *s, int len, unsigned int *out) {
    static const struct { const char *n; unsigned int c; } tab[] = {
        {"black", 0x000000}, {"white", 0xFFFFFF}, {"red", 0xC00000},
        {"green", 0x008000}, {"blue", 0x0000C0}, {"yellow", 0xC0C000},
        {"gray", 0x808080}, {"grey", 0x808080}, {"silver", 0xC0C0C0},
        {"navy", 0x000080}, {"teal", 0x008080}, {"aqua", 0x00AAAA},
        {"cyan", 0x00AAAA}, {"maroon", 0x800000}, {"olive", 0x808000},
        {"purple", 0x800080}, {"orange", 0xFF8000}, {"lime", 0x00FF00},
        {"fuchsia", 0xFF00FF}, {"magenta", 0xFF00FF}, {"crimson", 0xDC143C},
        {"coral", 0xFF7F50}, {"gold", 0xFFD700}, {"beige", 0xF5F5DC},
        {"ivory", 0xFFFFF0}, {"khaki", 0xF0E68C}, {"salmon", 0xFA8072},
        {"tomato", 0xFF6347}, {"steelblue", 0x4682B4}, {"royalblue", 0x4169E1},
        {"dodgerblue", 0x1E90FF}, {"skyblue", 0x87CEEB}, {"lightblue", 0xADD8E6},
        {"darkblue", 0x00008B}, {"darkgreen", 0x006400}, {"forestgreen", 0x228B22},
        {"seagreen", 0x2E8B57}, {"darkred", 0x8B0000}, {"firebrick", 0xB22222},
        {"indianred", 0xCD5C5C}, {"pink", 0xFFC0CB}, {"hotpink", 0xFF69B4},
        {"violet", 0xEE82EE}, {"indigo", 0x4B0082}, {"brown", 0xA52A2A},
        {"chocolate", 0xD2691E}, {"tan", 0xD2B48C}, {"wheat", 0xF5DEB3},
        {"lavender", 0xE6E6FA}, {"lightyellow", 0xFFFFE0}, {"lightgreen", 0x90EE90},
        {"aliceblue", 0xF0F8FF}, {"azure", 0xF0FFFF}, {"mintcream", 0xF5FFFA},
        {"floralwhite", 0xFFFAF0}, {"linen", 0xFAF0E6}, {"snow", 0xFFFAFA},
        {"honeydew", 0xF0FFF0}, {"whitesmoke", 0xF5F5F5}, {"ghostwhite", 0xF8F8FF},
        {"oldlace", 0xFDF5E6}, {"lightgray", 0xD3D3D3}, {"lightgrey", 0xD3D3D3},
        {"darkgray", 0xA9A9A9}, {"darkgrey", 0xA9A9A9}, {"dimgray", 0x696969},
        {"dimgrey", 0x696969}, {"slategray", 0x708090}, {"slategrey", 0x708090},
        {"darkslategray", 0x2F4F4F}, {"midnightblue", 0x191970},
        {"deepskyblue", 0x00BFFF}, {"aquamarine", 0x7FFFD4},
        {"turquoise", 0x40E0D0}, {"orchid", 0xDA70D6}, {"plum", 0xDDA0DD},
        {"peru", 0xCD853F}, {"sienna", 0xA0522D}, {"saddlebrown", 0x8B4513},
        {"goldenrod", 0xDAA520}, {"cornsilk", 0xFFF8DC}, {"seashell", 0xFFF5EE},
        {"mistyrose", 0xFFE4E1}, {"papayawhip", 0xFFEFD5}, {"peachpuff", 0xFFDAB9},
        {"bisque", 0xFFE4C4}, {"blanchedalmond", 0xFFEBCD}, {"moccasin", 0xFFE4B5},
        {"navajowhite", 0xFFDEAD}, {"lemonchiffon", 0xFFFACD},
        {"lightgoldenrodyellow", 0xFAFAD2}, {"palegreen", 0x98FB98},
        {"paleturquoise", 0xAFEEEE}, {"powderblue", 0xB0E0E6},
        {"lightcyan", 0xE0FFFF}, {"lightpink", 0xFFB6C1}, {"lightsalmon", 0xFFA07A},
        {"lightcoral", 0xF08080}, {"lightskyblue", 0x87CEFA},
        {"mediumblue", 0x0000CD}, {"mediumseagreen", 0x3CB371},
        {"mediumpurple", 0x9370DB}, {"mediumvioletred", 0xC71585},
        {"darkorange", 0xFF8C00}, {"darkviolet", 0x9400D3}, {"darkcyan", 0x008B8B},
        {"darkmagenta", 0x8B008B}, {"darkolivegreen", 0x556B2F},
        {"darkgoldenrod", 0xB8860B}, {"darkkhaki", 0xBDB76B},
        {"yellowgreen", 0x9ACD32}, {"olivedrab", 0x6B8E23},
    };
    if (len <= 0) return 0;
    for (unsigned i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        int k = 0;
        while (k < len && tab[i].n[k] && lower_c((unsigned char)s[k]) == tab[i].n[k]) k++;
        if (k == len && tab[i].n[k] == 0) { *out = tab[i].c; return 1; }
    }
    return 0;
}

/* Разбирает цвет из начала строки/токена: #rgb, #rrggbb, rgb(...), имя. */
static int parse_color_in(const char *s, int len, unsigned int *out) {
    int i = 0, j;
    while (i < len && is_space((unsigned char)s[i])) i++;
    while (len > i && is_space((unsigned char)s[len - 1])) len--;
    if (i >= len) return 0;
    if (s[i] == '#') {
        unsigned int v = 0;
        int n = 0;
        i++;
        while (i + n < len && n < 6) {
            int c = lower_c((unsigned char)s[i + n]);
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else break;
            v = (v << 4) | (unsigned int)d;
            n++;
        }
        if (i + n != len) return 0;
        if (n == 3) {
            unsigned int r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
            *out = (r * 17 << 16) | (g * 17 << 8) | (b * 17);
            return 1;
        }
        if (n == 6) { *out = v & 0xFFFFFFu; return 1; }
        return 0;
    }
    if (len - i >= 4 && lower_c((unsigned char)s[i]) == 'r' &&
        lower_c((unsigned char)s[i + 1]) == 'g' &&
        lower_c((unsigned char)s[i + 2]) == 'b' &&
        (s[i + 3] == '(' || (len - i >= 5 && lower_c((unsigned char)s[i + 3]) == 'a' &&
                              s[i + 4] == '('))) {
        int comp[4] = {0, 0, 0, 255}, nc = 0, k;
        i += (s[i + 3] == '(') ? 4 : 5;
        while (i < len && nc < 4) {
            int val = 0, any = 0, pct = 0;
            while (i < len && (is_space((unsigned char)s[i]) || s[i] == ',')) i++;
            if (i >= len || s[i] == ')') break;
            while (i < len && s[i] >= '0' && s[i] <= '9') { val = val * 10 + (s[i] - '0'); any = 1; i++; }
            if (i < len && s[i] == '%') { pct = 1; i++; }
            if (!any) break;
            if (pct) val = val * 255 / 100;
            if (val > 255) val = 255;
            comp[nc++] = val;
        }
        if (nc >= 3) {
            *out = ((unsigned int)comp[0] << 16) | ((unsigned int)comp[1] << 8) | (unsigned int)comp[2];
            return 1;
        }
        return 0;
    }
    j = i;
    while (j < len && ((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z'))) j++;
    if (j != len) return 0;
    return color_named(s + i, len - i, out);
}

/* Ищет цвет в значении свойства (например, "1px solid #ccc"). */
static int parse_color_ex(const char *s, unsigned int *out) {
    int len = slen(s), i = 0;
    while (i < len && is_space((unsigned char)s[i])) i++;
    if (i < len && parse_color_in(s + i, len - i, out)) return 1;
    while (i < len) {
        int st, depth = 0;
        while (i < len && is_space((unsigned char)s[i])) i++;
        if (i >= len) break;
        st = i;
        while (i < len) {
            char c = s[i];
            if (c == '(') depth++;
            else if (c == ')' && depth > 0) depth--;
            else if (is_space((unsigned char)c) && depth == 0) break;
            i++;
        }
        if (parse_color_in(s + st, i - st, out)) return 1;
    }
    return 0;
}
static unsigned int parse_color(const char *s) {
    unsigned int c = 0;
    return parse_color_ex(s, &c) ? c : 0;
}

/* ─── UTF-8/CP1251 ─────────────────────────────────────────────────────── */
static unsigned char cp1251_byte(unsigned int cp) {
    if (cp < 0x80) return (unsigned char)cp;
    if (cp == 0x0401) return 0xA8;
    if (cp == 0x0451) return 0xB8;
    if (cp >= 0x0410 && cp <= 0x042F) return (unsigned char)(cp - 0x0410 + 0xC0);
    if (cp >= 0x0430 && cp <= 0x044F) return (unsigned char)(cp - 0x0430 + 0xE0);
    if (cp == 0x2116) return 0xB9;
    if (cp == 0x00A0) return ' ';
    if (cp >= 0xA0 && cp <= 0xFF) return (unsigned char)cp;
    return '?';
}

/* ─── Сущности и текст ─────────────────────────────────────────────────── */
static int decode_ent(const unsigned char *b, int i, int n, char *out, int *outn, int *used) {
    int j, start, len;
    *outn = 0;
    if (i + 1 >= n || b[i] != '&') return 0;
    j = i + 1;
    if (b[j] == '#') {
        int hex = 0, any = 0;
        long v = 0;
        j++;
        if (j < n && (b[j] == 'x' || b[j] == 'X')) { hex = 1; j++; }
        while (j < n) {
            int d = -1;
            if (b[j] >= '0' && b[j] <= '9') d = b[j] - '0';
            else if (hex && lower_c(b[j]) >= 'a' && lower_c(b[j]) <= 'f')
                d = lower_c(b[j]) - 'a' + 10;
            if (d < 0 || d >= (hex ? 16 : 10)) break;
            v = v * (hex ? 16 : 10) + d;
            if (v > 0x10FFFF) v = 0x10FFFF;
            any = 1; j++;
        }
        if (!any || j >= n || b[j] != ';') return 0;
        *used = j + 1 - i;
        if (v == 0x2018 || v == 0x2019) out[(*outn)++] = '\'';
        else if (v == 0x201C || v == 0x201D) out[(*outn)++] = '"';
        else if (v == 0x2013 || v == 0x2014) out[(*outn)++] = '-';
        else if (v == 0x2026) { out[(*outn)++] = '.'; out[(*outn)++] = '.'; out[(*outn)++] = '.'; }
        else if (v == 0x00B7) out[(*outn)++] = '*';
        else out[(*outn)++] = (char)cp1251_byte((unsigned int)v);
        return 1;
    }
    static const struct { const char *n; const char *r; } ents[] = {
        {"nbsp", " "}, {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""},
        {"apos", "'"}, {"copy", "(c)"}, {"reg", "(r)"}, {"hellip", "..."},
        {"mdash", "-"}, {"ndash", "-"}, {"lsquo", "'"}, {"rsquo", "'"},
        {"ldquo", "\""}, {"rdquo", "\""}, {"middot", "*"}, {"bull", "*"},
        {"sect", "S"}, {"para", "P"}, {"times", "x"}, {"laquo", "<<"},
        {"raquo", ">>"}, {"deg", "o"}, {"euro", "EUR"}, {"pound", "GBP"},
    };
    start = j;
    while (j < n && j - start < 12 && b[j] != ';' && b[j] != '&' && !is_space(b[j])) j++;
    if (j >= n || b[j] != ';') return 0;
    len = j - start;
    for (unsigned e = 0; e < sizeof(ents) / sizeof(ents[0]); e++) {
        if (slen(ents[e].n) != len) continue;
        int ok = 1;
        for (int q = 0; q < len; q++)
            if (lower_c(b[start + q]) != ents[e].n[q]) { ok = 0; break; }
        if (ok) {
            scopy(out, 8, ents[e].r);
            *outn = slen(out);
            *used = j + 1 - i;
            return 1;
        }
    }
    return 0;
}

/* Добавить текст из HTML в пул (декодируя сущности и перекодируя в CP1251). */
static int add_text_slice(int start, int end) {
    int i = start, off = text_used;
    while (i < end && text_used < TEXT_CAP - 4) {
        unsigned char c = html_buf[i];
        if (c == '&') {
            char ent[8]; int en = 0, used = 0;
            if (decode_ent(html_buf, i, end, ent, &en, &used) && used > 0) {
                for (int k = 0; k < en && text_used < TEXT_CAP - 1; k++)
                    text_pool[text_used++] = ent[k];
                i += used;
                continue;
            }
            text_pool[text_used++] = '&';
            i++;
            continue;
        }
        if (c < 0x20 && c != '\n' && c != '\r' && c != '\t') { i++; continue; }
        if (c >= 0x80) {
            if (page_cp1251) {
                text_pool[text_used++] = (char)(c == 0xA0 ? ' ' : c);
                i++;
                continue;
            }
            int cp = -1, len = 1;
            if ((c & 0xE0) == 0xC0 && i + 1 < end && (html_buf[i + 1] & 0xC0) == 0x80) {
                cp = ((c & 0x1F) << 6) | (html_buf[i + 1] & 0x3F); len = 2;
            } else if ((c & 0xF0) == 0xE0 && i + 2 < end &&
                       (html_buf[i + 1] & 0xC0) == 0x80 && (html_buf[i + 2] & 0xC0) == 0x80) {
                cp = ((c & 0x0F) << 12) | ((html_buf[i + 1] & 0x3F) << 6) | (html_buf[i + 2] & 0x3F);
                len = 3;
            } else if ((c & 0xF8) == 0xF0 && i + 3 < end &&
                       (html_buf[i + 1] & 0xC0) == 0x80 && (html_buf[i + 2] & 0xC0) == 0x80 &&
                       (html_buf[i + 3] & 0xC0) == 0x80) {
                cp = ((c & 0x07) << 18) | ((html_buf[i + 1] & 0x3F) << 12) |
                     ((html_buf[i + 2] & 0x3F) << 6) | (html_buf[i + 3] & 0x3F); len = 4;
            }
            if (cp < 0) { text_pool[text_used++] = (char)c; i++; continue; }
            if (cp == 0x00A0) text_pool[text_used++] = ' ';
            else if (cp == 0x2018 || cp == 0x2019) text_pool[text_used++] = '\'';
            else if (cp == 0x201C || cp == 0x201D) text_pool[text_used++] = '"';
            else if (cp == 0x2013 || cp == 0x2014) text_pool[text_used++] = '-';
            else if (cp == 0x2026) { text_pool[text_used++]='.'; text_pool[text_used++]='.'; text_pool[text_used++]='.'; }
            else text_pool[text_used++] = (char)cp1251_byte((unsigned int)cp);
            i += len;
            continue;
        }
        text_pool[text_used++] = (char)c;
        i++;
    }
    return text_used - off;
}

static int pool_add_str(const char *s) {
    int off = text_used;
    while (*s && text_used < TEXT_CAP - 1) text_pool[text_used++] = *s++;
    return off;
}

/* ─── Атрибуты и теги ──────────────────────────────────────────────────── */
static int attr_value(const unsigned char *tag, int taglen, const char *name,
                      char *out, int outsz) {
    int nl = slen(name), i = 0;
    if (out && outsz > 0) out[0] = 0;
    while (i < taglen) {
        int ns, ne, matched;
        while (i < taglen && is_space(tag[i])) i++;
        if (i >= taglen) break;
        ns = i;
        while (i < taglen && !is_space(tag[i]) && tag[i] != '=' && tag[i] != '/') i++;
        ne = i;
        matched = (ne - ns == nl);
        for (int k = 0; matched && k < nl; k++)
            if (lower_c(tag[ns + k]) != name[k]) matched = 0;
        while (i < taglen && is_space(tag[i])) i++;
        if (i >= taglen || tag[i] != '=') {
            if (matched) return 0;
            if (i < taglen && (tag[i] == '/' || tag[i] == '=')) i++;
            continue;
        }
        i++;
        while (i < taglen && is_space(tag[i])) i++;
        {
            int n = 0;
            if (i < taglen && (tag[i] == '"' || tag[i] == '\'')) {
                char q = (char)tag[i++];
                while (i < taglen && tag[i] != q) {
                    if (matched && out && n < outsz - 1) out[n++] = (char)tag[i];
                    i++;
                }
                if (i < taglen) i++;
            } else {
                while (i < taglen && !is_space(tag[i]) && tag[i] != '>') {
                    if (matched && out && n < outsz - 1) out[n++] = (char)tag[i];
                    i++;
                }
            }
            if (matched) {
                int o = 0;
                if (out) {
                    for (int k = 0; k < n && out[k]; ) {
                        if (out[k] == '&') {
                            char ent[8]; int en = 0, used = 0;
                            if (decode_ent((const unsigned char *)out, k, n, ent, &en, &used) && used > 0) {
                                for (int q = 0; q < en && o < outsz - 1; q++) out[o++] = ent[q];
                                k += used; continue;
                            }
                        }
                        if (o < outsz - 1) out[o++] = out[k];
                        k++;
                    }
                    out[o] = 0;
                }
                return out ? o : n;
            }
        }
    }
    return 0;
}

static int attr_present(const unsigned char *tag, int taglen, const char *name) {
    int nl = slen(name), i = 0;
    while (i < taglen) {
        int ns, ne, matched;
        while (i < taglen && is_space(tag[i])) i++;
        if (i >= taglen) break;
        ns = i;
        while (i < taglen && !is_space(tag[i]) && tag[i] != '=' && tag[i] != '/') i++;
        ne = i;
        matched = (ne - ns == nl);
        for (int k = 0; matched && k < nl; k++)
            if (lower_c(tag[ns + k]) != name[k]) matched = 0;
        if (matched) return 1;
        while (i < taglen && is_space(tag[i])) i++;
        if (i < taglen && tag[i] == '=') {
            i++;
            while (i < taglen && is_space(tag[i])) i++;
            if (i < taglen && (tag[i] == '"' || tag[i] == '\'')) {
                char q = (char)tag[i++];
                while (i < taglen && tag[i] != q) i++;
                if (i < taglen) i++;
            } else {
                while (i < taglen && !is_space(tag[i]) && tag[i] != '>') i++;
            }
        } else if (i < taglen && (tag[i] == '/' || tag[i] == '=')) {
            i++;
        }
    }
    return 0;
}

static int node_attr(int ni, const char *name, char *out, int outsz) {
    if (ni < 0 || ni >= node_count || nodes[ni].is_text) return 0;
    return attr_value(html_buf + nodes[ni].tag_off, nodes[ni].tag_len, name, out, outsz);
}
static int node_attr_present(int ni, const char *name) {
    if (ni < 0 || ni >= node_count || nodes[ni].is_text) return 0;
    return attr_present(html_buf + nodes[ni].tag_off, nodes[ni].tag_len, name);
}

/* ─── URL ──────────────────────────────────────────────────────────────── */
static void url_strip_frag(const char *u, char *out, int cap) {
    int i = 0;
    while (u && u[i] && u[i] != '#' && i < cap - 1) { out[i] = u[i]; i++; }
    out[i] = 0;
}
static void url_get_frag(const char *u, char *out, int cap) {
    int i = 0, o = 0;
    out[0] = 0;
    while (u && u[i] && u[i] != '#') i++;
    if (!u || u[i] != '#') return;
    i++;
    while (u[i] && o < cap - 1) out[o++] = u[i++];
    out[o] = 0;
}
static int mem_cmp_ci_n(const char *a, const char *b, int n);
static int mem_find_ci(const unsigned char *h, int len, const char *needle);
static int b64_url_val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-' || c == '+') return 62;
    if (c == '_' || c == '/') return 63;
    return -1;
}
/* Bing оборачивает ссылки выдачи в /ck/a?...&u=a1<base64url>. */
static void unwrap_bing_url(char *url, int cap) {
    char out[URL_CAP];
    int i, u = -1, o = 0, acc = 0, bits = 0, ok = 0;
    int n = slen(url);
    if (mem_find_ci((const unsigned char *)url, n, "bing.com/ck/a") < 0) return;
    for (i = 0; i + 3 < n; i++) {
        if ((url[i] == '?' || url[i] == '&') && url[i + 1] == 'u' && url[i + 2] == '=' &&
            url[i + 3] == 'a' && i + 4 < n && url[i + 4] == '1') {
            u = i + 5;
            break;
        }
    }
    if (u < 0) return;
    for (; u < n && url[u] != '&' && url[u] != '#'; u++) {
        int v = b64_url_val((unsigned char)url[u]);
        if (v < 0) break;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o < (int)sizeof(out) - 1) out[o++] = (char)((acc >> bits) & 0xFF);
            ok = 1;
        }
    }
    out[o] = 0;
    if (ok && o > 10 && (mem_cmp_ci_n(out, "http://", 7) || mem_cmp_ci_n(out, "https://", 8))) {
        if (o >= cap) o = cap - 1;
        for (i = 0; i < o; i++) url[i] = out[i];
        url[o] = 0;
    }
}
static int url_has_scheme(const char *u) {
    for (int i = 0; u[i]; i++) {
        if (u[i] == ':') return (u[i + 1] == '/' && u[i + 2] == '/');
        if (u[i] == '/' || is_space((unsigned char)u[i])) return 0;
    }
    return 0;
}
static int scheme_is(const char *s, int len, const char *want) {
    int i = 0;
    for (; i < len && want[i]; i++)
        if (lower_c((unsigned char)s[i]) != want[i]) return 0;
    return i == len && want[len] == 0;
}

static int resolve_url(const char *base, const char *href_in, char *out, int outsz) {
    char raw[URL_CAP];
    char bno[URL_CAP], bpath[PATH_CAP], sch[12], host[HOST_CAP];
    int port = 80, i = 0, n = 0, sep = -1;
    const char *href = skip_spaces(href_in);
    while (*href && is_space((unsigned char)*href)) href++;
    scopy(raw, sizeof(raw), href);
    n = slen(raw);
    while (n > 0 && is_space((unsigned char)raw[n - 1])) raw[--n] = 0;
    if (!raw[0]) { scopy(out, outsz, base); return 1; }
    /* Отсекаем javascript:, mailto:, data: и прочее. */
    for (i = 0; raw[i]; i++) {
        if (raw[i] == ':') {
            if (raw[i + 1] == '/' && raw[i + 2] == '/') {
                if (scheme_is(raw, i, "http") || scheme_is(raw, i, "https") ||
                    scheme_is(raw, i, "file")) { scopy(out, outsz, raw); return 1; }
            }
            return 0;
        }
        if (raw[i] == '/' || raw[i] == '?' || raw[i] == '#') break;
    }
    if (raw[0] == '#') {
        url_strip_frag(base, out, outsz);
        sappend(out, outsz, raw);
        return 1;
    }
    url_strip_frag(base, bno, sizeof(bno));
    if (scheme_is(bno, 4, "file")) {
        /* абсолютный путь или относительный к локальному файлу */
        int last = -1;
        if (raw[0] == '/') {
            scopy(out, outsz, "file://");
            sappend(out, outsz, raw);
            return 1;
        }
        scopy(bpath, sizeof(bpath), bno + 7);
        for (i = 0; bpath[i]; i++) if (bpath[i] == '/') last = i;
        scopy(out, outsz, "file://");
        for (i = 0; i <= last && slen(out) < outsz - 1; i++) sappend_ch(out, outsz, bpath[i]);
        sappend(out, outsz, raw);
        return 1;
    }
    {
        const char *p = bno;
        const char *cs = "http";
        sep = -1;
        for (i = 0; p[i]; i++)
            if (p[i] == ':' && p[i + 1] == '/' && p[i + 2] == '/') { sep = i; break; }
        if (sep < 0) { scopy(out, outsz, raw); return 1; }
        for (i = 0; i < sep && i < (int)sizeof(sch) - 1; i++) sch[i] = p[i];
        sch[i] = 0;
        if (!scheme_is(sch, slen(sch), "http") && !scheme_is(sch, slen(sch), "https")) {
            cs = "http";
        }
        if (raw[0] == '/' && raw[1] == '/') {
            scopy(out, outsz, sch);
            sappend(out, outsz, ":");
            sappend(out, outsz, raw);
            return 1;
        }
        /* Разбираем base host/port/path. */
        {
            const char *h = p + sep + 3;
            int hn = 0, pn = 0;
            int bport = scheme_is(sch, slen(sch), "https") ? 443 : 80;
            while (h[0] && h[0] != '/' && h[0] != '?' && h[0] != '#' && h[0] != ':' && hn < HOST_CAP - 1)
                host[hn++] = *h++;
            host[hn] = 0;
            if (*h == ':') {
                h++;
                pn = 0;
                while (*h >= '0' && *h <= '9') { pn = pn * 10 + (*h - '0'); h++; }
                if (pn > 0) bport = pn;
            }
            if (*h == 0) { bpath[0] = '/'; bpath[1] = 0; }
            else {
                int bn = 0;
                while (h[bn] && bn < PATH_CAP - 1) { bpath[bn] = h[bn]; bn++; }
                bpath[bn] = 0;
            }
            if (raw[0] == '/') {
                scopy(out, outsz, sch);
                sappend(out, outsz, "://");
                sappend(out, outsz, host);
                if (bport != (scheme_is(sch, slen(sch), "https") ? 443 : 80)) {
                    char pb[12]; int pn2 = 0, v = bport;
                    while (v > 0) { pb[pn2++] = (char)('0' + v % 10); v /= 10; }
                    sappend_ch(out, outsz, ':');
                    while (pn2 > 0) sappend_ch(out, outsz, pb[--pn2]);
                }
                sappend(out, outsz, raw);
                return 1;
            }
            if (raw[0] == '?') {
                char tmp[PATH_CAP];
                int q = 0, nn = 0;
                while (bpath[q] && bpath[q] != '?') q++;
                for (i = 0; i < q && nn < PATH_CAP - 1; i++) tmp[nn++] = bpath[i];
                for (i = 0; raw[i] && nn < PATH_CAP - 1; i++) tmp[nn++] = raw[i];
                tmp[nn] = 0;
                scopy(out, outsz, sch); sappend(out, outsz, "://"); sappend(out, outsz, host);
                if (bport != (scheme_is(sch, slen(sch), "https") ? 443 : 80)) {
                    char pb[12]; int pn2 = 0, v = bport;
                    while (v > 0) { pb[pn2++] = (char)('0' + v % 10); v /= 10; }
                    sappend_ch(out, outsz, ':'); while (pn2 > 0) sappend_ch(out, outsz, pb[--pn2]);
                }
                sappend(out, outsz, tmp);
                return 1;
            }
            /* Относительный путь. */
            {
                char tmp[PATH_CAP], norm[PATH_CAP];
                int last = -1, nn = 0, m = 0, k = 0;
                for (i = 0; bpath[i]; i++) if (bpath[i] == '/') last = i;
                for (i = 0; i <= last && nn < PATH_CAP - 1; i++) tmp[nn++] = bpath[i];
                for (i = 0; raw[i] && nn < PATH_CAP - 1; i++) tmp[nn++] = raw[i];
                tmp[nn] = 0;
                /* нормализуем . и .. */
                norm[m++] = '/';
                k = 0;
                while (k < nn) {
                    int sk, sl;
                    if (tmp[k] == '/') { k++; continue; }
                    sk = k;
                    while (k < nn && tmp[k] != '/') k++;
                    sl = k - sk;
                    if (sl == 1 && tmp[sk] == '.') { }
                    else if (sl == 2 && tmp[sk] == '.' && tmp[sk + 1] == '.') {
                        if (m > 1) { m--; while (m > 1 && norm[m - 1] != '/') m--; }
                    } else {
                        if (m > 1 && m < PATH_CAP - 1) norm[m++] = '/';
                        for (int q = sk; q < k && m < PATH_CAP - 1; q++) norm[m++] = tmp[q];
                    }
                }
                if (nn > 0 && tmp[nn - 1] == '/' && m < PATH_CAP - 1) norm[m++] = '/';
                norm[m] = 0;
                scopy(out, outsz, sch); sappend(out, outsz, "://"); sappend(out, outsz, host);
                if (bport != (scheme_is(sch, slen(sch), "https") ? 443 : 80)) {
                    char pb[12]; int pn2 = 0, v = bport;
                    while (v > 0) { pb[pn2++] = (char)('0' + v % 10); v /= 10; }
                    sappend_ch(out, outsz, ':'); while (pn2 > 0) sappend_ch(out, outsz, pb[--pn2]);
                }
                sappend(out, outsz, norm);
                return 1;
            }
        }
    }
}

/* ─── Сеть: HTTP/HTTPS и локальные файлы ───────────────────────────────── */
static int net_send_all(const void *buf, unsigned int len) {
    unsigned int off = 0;
    unsigned long long deadline = abi_ticks() + 6000;
    while (off < len) {
        int n = abi_send((const char *)buf + off, len - off);
        if (n > 0) { off += (unsigned int)n; continue; }
        if (n == NET_ERR || n == NET_EOF) return -1;
        if (abi_ticks() > deadline) return -1;
        abi_sleep(abi_ticks() + 2);
    }
    return (int)off;
}
static int tls_tr_send(void *ctx, const uint8_t *buf, size_t len) {
    (void)ctx; return net_send_all(buf, (unsigned int)len);
}
static int tls_tr_recv(void *ctx, uint8_t *buf, size_t max) {
    (void)ctx;
    unsigned long long deadline = abi_ticks() + 8000;
    for (;;) {
        int n = abi_recv(buf, (unsigned int)max);
        if (n > 0) return n;
        if (n == NET_EOF) return 0;
        if (n == NET_ERR) return -1;
        if (abi_ticks() > deadline) return 0;
        abi_sleep(abi_ticks() + 2);
    }
}
static void tls_tr_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    static uint8_t seed[SHA256_DIGEST];
    static unsigned long long ctr;
    static int init;
    if (!init) {
        sha256_ctx sc;
        unsigned long long t = abi_ticks();
        unsigned long long a = (unsigned long long)(uintptr_t)out;
        sha256_init(&sc);
        sha256_update(&sc, &t, sizeof(t));
        sha256_update(&sc, &a, sizeof(a));
        sha256_final(&sc, seed);
        init = 1;
    }
    while (len) {
        uint8_t h[SHA256_DIGEST];
        sha256_ctx sc;
        sha256_init(&sc);
        sha256_update(&sc, seed, sizeof(seed));
        sha256_update(&sc, &ctr, sizeof(ctr));
        sha256_final(&sc, h);
        ctr++;
        size_t take = len < sizeof(h) ? len : sizeof(h);
        for (size_t i = 0; i < take; i++) out[i] = h[i];
        sha256(seed, sizeof(seed), seed);
        out += take; len -= take;
    }
}

static int mem_find_ci(const unsigned char *h, int len, const char *needle);
static tls_conn tls;
static char req_buf[8192];

/* Достаточно ли уже принято байт для полного HTTP-ответа? Это позволяет
 * не ждать таймаута закрытия соединения для keep-alive серверов. */
static int http_response_complete(const unsigned char *buf, int total) {
    int hdr_end = -1, status = 0, cl = -1, chunked = 0;
    int i;
    for (i = 0; i + 3 < total; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') { hdr_end = i + 4; break; }
        if (buf[i] == '\n' && buf[i + 1] == '\n') { hdr_end = i + 2; break; }
    }
    if (hdr_end < 0) return 0;
    if (total >= 12 && buf[0] == 'H' && buf[1] == 'T' && buf[2] == 'T' && buf[3] == 'P')
        status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');
    if (status == 204 || status == 304 || (status >= 100 && status < 200)) return 1;
    /* Разбираем заголовки построчно. */
    i = 0;
    while (i < hdr_end) {
        int s = i, e = i;
        while (e < hdr_end && buf[e] != '\n' && buf[e] != '\r') e++;
        if (e - s > 14) {
            if (lower_c(buf[s]) == 'c' && lower_c(buf[s + 1]) == 'o' &&
                mem_find_ci(buf + s, e - s, "content-length:") == 0) {
                int p = s + 15;
                while (p < e && (buf[p] == ' ' || buf[p] == '\t')) p++;
                cl = 0;
                while (p < e && buf[p] >= '0' && buf[p] <= '9') { cl = cl * 10 + (buf[p] - '0'); p++; }
            }
            if (lower_c(buf[s]) == 't' && mem_find_ci(buf + s, e - s, "transfer-encoding:") == 0 &&
                mem_find_ci(buf + s, e - s, "chunked") >= 0)
                chunked = 1;
        }
        i = e;
        while (i < hdr_end && (buf[i] == '\r' || buf[i] == '\n')) i++;
        if (i == e) break;
    }
    if (chunked) {
        int pos = hdr_end;
        for (;;) {
            int sz = 0, any = 0, k = pos;
            while (k < total && buf[k] != '\r' && buf[k] != '\n') {
                int c = lower_c(buf[k]), d;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (c == ';') break;
                else return 0;
                sz = sz * 16 + d; any = 1; k++;
            }
            if (!any || k >= total) return 0;
            while (k < total && buf[k] != '\n') k++;
            if (k >= total) return 0;
            k++;
            if (sz == 0) return 1;
            pos = k + sz;
            if (pos + 2 > total) return 0;
            pos += 2; /* CRLF после данных чанка */
        }
    }
    if (cl >= 0) return total >= hdr_end + cl;
    return 0;
}

static int mem_cmp_ci_n(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++)
        if (lower_c((unsigned char)a[i]) != lower_c((unsigned char)b[i])) return 0;
    return 1;
}
static int mem_find_ci(const unsigned char *h, int len, const char *needle) {
    int nl = slen(needle);
    for (int i = 0; i + nl <= len; i++) {
        int ok = 1;
        for (int k = 0; k < nl; k++)
            if (lower_c(h[i + k]) != lower_c((unsigned char)needle[k])) { ok = 0; break; }
        if (ok) return i;
    }
    return -1;
}
static void find_header_val(const unsigned char *buf, int hlen, const char *name, char *out, int outsz) {
    int nl = slen(name), i = 0;
    if (out && outsz > 0) out[0] = 0;
    while (i < hlen) {
        int start = i, end = i;
        while (end < hlen && buf[end] != '\n' && buf[end] != '\r') end++;
        if (end - start >= nl + 1 && lower_c(buf[start]) == lower_c(name[0])) {
            int ok = 1;
            for (int k = 0; k < nl; k++)
                if (lower_c(buf[start + k]) != lower_c((unsigned char)name[k])) { ok = 0; break; }
            if (ok && buf[start + nl] == ':') {
                int v = start + nl + 1, o = 0;
                while (v < end && (buf[v] == ' ' || buf[v] == '\t')) v++;
                while (v < end && o < outsz - 1) out[o++] = (char)buf[v++];
                while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\t')) o--;
                if (out) out[o] = 0;
                return;
            }
        }
        i = end;
        while (i < hlen && (buf[i] == '\r' || buf[i] == '\n')) i++;
        if (i == end) break;
    }
}
static void guess_ctype(const char *path, char *out, int outsz) {
    const char *dot = path;
    for (const char *p = path; *p; p++) if (*p == '.') dot = p;
    if (str_ieq(dot, ".html") || str_ieq(dot, ".htm")) scopy(out, outsz, "text/html; charset=utf-8");
    else if (str_ieq(dot, ".css")) scopy(out, outsz, "text/css");
    else if (str_ieq(dot, ".png")) scopy(out, outsz, "image/png");
    else if (str_ieq(dot, ".jpg") || str_ieq(dot, ".jpeg")) scopy(out, outsz, "image/jpeg");
    else if (str_ieq(dot, ".bmp")) scopy(out, outsz, "image/bmp");
    else scopy(out, outsz, "text/plain; charset=utf-8");
}

static int read_local_file(const char *path, unsigned char *buf, int cap, int *out_len) {
    int fd = (int)abi_open(path, O_RDONLY);
    int total = 0;
    if (fd < 0) return 0;
    while (total < cap) {
        long n = abi_read(fd, buf + total, (unsigned long)(cap - total));
        if (n <= 0) break;
        total += (int)n;
    }
    abi_close(fd);
    *out_len = total;
    return 1;
}

/* ─── Куки ─────────────────────────────────────────────────────────────── */
struct Cookie {
    char name[48];
    char value[512];
    char domain[80];
    int sub;
};
static struct Cookie cookies[MAX_COOKIES];
static int cookie_count;

static void host_lower(const char *in, char *out, int cap) {
    int i = 0;
    while (in && in[i] && i < cap - 1) { out[i] = (char)lower_c((unsigned char)in[i]); i++; }
    out[i] = 0;
}
static void cookie_store(const char *host, const char *val, int len) {
    char sc[1200], name[48], value[512], dom[80];
    int n = 0, i = 0, eq = -1, sub = 0;
    if (len > (int)sizeof(sc) - 1) len = (int)sizeof(sc) - 1;
    for (int k = 0; k < len; k++) sc[k] = val[k];
    sc[len] = 0;
    host_lower(host, dom, sizeof(dom));
    while (n < len && sc[n] != ';' && !is_space((unsigned char)sc[n])) n++;
    for (int k = 0; k < n; k++) if (sc[k] == '=') { eq = k; break; }
    if (eq <= 0) return;
    {
        int nl = eq, vl;
        if (nl > (int)sizeof(name) - 1) nl = (int)sizeof(name) - 1;
        for (int k = 0; k < nl; k++) name[k] = sc[k];
        name[nl] = 0;
        vl = n - eq - 1;
        if (vl < 0) vl = 0;
        if (vl > (int)sizeof(value) - 1) vl = (int)sizeof(value) - 1;
        for (int k = 0; k < vl; k++) value[k] = sc[eq + 1 + k];
        value[vl] = 0;
    }
    /* Атрибуты. */
    i = n;
    while (i < len) {
        int st, e;
        while (i < len && (sc[i] == ';' || is_space((unsigned char)sc[i]))) i++;
        if (i >= len) break;
        st = i;
        while (i < len && sc[i] != ';') i++;
        e = i;
        while (e > st && is_space((unsigned char)sc[e - 1])) e--;
        if (e - st > 7 && mem_cmp_ci_n(sc + st, "domain=", 7)) {
            int d0 = st + 7, dl = e - d0;
            while (dl > 0 && sc[d0] == '.') { d0++; dl--; }
            if (dl >= (int)sizeof(dom)) dl = (int)sizeof(dom) - 1;
            for (int k = 0; k < dl; k++) dom[k] = (char)lower_c((unsigned char)sc[d0 + k]);
            dom[dl] = 0;
            sub = 1;
        } else if (e - st >= 9 && mem_cmp_ci_n(sc + st, "max-age=0", 9)) {
            /* удалить такую куку */
            /* (упрощённо: имя и дом совпадут ниже) */
        }
    }
    if (!name[0]) return;
    for (int c = 0; c < cookie_count; c++) {
        if (str_ieq(cookies[c].name, name) && str_ieq(cookies[c].domain, dom)) {
            scopy(cookies[c].value, sizeof(cookies[c].value), value);
            cookies[c].sub = sub;
            return;
        }
    }
    if (cookie_count < MAX_COOKIES) {
        struct Cookie *c = &cookies[cookie_count++];
        for (unsigned k = 0; k < sizeof(*c); k++) ((unsigned char *)c)[k] = 0;
        scopy(c->name, sizeof(c->name), name);
        scopy(c->value, sizeof(c->value), value);
        scopy(c->domain, sizeof(c->domain), dom);
        c->sub = sub;
    }
}
static int cookie_domain_match(const char *host, const char *dom, int sub) {
    char h[128];
    int hl, dl;
    host_lower(host, h, sizeof(h));
    hl = slen(h);
    dl = slen(dom);
    if (hl == dl && str_ieq(h, dom)) return 1;
    if (sub && hl > dl && h[hl - dl - 1] == '.' && str_ieq(h + hl - dl, dom)) return 1;
    return 0;
}
static void cookie_header(const char *host, char *out, int cap) {
    int o = 0;
    out[0] = 0;
    for (int c = 0; c < cookie_count; c++) {
        struct Cookie *ck = &cookies[c];
        if (!cookie_domain_match(host, ck->domain, ck->sub)) continue;
        if (o > 0) { if (o < cap - 2) { out[o++] = ';'; out[o++] = ' '; } }
        int nl = slen(ck->name), vl = slen(ck->value);
        for (int k = 0; k < nl && o < cap - 3; k++) out[o++] = ck->name[k];
        if (o < cap - 3) out[o++] = '=';
        for (int k = 0; k < vl && o < cap - 3; k++) out[o++] = ck->value[k];
    }
    out[o] = 0;
}
static void cookies_from_headers(const unsigned char *buf, int hdr_end, const char *host) {
    int i = 0;
    while (i < hdr_end) {
        int s = i, e = i;
        while (e < hdr_end && buf[e] != '\n' && buf[e] != '\r') e++;
        if (e - s > 11 && mem_cmp_ci_n((const char *)buf + s, "set-cookie:", 11)) {
            int v = s + 11;
            while (v < e && (buf[v] == ' ' || buf[v] == '\t')) v++;
            if (v < e) cookie_store(host, (const char *)buf + v, e - v);
        }
        i = e;
        while (i < hdr_end && (buf[i] == '\r' || buf[i] == '\n')) i++;
    }
}

static int net_conn_sid = -1, net_conn_https, net_conn_port, net_reused;
static char net_conn_host[HOST_CAP];
static void net_close_conn(void) {
    if (net_conn_sid >= 0) {
        cursock = net_conn_sid;
        abi_net_close();
    }
    net_conn_sid = -1;
    net_conn_host[0] = 0;
}
static int net_open(const char *host, int port, int https, char *err, int errsz) {
    unsigned char ips[32];
    char ip[64];
    int n, o, k;
    unsigned long long deadline;
    net_reused = 0;
    if (net_conn_sid >= 0 && net_conn_https == https && net_conn_port == port &&
        str_ieq(net_conn_host, host) && abi_state(net_conn_sid) == 3) {
        cursock = net_conn_sid;
        net_reused = 1;
        return 1;
    }
    net_close_conn();
    n = abi_resolve(host, ips, 8);
    if (n <= 0) { scopy(err, errsz, "cannot resolve host"); return 0; }
    if (n > 8) n = 8;
    o = 0;
    for (k = 0; k < 4 && o < (int)sizeof(ip) - 4; k++) {
        int v = ips[k];
        char tb[4]; int tn = 0;
        if (v == 0) tb[tn++] = '0';
        while (v > 0) { tb[tn++] = (char)('0' + v % 10); v /= 10; }
        if (k) ip[o++] = '.';
        while (tn > 0) ip[o++] = tb[--tn];
    }
    ip[o] = 0;
    deadline = abi_ticks() + 7000;
    while (1) {
        int sid = abi_connect(ip, (unsigned int)port);
        if (sid < 0) { scopy(err, errsz, "connect failed"); return 0; }
        cursock = sid;
        {
            int sc = abi_state(cursock);
            if (sc == 3) break;
            if (sc == 6 || sc < 0) {
                scopy(err, errsz, "connection refused");
                net_close_conn(); return 0;
            }
        }
        if (abi_ticks() > deadline) {
            scopy(err, errsz, "connect timeout");
            net_close_conn(); return 0;
        }
        abi_sleep(abi_ticks() + 2);
    }
    if (https) {
        tls_transport tr;
        tr.send = tls_tr_send; tr.recv = tls_tr_recv; tr.random = tls_tr_random; tr.ctx = NULL;
        tls_conn_init(&tls, tr);
        if (tls_handshake(&tls, host) < 0) {
            scopy(err, errsz, "tls handshake failed");
            net_close_conn(); return 0;
        }
    }
    net_conn_sid = cursock;
    net_conn_https = https;
    net_conn_port = port;
    scopy(net_conn_host, sizeof(net_conn_host), host);
    return 1;
}

/* fetch_url: GET или POST. Возвращает 1 и тело в buf[0..out_len). */
static int fetch_url(const char *url, unsigned char *buf, int cap, int *out_len,
                     char *ctype, int ctypesz, char *location, int locsz,
                     int *status_out, const char *post_body, int post_len,
                     char *err, int errsz) {
    char host[HOST_CAP], path[PATH_CAP];
    int https = 0, port = 80;
    if (out_len) *out_len = 0;
    if (ctype && ctypesz) ctype[0] = 0;
    if (location && locsz) location[0] = 0;
    if (status_out) *status_out = 0;
    if (err && errsz) err[0] = 0;
    if (scheme_is(url, 4, "file")) {
        const char *p = url + 7;
        if (p[0] == '/' && p[1] == '/') p++;
        if (!read_local_file(p, buf, cap, out_len)) {
            scopy(err, errsz, "cannot open file");
            return 0;
        }
        guess_ctype(p, ctype, ctypesz);
        if (status_out) *status_out = 200;
        return 1;
    }
    if (url[0] == '/') {
        if (!read_local_file(url, buf, cap, out_len)) {
            scopy(err, errsz, "cannot open file");
            return 0;
        }
        guess_ctype(url, ctype, ctypesz);
        if (status_out) *status_out = 200;
        return 1;
    }
    {
        int sep = -1, i;
        for (i = 0; url[i]; i++)
            if (url[i] == ':' && url[i + 1] == '/' && url[i + 2] == '/') { sep = i; break; }
        if (sep < 0) { scopy(err, errsz, "bad url"); return 0; }
        https = scheme_is(url, sep, "https");
        port = https ? 443 : 80;
        {
            const char *p = url + sep + 3;
            int hn = 0, pn = 0;
            while (*p && *p != '/' && *p != '?' && *p != '#' && *p != ':' && hn < HOST_CAP - 1)
                host[hn++] = *p++;
            host[hn] = 0;
            if (*p == ':') {
                p++;
                while (*p >= '0' && *p <= '9') { pn = pn * 10 + (*p - '0'); p++; }
                if (pn > 0) port = pn;
            }
            {
                int pth = 0;
                if (*p == 0) { path[pth++] = '/'; }
                else if (*p == '?') { path[pth++] = '/'; }
                while (*p && *p != '#' && pth < PATH_CAP - 1) path[pth++] = *p++;
                path[pth] = 0;
            }
        }
    }
    {
        if (!net_open(host, port, https, err, errsz)) return 0;
        {
            int rr = 0;
            const char *m = post_body ? "POST " : "GET ";
            while (*m) req_buf[rr++] = *m++;
            {
                static const char *hexd = "0123456789ABCDEF";
                for (const char *pp = path; *pp && rr < (int)sizeof(req_buf) - 16; pp++) {
                    unsigned char c = (unsigned char)*pp;
                    if (c <= 0x20 || c >= 0x7F) {
                        req_buf[rr++] = '%'; req_buf[rr++] = hexd[c >> 4]; req_buf[rr++] = hexd[c & 15];
                    } else req_buf[rr++] = (char)c;
                }
            }
            m = " HTTP/1.1\r\nHost: ";
            while (*m) req_buf[rr++] = *m++;
            for (const char *hh = host; *hh && rr < (int)sizeof(req_buf) - 8; ) req_buf[rr++] = *hh++;
            if (port != (https ? 443 : 80)) {
                char pb[12]; int pn = 0, v = port;
                req_buf[rr++] = ':';
                while (v > 0) { pb[pn++] = (char)('0' + v % 10); v /= 10; }
                while (pn > 0) req_buf[rr++] = pb[--pn];
            }
            m = "\r\nUser-Agent: Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
                "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36\r\n"
                "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n"
                "Accept-Encoding: identity\r\nConnection: keep-alive\r\n";
            while (*m && rr < (int)sizeof(req_buf) - 4) req_buf[rr++] = *m++;
            if (cookie_count > 0) {
                char ck[1400];
                cookie_header(host, ck, sizeof(ck));
                if (ck[0]) {
                    m = "Cookie: ";
                    while (*m && rr < (int)sizeof(req_buf) - 4) req_buf[rr++] = *m++;
                    for (int k = 0; ck[k] && rr < (int)sizeof(req_buf) - 4; k++) req_buf[rr++] = ck[k];
                    req_buf[rr++] = '\r'; req_buf[rr++] = '\n';
                }
            }
            if (post_body) {
                m = "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: ";
                while (*m) req_buf[rr++] = *m++;
                {
                    char nb[16]; int nn = 0, v = post_len;
                    if (v == 0) nb[nn++] = '0';
                    while (v > 0) { nb[nn++] = (char)('0' + v % 10); v /= 10; }
                    while (nn > 0) req_buf[rr++] = nb[--nn];
                }
                req_buf[rr++] = '\r'; req_buf[rr++] = '\n';
            }
            req_buf[rr++] = '\r'; req_buf[rr++] = '\n';
            if (post_body && post_len > 0) {
                if (rr + post_len >= (int)sizeof(req_buf)) post_len = (int)sizeof(req_buf) - rr - 1;
                for (int k = 0; k < post_len; k++) req_buf[rr++] = post_body[k];
            }
            {
                int send_ok = https ? (tls_write(&tls, (const uint8_t *)req_buf, (size_t)rr) >= 0)
                                    : (net_send_all(req_buf, (unsigned int)rr) >= 0);
                if (!send_ok && net_reused) {
                    net_close_conn();
                    if (net_open(host, port, https, err, errsz)) {
                        send_ok = https ? (tls_write(&tls, (const uint8_t *)req_buf, (size_t)rr) >= 0)
                                        : (net_send_all(req_buf, (unsigned int)rr) >= 0);
                    }
                }
                if (!send_ok) {
                    scopy(err, errsz, "send failed");
                    net_close_conn();
                    return 0;
                }
            }
        }
        {
            int total = 0;
            if (https) {
                while (total < cap) {
                    int n = tls_read(&tls, buf + total, (size_t)(cap - total));
                    if (n > 0) {
                        total += n;
                        if (http_response_complete(buf, total)) break;
                        continue;
                    }
                    break;
                }
            } else {
                unsigned long long dl = abi_ticks() + 8000;
                while (total < cap) {
                    int n = abi_recv(buf + total, (unsigned int)(cap - total));
                    if (n > 0) {
                        total += n;
                        if (http_response_complete(buf, total)) break;
                        continue;
                    }
                    if (n == NET_EOF) break;
                    if (n == NET_ERR) { scopy(err, errsz, "connection reset"); net_close_conn(); return 0; }
                    if (abi_ticks() > dl) { if (total > 0) break; scopy(err, errsz, "receive timeout"); net_close_conn(); return 0; }
                    abi_sleep(abi_ticks() + 2);
                }
            }
            if (total <= 0) { net_close_conn(); scopy(err, errsz, "empty response"); return 0; }
            /* разбор заголовков */
            int hdr_end = -1;
            for (int i = 0; i + 3 < total; i++) {
                if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') { hdr_end = i + 4; break; }
                if (buf[i] == '\n' && buf[i + 1] == '\n') { hdr_end = i + 2; break; }
            }
            if (hdr_end < 0) { net_close_conn(); scopy(err, errsz, "bad response"); return 0; }
            {
                int complete = http_response_complete(buf, total);
                char conn_hdr[32];
                int keep = complete;
                find_header_val(buf, hdr_end, "connection", conn_hdr, sizeof(conn_hdr));
                if (mem_find_ci((const unsigned char *)conn_hdr, slen(conn_hdr), "close") >= 0)
                    keep = 0;
                if (!keep) net_close_conn();
            }
            {
                int st = 0;
                if (total >= 12 && buf[0] == 'H' && buf[1] == 'T' && buf[2] == 'T' && buf[3] == 'P') {
                    for (int i = 9; i < 12; i++) if (buf[i] >= '0' && buf[i] <= '9') st = st * 10 + (buf[i] - '0');
                }
                if (status_out) *status_out = st;
            }
            find_header_val(buf, hdr_end, "content-type", ctype, ctypesz);
            find_header_val(buf, hdr_end, "location", location, locsz);
            cookies_from_headers(buf, hdr_end, host);
            {
                char te[64];
                find_header_val(buf, hdr_end, "transfer-encoding", te, sizeof(te));
                if (mem_find_ci((const unsigned char *)te, slen(te), "chunked") >= 0) {
                    int src = hdr_end, dst = 0;
                    while (src < total) {
                        int size = 0, any = 0, k = src;
                        while (k < total && buf[k] != '\r' && buf[k] != '\n') {
                            int c = lower_c(buf[k]), d;
                            if (c >= '0' && c <= '9') d = c - '0';
                            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
                            else break;
                            size = size * 16 + d; any = 1; k++;
                        }
                        if (!any || size <= 0) break;
                        while (k < total && buf[k] != '\n') k++;
                        k++;
                        for (int j = 0; j < size && k < total; j++) buf[dst++] = buf[k++];
                        if (k < total && buf[k] == '\r') k++;
                        if (k < total && buf[k] == '\n') k++;
                        src = k;
                    }
                    *out_len = dst;
                } else {
                    int body_len = total - hdr_end;
                    for (int i = 0; i < body_len; i++) buf[i] = buf[hdr_end + i];
                    *out_len = body_len;
                }
            }
            return 1;
        }
    }
}

/* ─── DOM ──────────────────────────────────────────────────────────────── */
static int new_node(int parent, const char *name, int is_text) {
    int i;
    if (node_count >= MAX_NODES) return -1;
    i = node_count++;
    for (int k = 0; k < (int)sizeof(nodes[i]); k++) ((unsigned char *)&nodes[i])[k] = 0;
    nodes[i].parent = parent;
    nodes[i].first = nodes[i].last = nodes[i].next = -1;
    nodes[i].link_id = -1;
    nodes[i].field_id = -1;
    nodes[i].img_id = -1;
    nodes[i].is_text = (unsigned char)is_text;
    if (!is_text) {
        int k = 0;
        while (name && name[k] && k < 11) { nodes[i].name[k] = name[k]; k++; }
        nodes[i].name[k] = 0;
    }
    if (parent >= 0 && parent < node_count) {
        if (nodes[parent].last < 0) nodes[parent].first = i;
        else nodes[nodes[parent].last].next = i;
        nodes[parent].last = i;
    }
    return i;
}
static int node_name_is(int ni, const char *name) {
    return ni >= 0 && ni < node_count && !nodes[ni].is_text &&
           str_ieq(nodes[ni].name, name);
}

static int find_close_tag(int from, const char *name) {
    int nl = slen(name);
    for (int i = from; i + nl + 2 < html_len; i++) {
        if (html_buf[i] != '<' || html_buf[i + 1] != '/') continue;
        int ok = 1;
        for (int k = 0; k < nl; k++)
            if (lower_c(html_buf[i + 2 + k]) != name[k]) { ok = 0; break; }
        if (ok) return i;
    }
    return html_len;
}

static int copy_plain_trimmed(int start, int end, char *out, int cap) {
    int i = start, o = 0;
    while (i < end && is_space(html_buf[i])) i++;
    while (end > i && is_space(html_buf[end - 1])) end--;
    while (i < end && o < cap - 1) {
        unsigned char c = html_buf[i];
        if (c >= 0x20 && c < 0x7F) out[o++] = (char)c;
        else if (c >= 0x80) {
            if (page_cp1251) out[o++] = (char)c;
            else {
                int cp = -1, len = 1;
                if ((c & 0xE0) == 0xC0 && i + 1 < end && (html_buf[i + 1] & 0xC0) == 0x80) {
                    cp = ((c & 0x1F) << 6) | (html_buf[i + 1] & 0x3F); len = 2;
                } else if ((c & 0xF0) == 0xE0 && i + 2 < end &&
                           (html_buf[i + 1] & 0xC0) == 0x80 && (html_buf[i + 2] & 0xC0) == 0x80) {
                    cp = ((c & 0x0F) << 12) | ((html_buf[i + 1] & 0x3F) << 6) | (html_buf[i + 2] & 0x3F); len = 3;
                }
                out[o++] = cp > 0 ? (char)cp1251_byte((unsigned int)cp) : '?';
                i += len - 1;
            }
        } else if (c == ' ') out[o++] = ' ';
        i++;
    }
    out[o] = 0;
    return o;
}

static void append_css_bytes(const unsigned char *data, int len) {
    int start = 0;
    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) start = 3;
    for (int i = start; i < len && css_len < CSS_CAP - 2; i++) {
        unsigned char c = data[i];
        if (c == 0) c = ' ';
        css_text[css_len++] = (char)c;
    }
    if (css_len < CSS_CAP - 1) css_text[css_len++] = '\n';
    css_text[css_len] = 0;
}
static void append_css(int start, int end) {
    if (end > start) append_css_bytes(html_buf + start, end - start);
}

static void load_stylesheet(const char *href_in) {
    char abs[URL_CAP], next[URL_CAP], ctype[96], loc[URL_CAP], err[96];
    const char *base = doc_base[0] ? doc_base : current_url;
    int status = 0;
    if (!href_in || !href_in[0]) return;
    if (!resolve_url(base, href_in, abs, sizeof(abs))) return;
    for (int hop = 0; hop < 3; hop++) {
        int len = 0;
        if (!fetch_url(abs, img_buf, IMG_CAP, &len, ctype, sizeof(ctype), loc,
                       sizeof(loc), &status, NULL, 0, err, sizeof(err)))
            return;
        if ((status == 301 || status == 302 || status == 303 || status == 307 ||
             status == 308) && loc[0] && hop < 2) {
            if (!resolve_url(abs, loc, next, sizeof(next))) return;
            scopy(abs, sizeof(abs), next);
            continue;
        }
        if (status >= 200 && status < 300 && len > 0) append_css_bytes(img_buf, len);
        return;
    }
}

static void auto_close_stack(int *stack, int *sp, const char *name, const char *stop) {
    for (int k = *sp - 1; k >= 1; k--) {
        if (stop && node_name_is(stack[k], stop)) return;
        if (node_name_is(stack[k], name)) { *sp = k; return; }
    }
}

static int sheet_links;
static void parse_html(void) {
    int stack[64], sp = 0;
    int i = 0;
    node_count = 0;
    sheet_links = 0;
    root_node = new_node(-1, "#root", 0);
    stack[sp++] = root_node;
    while (i < html_len && node_count < MAX_NODES) {
        int j = i, end, tag_start, tag_len, closing = 0, s = 0, nl = 0;
        char name[16];
        if (html_buf[j] != '<') {
            int start = j;
            while (j < html_len && html_buf[j] != '<') j++;
            if (sp > 0) {
                int off = text_used;
                add_text_slice(start, j);
                {
                    int nn = new_node(stack[sp - 1], "", 1);
                    if (nn >= 0) { nodes[nn].text_off = off; nodes[nn].text_len = text_used - off; }
                }
            }
            i = j;
            continue;
        }
        if (j + 3 < html_len && html_buf[j + 1] == '!' && html_buf[j + 2] == '-' &&
            html_buf[j + 3] == '-') {
            j += 4;
            while (j + 2 < html_len &&
                   !(html_buf[j] == '-' && html_buf[j + 1] == '-' && html_buf[j + 2] == '>')) j++;
            i = j + 3;
            continue;
        }
        if (j + 1 < html_len && (html_buf[j + 1] == '!' || html_buf[j + 1] == '?')) {
            while (j < html_len && html_buf[j] != '>') j++;
            i = j + 1;
            continue;
        }
        j++;
        if (j < html_len && html_buf[j] == '/') { closing = 1; j++; }
        tag_start = j;
        while (j < html_len) {
            int q = 0;
            (void)q;
            break;
        }
        end = j;
        {
            int q = 0;
            while (j < html_len) {
                unsigned char d = html_buf[j];
                if (q) { if (d == q) q = 0; }
                else if (d == '"' || d == '\'') q = d;
                else if (d == '>') break;
                j++;
            }
        }
        end = j;
        tag_len = end - tag_start;
        s = tag_start;
        while (s + nl < end && nl < 15 && !is_space(html_buf[s + nl]) &&
               html_buf[s + nl] != '/' && html_buf[s + nl] != '>') {
            name[nl] = (char)lower_c(html_buf[s + nl]); nl++;
        }
        name[nl] = 0;
        i = (end < html_len) ? end + 1 : html_len;
        if (!name[0]) continue;
        if (closing) {
            for (int k = sp - 1; k >= 1; k--) {
                if (node_name_is(stack[k], name)) { sp = k; break; }
            }
            continue;
        }
        if (str_ieq(name, "script")) {
            i = find_close_tag(i, "script");
            continue;
        }
        if (str_ieq(name, "style")) {
            int cs = i;
            i = find_close_tag(i, "style");
            append_css(cs, i);
            continue;
        }
        if (str_ieq(name, "title")) {
            int cs = i;
            i = find_close_tag(i, "title");
            copy_plain_trimmed(cs, i, doc_title, sizeof(doc_title));
            continue;
        }
        if (str_ieq(name, "link")) {
            char rel[96], href[URL_CAP], media[48];
            const unsigned char *tag = html_buf + tag_start;
            if (attr_value(tag, tag_len, "rel", rel, sizeof(rel)) > 0 &&
                mem_find_ci((const unsigned char *)rel, slen(rel), "stylesheet") >= 0 &&
                mem_find_ci((const unsigned char *)rel, slen(rel), "alternate") < 0 &&
                attr_value(tag, tag_len, "href", href, sizeof(href)) > 0 && href[0]) {
                int skip = 0;
                if (attr_value(tag, tag_len, "media", media, sizeof(media)) > 0 &&
                    mem_find_ci((const unsigned char *)media, slen(media), "print") >= 0 &&
                    mem_find_ci((const unsigned char *)media, slen(media), "screen") < 0)
                    skip = 1;
                if (!skip && sheet_links < 16) { sheet_links++; load_stylesheet(href); }
            }
            continue;
        }
        if (str_ieq(name, "base")) {
            char href[URL_CAP];
            if (attr_value(html_buf + tag_start, tag_len, "href", href, sizeof(href)) > 0 && href[0]) {
                char abs[URL_CAP];
                if (resolve_url(current_url, href, abs, sizeof(abs)))
                    scopy(doc_base, sizeof(doc_base), abs);
            }
            continue;
        }
        if (str_ieq(name, "textarea")) {
            int cs = i;
            int ni;
            i = find_close_tag(i, "textarea");
            ni = new_node(sp > 0 ? stack[sp - 1] : root_node, name, 0);
            if (ni >= 0) {
                nodes[ni].tag_off = tag_start;
                nodes[ni].tag_len = tag_len;
                int off = text_used;
                add_text_slice(cs, i);
                {
                    int tn = new_node(ni, "", 1);
                    if (tn >= 0) { nodes[tn].text_off = off; nodes[tn].text_len = text_used - off; }
                }
            }
            continue;
        }
        {
            int ni;
            if (str_ieq(name, "p")) auto_close_stack(stack, &sp, "p", NULL);
            else if (str_ieq(name, "li")) auto_close_stack(stack, &sp, "li", "ul");
            else if (str_ieq(name, "tr")) auto_close_stack(stack, &sp, "tr", "table");
            else if (str_ieq(name, "td") || str_ieq(name, "th")) {
                for (int k = sp - 1; k >= 1; k--) {
                    if (node_name_is(stack[k], "tr") || node_name_is(stack[k], "table")) break;
                    if (node_name_is(stack[k], "td") || node_name_is(stack[k], "th")) { sp = k; break; }
                }
            } else if (str_ieq(name, "option")) auto_close_stack(stack, &sp, "option", "select");
            else if (str_ieq(name, "dt") || str_ieq(name, "dd")) {
                for (int k = sp - 1; k >= 1; k--) {
                    if (node_name_is(stack[k], "dl")) break;
                    if (node_name_is(stack[k], "dt") || node_name_is(stack[k], "dd")) { sp = k; break; }
                }
            }
            ni = new_node(sp > 0 ? stack[sp - 1] : root_node, name, 0);
            int self_close = 0;
            if (ni >= 0) {
                nodes[ni].tag_off = tag_start;
                nodes[ni].tag_len = tag_len;
            }
            if (tag_len > 0 && html_buf[tag_start + tag_len - 1] == '/') self_close = 1;
            if (str_ieq(name, "br") || str_ieq(name, "img") || str_ieq(name, "input") ||
                str_ieq(name, "hr") || str_ieq(name, "meta") || str_ieq(name, "link") ||
                str_ieq(name, "base") || str_ieq(name, "area") || str_ieq(name, "col") ||
                str_ieq(name, "param") || str_ieq(name, "wbr")) self_close = 1;
            if (ni >= 0 && !self_close && sp < 63) stack[sp++] = ni;
        }
    }
}

/* ─── CSS ──────────────────────────────────────────────────────────────── */
static int css_prop(const char *name) {
    if (str_ieq(name, "color")) return P_COLOR;
    if (str_ieq(name, "background") || str_ieq(name, "background-color")) return P_BG;
    if (str_ieq(name, "font-weight")) return P_BOLD;
    if (str_ieq(name, "font-style")) return P_ITALIC;
    if (str_ieq(name, "text-decoration") || str_ieq(name, "text-decoration-line")) return P_UNDERLINE;
    if (str_ieq(name, "text-align")) return P_ALIGN;
    if (str_ieq(name, "display")) return P_DISPLAY;
    if (str_ieq(name, "margin-top")) return P_MT;
    if (str_ieq(name, "margin-bottom")) return P_MB;
    if (str_ieq(name, "margin-left")) return P_ML;
    if (str_ieq(name, "margin-right")) return P_MR;
    if (str_ieq(name, "padding-top")) return P_PT;
    if (str_ieq(name, "padding-bottom")) return P_PB;
    if (str_ieq(name, "padding-left")) return P_PL;
    if (str_ieq(name, "padding-right")) return P_PR;
    if (str_ieq(name, "border") || str_ieq(name, "border-width")) return P_BW;
    if (str_ieq(name, "border-color")) return P_BC;
    if (str_ieq(name, "width")) return P_WIDTH;
    if (str_ieq(name, "height")) return P_HEIGHT;
    if (str_ieq(name, "font-size")) return P_SCALE;
    if (str_ieq(name, "white-space")) return P_PRE;
    if (str_ieq(name, "overflow") || str_ieq(name, "overflow-x") ||
        str_ieq(name, "overflow-y")) return P_OVERFLOW;
    return 0;
}
static int css_parse_len(const char *s) {
    int sign = 1, v10 = 0, any = 0, frac = 0;
    s = skip_spaces(s);
    if (*s == '-') { sign = -1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') { v10 = v10 * 10 + (*s - '0'); any = 1; s++; }
    v10 *= 10;
    if (*s == '.') {
        s++;
        if (*s >= '0' && *s <= '9') { frac = *s - '0'; s++; any = 1; }
        while (*s >= '0' && *s <= '9') s++;
        v10 += frac;
    }
    if (!any) return 0;
    while (*s && is_space((unsigned char)*s)) s++;
    if (*s == '%') return 0;
    if ((lower_c((unsigned char)s[0]) == 'r' && lower_c((unsigned char)s[1]) == 'e' &&
         lower_c((unsigned char)s[2]) == 'm') ||
        (lower_c((unsigned char)s[0]) == 'e' && lower_c((unsigned char)s[1]) == 'm'))
        return sign * ((v10 * 16 + 5) / 10);
    if ((lower_c((unsigned char)s[0]) == 'v' &&
         (lower_c((unsigned char)s[1]) == 'w' || lower_c((unsigned char)s[1]) == 'h')))
        return 0;
    if (s[0] == 'p' && s[1] == 't') return sign * ((v10 * 4 + 15) / 30);
    return sign * ((v10 + 5) / 10);
}
static void css_trim_val(const char *val, char *out, int cap) {
    int n = 0, l;
    val = skip_spaces(val);
    while (val[0] && n < cap - 1) out[n++] = *val++;
    out[n] = 0;
    l = n;
    while (l > 0 && is_space((unsigned char)out[l - 1])) out[--l] = 0;
    /* Отрезаем !important. */
    if (l >= 10) {
        int k = l - 10;
        if (out[k] == '!') {
            int ok = 1;
            static const char imp[] = "important";
            for (int q = 0; q < 9; q++)
                if (lower_c((unsigned char)out[k + 1 + q]) != imp[q]) { ok = 0; break; }
            if (ok) {
                while (k > 0 && is_space((unsigned char)out[k - 1])) k--;
                out[k] = 0;
            }
        }
    }
}
static void decl_set(struct Rule *r, int prop, int val, unsigned int color) {
    for (int k = 0; k < r->nd; k++)
        if (r->decl[k].prop == prop) {
            r->decl[k].val = val;
            r->decl[k].color = color;
            return;
        }
    if (r->nd < MAX_DECLS) {
        r->decl[r->nd].prop = (short)prop;
        r->decl[r->nd].val = val;
        r->decl[r->nd].color = color;
        r->nd++;
    }
}
static void border_shorthand(struct Rule *r, const char *val) {
    int len = slen(val), i = 0, width = 0, wset = 0, cset = 0;
    unsigned int col = 0;
    if (str_ieq(val, "none") || str_ieq(val, "hidden") || str_ieq(val, "0")) {
        decl_set(r, P_BW, 0, 0);
        return;
    }
    while (i < len) {
        int st, depth = 0;
        while (i < len && is_space((unsigned char)val[i])) i++;
        if (i >= len) break;
        st = i;
        while (i < len) {
            char ch = val[i];
            if (ch == '(') depth++;
            else if (ch == ')' && depth > 0) depth--;
            else if (is_space((unsigned char)ch) && depth == 0) break;
            i++;
        }
        {
            char tok[64];
            int tl = i - st;
            unsigned int c;
            if (tl >= (int)sizeof(tok)) tl = (int)sizeof(tok) - 1;
            for (int k = 0; k < tl; k++) tok[k] = val[st + k];
            tok[tl] = 0;
            if (str_ieq(tok, "thin")) { width = 1; wset = 1; }
            else if (str_ieq(tok, "medium")) { width = 2; wset = 1; }
            else if (str_ieq(tok, "thick")) { width = 3; wset = 1; }
            else if ((tok[0] >= '0' && tok[0] <= '9') || tok[0] == '.' || tok[0] == '-') {
                width = css_parse_len(tok);
                if (width < 0) width = 0;
                if (width > 8) width = 8;
                wset = 1;
            } else if (parse_color_in(tok, tl, &c)) { col = c; cset = 1; }
        }
    }
    if (wset) decl_set(r, P_BW, width, 0);
    if (cset) decl_set(r, P_BC, 1, col);
    else if (wset && width > 0) decl_set(r, P_BC, 1, 0x000000);
}

static void rule_add(struct Rule *r, const char *prop, const char *val_in) {
    char val[256];
    int p = css_prop(prop);
    if (!p) return;
    css_trim_val(val_in, val, sizeof(val));
    if (!val[0]) return;
    if (p == P_COLOR || p == P_BC) {
        unsigned int c;
        if (parse_color_ex(val, &c)) decl_set(r, p, 1, c);
    } else if (p == P_BG) {
        unsigned int c;
        if (str_ieq(val, "transparent") || str_ieq(val, "none")) decl_set(r, p, 1, TRANSPARENT);
        else if (parse_color_ex(val, &c)) decl_set(r, p, 1, c);
    } else if (p == P_OVERFLOW) {
        int v = mem_find_ci((const unsigned char *)val, slen(val), "hidden") >= 0 ||
                mem_find_ci((const unsigned char *)val, slen(val), "clip") >= 0;
        decl_set(r, p, v, 0);
    } else if (p == P_BOLD) {
        int v = 0;
        if (str_ieq(val, "bold") || str_ieq(val, "bolder")) v = 1;
        else if (str_ieq(val, "normal") || str_ieq(val, "lighter")) v = 0;
        else {
            int n = 0;
            if (parse_int_s(val, &n)) v = n >= 600 ? 1 : 0;
        }
        decl_set(r, p, v, 0);
    } else if (p == P_ITALIC) {
        decl_set(r, p, (str_ieq(val, "italic") || str_ieq(val, "oblique")) ? 1 : 0, 0);
    } else if (p == P_UNDERLINE) {
        int ul = str_ieq(val, "underline") || mem_find_ci((const unsigned char *)val, slen(val), "underline") >= 0;
        int st = mem_find_ci((const unsigned char *)val, slen(val), "line-through") >= 0;
        if (str_ieq(val, "none")) { decl_set(r, P_UNDERLINE, 0, 0); decl_set(r, P_STRIKE, 0, 0); }
        else { decl_set(r, P_UNDERLINE, ul, 0); if (st) decl_set(r, P_STRIKE, 1, 0); }
    } else if (p == P_ALIGN) {
        int v = 0;
        if (str_ieq(val, "center")) v = 1;
        else if (str_ieq(val, "right")) v = 2;
        decl_set(r, p, v, 0);
    } else if (p == P_DISPLAY) {
        int v = 0;
        if (str_ieq(val, "none")) v = 3;
        else if (str_ieq(val, "block") || str_ieq(val, "flex") || str_ieq(val, "grid") ||
                 str_ieq(val, "table") || str_ieq(val, "list-item")) v = 1;
        else if (str_ieq(val, "inline") || str_ieq(val, "inline-block")) v = 2;
        decl_set(r, p, v, 0);
    } else if (p == P_PRE) {
        decl_set(r, p, (str_ieq(val, "pre") || str_ieq(val, "pre-wrap") ||
                         str_ieq(val, "break-spaces")) ? 1 : 0, 0);
    } else if (p == P_SCALE) {
        int v = 1;
        if (str_ieq(val, "large") || str_ieq(val, "x-large") || str_ieq(val, "xx-large")) v = 2;
        else if (str_ieq(val, "small") || str_ieq(val, "smaller")) v = 1;
        else {
            int px = css_parse_len(val);
            if (px >= 22) v = 2;
        }
        decl_set(r, p, v, 0);
    } else if (p == P_BW) {
        int px = 0;
        if (str_ieq(val, "thin")) px = 1;
        else if (str_ieq(val, "medium")) px = 2;
        else if (str_ieq(val, "thick")) px = 3;
        else if (str_ieq(val, "none") || str_ieq(val, "hidden")) px = 0;
        else px = css_parse_len(val);
        if (px < 0) px = 0;
        if (px > 8) px = 8;
        decl_set(r, p, px, 0);
    } else {
        int v = css_parse_len(val);
        if (p == P_WIDTH || p == P_HEIGHT) {
            if (v < 0) v = 0;
        }
        decl_set(r, p, v, 0);
    }
}
static int is_border_side_prop(const char *key) {
    return str_ieq(key, "border") || str_ieq(key, "border-top") ||
           str_ieq(key, "border-right") || str_ieq(key, "border-bottom") ||
           str_ieq(key, "border-left");
}
static void parse_decl_list(const char *text, struct Rule *r) {
    char buf[4096];
    int n = 0;
    while (*text && n < (int)sizeof(buf) - 1) buf[n++] = *text++;
    buf[n] = 0;
    {
        char *p = buf;
        while (*p) {
            char *semi = p;
            char *colon;
            while (*semi && *semi != ';') {
                if (*semi == '"' || *semi == '\'') {
                    char q = *semi++;
                    while (*semi && *semi != q) {
                        if (*semi == '\\' && semi[1]) semi++;
                        semi++;
                    }
                    if (*semi) semi++;
                } else semi++;
            }
            {
                int had_semi = 0;
                if (*semi) { had_semi = 1; *semi = 0; }
            colon = p;
            while (*colon && *colon != ':') colon++;
            if (*colon == ':') {
                char *key = p;
                char val[256];
                *colon = 0;
                css_trim_val(colon + 1, val, sizeof(val));
                {
                    int l = slen(key);
                    while (l > 0 && is_space((unsigned char)key[l - 1])) key[--l] = 0;
                    while (*key && is_space((unsigned char)*key)) key++;
                }
                if (val[0] && (str_ieq(key, "margin") || str_ieq(key, "padding"))) {
                    int vals[4], nv = 0, i = 0, vl = slen(val);
                    while (i < vl && nv < 4) {
                        int st;
                        while (i < vl && is_space((unsigned char)val[i])) i++;
                        if (i >= vl) break;
                        st = i;
                        while (i < vl && !is_space((unsigned char)val[i])) i++;
                        {
                            char tok[32];
                            int tl = i - st;
                            if (tl >= (int)sizeof(tok)) tl = (int)sizeof(tok) - 1;
                            for (int k = 0; k < tl; k++) tok[k] = val[st + k];
                            tok[tl] = 0;
                            vals[nv++] = css_parse_len(tok);
                        }
                    }
                    if (nv > 0) {
                        int t = vals[0], ri = nv > 1 ? vals[1] : vals[0];
                        int b = nv > 2 ? vals[2] : vals[0], le = nv > 3 ? vals[3] : ri;
                        if (str_ieq(key, "margin")) {
                            decl_set(r, P_MT, t, 0);
                            decl_set(r, P_MR, ri, 0);
                            decl_set(r, P_MB, b, 0);
                            decl_set(r, P_ML, le, 0);
                        } else {
                            decl_set(r, P_PT, t, 0);
                            decl_set(r, P_PR, ri, 0);
                            decl_set(r, P_PB, b, 0);
                            decl_set(r, P_PL, le, 0);
                        }
                    }
                } else if (val[0] && is_border_side_prop(key)) {
                    border_shorthand(r, val);
                } else if (val[0] && str_ieq(key, "border-style")) {
                    if (str_ieq(val, "none") || str_ieq(val, "hidden"))
                        decl_set(r, P_BW, 0, 0);
                } else if (val[0]) {
                    rule_add(r, key, val);
                }
            }
            if (!had_semi) break;
            p = semi + 1;
            }
        }
    }
}

static int css_skip_block(int i, int end) {
    int depth = 0;
    while (i < end) {
        char c = css_text[i];
        if (c == '"' || c == '\'') {
            char q = c;
            i++;
            while (i < end && css_text[i] != q) {
                if (css_text[i] == '\\' && i + 1 < end) i++;
                i++;
            }
            if (i < end) i++;
            continue;
        }
        if (c == '{') depth++;
        else if (c == '}') {
            depth--;
            i++;
            if (depth <= 0) return i;
            continue;
        }
        i++;
    }
    return i;
}
static int css_media_matches(const char *q, int len) {
    char low[160];
    int n = 0, vw = 900;
    for (int i = 0; i < len && n < (int)sizeof(low) - 1; i++) {
        char c = q[i];
        if (is_space((unsigned char)c)) continue;
        low[n++] = (char)lower_c((unsigned char)c);
    }
    low[n] = 0;
    if (n == 0) return 1;
    if (mem_find_ci((const unsigned char *)low, n, "print") >= 0 &&
        mem_find_ci((const unsigned char *)low, n, "screen") < 0)
        return 0;
    if (mem_find_ci((const unsigned char *)low, n, "notall") >= 0 ||
        mem_find_ci((const unsigned char *)low, n, "notscreen") >= 0)
        return 0;
    {
        int p = mem_find_ci((const unsigned char *)low, n, "min-width");
        if (p >= 0) {
            int i = p + 9, v = 0, any = 0;
            while (i < n && low[i] != ':') i++;
            if (i < n) i++;
            while (i < n && (low[i] < '0' || low[i] > '9')) i++;
            while (i < n && low[i] >= '0' && low[i] <= '9') { v = v * 10 + (low[i] - '0'); any = 1; i++; }
            if (any && i < n && low[i] == 'p' && vw < v) return 0;
        }
        p = mem_find_ci((const unsigned char *)low, n, "max-width");
        if (p >= 0) {
            int i = p + 9, v = 0, any = 0;
            while (i < n && low[i] != ':') i++;
            if (i < n) i++;
            while (i < n && (low[i] < '0' || low[i] > '9')) i++;
            while (i < n && low[i] >= '0' && low[i] <= '9') { v = v * 10 + (low[i] - '0'); any = 1; i++; }
            if (any && i < n && low[i] == 'p' && vw > v) return 0;
        }
    }
    return 1;
}
static int css_spec_for(const char *sel, int len) {
    int spec = 1;
    for (int k = 0; k < len; k++) {
        if (sel[k] == '#') spec += 100;
        else if (sel[k] == '.') spec += 10;
        else if (sel[k] == '[') spec += 10;
    }
    return spec;
}
static unsigned int rule_key_hash(int kind, const char *s, int len) {
    unsigned int h = 2166136261u ^ (unsigned int)kind;
    for (int i = 0; i < len; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h & (unsigned int)(RULE_BUCKETS - 1);
}
static int css_ident_char(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c >= 0x80;
}
static void rule_compute_key(struct Rule *r) {
    int n = slen(r->sel), depth = 0, q = 0, last = 0, i, start, end;
    /* Находим самый правый составной селектор (после последнего комбинатора). */
    for (i = 0; i < n; i++) {
        char c = r->sel[i];
        if (q) { if (c == q) q = 0; continue; }
        if (c == '"' || c == '\'') { q = c; continue; }
        if (c == '(' || c == '[') { depth++; continue; }
        if ((c == ')' || c == ']') && depth > 0) { depth--; continue; }
        if (depth == 0 && (is_space((unsigned char)c) || c == '>' || c == '+' || c == '~'))
            last = i + 1;
    }
    start = last;
    while (start < n && is_space((unsigned char)r->sel[start])) start++;
    end = n;
    while (end > start && is_space((unsigned char)r->sel[end - 1])) end--;
    r->key_kind = 0;
    r->key_len = 0;
    r->key[0] = 0;
    if (start >= end) { r->bucket = rule_key_hash(0, "", 0); return; }
    {
        char tag[48], id[48], cls[48];
        int tlen = 0, ilen = 0, clen = 0;
        i = start;
        if (i < end && (r->sel[i] == '*' || r->sel[i] == '#' || r->sel[i] == '.' ||
                        r->sel[i] == '[' || r->sel[i] == ':')) {
            if (r->sel[i] == '*') i++;
        } else if (i < end && css_ident_char((unsigned char)r->sel[i])) {
            int ts = i;
            while (i < end && css_ident_char((unsigned char)r->sel[i])) i++;
            tlen = i - ts;
            if (tlen > 47) tlen = 47;
            for (int k = 0; k < tlen; k++)
                tag[k] = (char)lower_c((unsigned char)r->sel[ts + k]);
        }
        while (i < end) {
            char c = r->sel[i];
            if (c == '[') {
                i++;
                while (i < end && r->sel[i] != ']') {
                    if (r->sel[i] == '"' || r->sel[i] == '\'') {
                        char qq = r->sel[i++];
                        while (i < end && r->sel[i] != qq) {
                            if (r->sel[i] == '\\' && i + 1 < end) i++;
                            i++;
                        }
                        if (i < end) i++;
                    } else i++;
                }
                if (i < end) i++;
            } else if (c == '(') {
                int d = 1;
                i++;
                while (i < end && d > 0) {
                    if (r->sel[i] == '(') d++;
                    else if (r->sel[i] == ')') d--;
                    i++;
                }
            } else if (c == ':' && i + 1 < end && r->sel[i + 1] == ':') {
                i += 2;
                while (i < end && css_ident_char((unsigned char)r->sel[i])) i++;
            } else if (c == ':') {
                i++;
                while (i < end && css_ident_char((unsigned char)r->sel[i])) i++;
                if (i < end && r->sel[i] == '(') {
                    int d = 1;
                    i++;
                    while (i < end && d > 0) {
                        if (r->sel[i] == '(') d++;
                        else if (r->sel[i] == ')') d--;
                        i++;
                    }
                }
            } else if (c == '.' || c == '#') {
                int ts = ++i;
                while (i < end && css_ident_char((unsigned char)r->sel[i]) &&
                       r->sel[i] != '.' && r->sel[i] != '#') i++;
                if (c == '#' && !ilen) {
                    ilen = i - ts; if (ilen > 47) ilen = 47;
                    for (int k = 0; k < ilen; k++) id[k] = r->sel[ts + k];
                } else if (c == '.' && !clen) {
                    clen = i - ts; if (clen > 47) clen = 47;
                    for (int k = 0; k < clen; k++) cls[k] = r->sel[ts + k];
                }
            } else i++;
        }
        if (ilen > 0) {
            r->key_kind = 3; r->key_len = ilen;
            for (int k = 0; k < ilen; k++) r->key[k] = id[k];
            r->key[ilen] = 0;
        } else if (clen > 0) {
            r->key_kind = 2; r->key_len = clen;
            for (int k = 0; k < clen; k++) r->key[k] = cls[k];
            r->key[clen] = 0;
        } else if (tlen > 0) {
            r->key_kind = 1; r->key_len = tlen;
            for (int k = 0; k < tlen; k++) r->key[k] = tag[k];
            r->key[tlen] = 0;
        } else {
            r->key_kind = 0; r->key_len = 0; r->key[0] = 0;
        }
        r->bucket = (int)rule_key_hash(r->key_kind, r->key, r->key_len);
    }
}
static unsigned long long sel_key_bit(int kind, const char *s, int len) {
    unsigned int h = 2166136261u ^ (unsigned int)(kind * 131u);
    for (int i = 0; i < len; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return 1ULL << (h & 63u);
}
static unsigned long long sel_part_bits(const char *s, int len) {
    unsigned long long bits = 0;
    int i = 0;
    if (i < len && (s[i] == '-' || s[i] == '_' || (s[i] >= 'a' && s[i] <= 'z') ||
                    (s[i] >= 'A' && s[i] <= 'Z'))) {
        int st = i;
        char tag[48]; int tl;
        while (i < len && (s[i] == '-' || s[i] == '_' || (s[i] >= 'a' && s[i] <= 'z') ||
                           (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9'))) i++;
        tl = i - st; if (tl > 47) tl = 47;
        for (int k = 0; k < tl; k++) tag[k] = (char)lower_c((unsigned char)s[st + k]);
        bits |= sel_key_bit(1, tag, tl);
    } else if (i < len && s[i] == '*') i++;
    while (i < len) {
        char c = s[i];
        if (c == '.' || c == '#') {
            int st = ++i;
            while (i < len && s[i] != '.' && s[i] != '#' && s[i] != '[' &&
                   s[i] != ':' && s[i] != '*' &&
                   !is_space((unsigned char)s[i]) && s[i] != '>' && s[i] != '+' && s[i] != '~') i++;
            if (i > st) bits |= sel_key_bit(c == '#' ? 3 : 2, s + st, i - st);
        } else if (c == '[') {
            i++;
            while (i < len && s[i] != ']') {
                if (s[i] == '"' || s[i] == '\'') {
                    char q = s[i++];
                    while (i < len && s[i] != q) {
                        if (s[i] == '\\' && i + 1 < len) i++;
                        i++;
                    }
                    if (i < len) i++;
                } else i++;
            }
            if (i < len) i++;
        } else if (c == '(') {
            int d = 1; i++;
            while (i < len && d > 0) {
                if (s[i] == '(') d++;
                else if (s[i] == ')') d--;
                i++;
            }
        } else if (c == ':') {
            i++;
            if (i < len && s[i] == ':') i++;
            while (i < len && (s[i] == '-' || s[i] == '_' || (s[i] >= 'a' && s[i] <= 'z') ||
                               (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9'))) i++;
            if (i < len && s[i] == '(') {
                int d = 1; i++;
                while (i < len && d > 0) {
                    if (s[i] == '(') d++;
                    else if (s[i] == ')') d--;
                    i++;
                }
            }
        } else i++;
    }
    return bits;
}
static unsigned long long node_own_bits(int ni) {
    unsigned long long bits = 0;
    if (ni < 0 || ni >= node_count || nodes[ni].is_text) return 0;
    if (nodes[ni].name[0] && nodes[ni].name[0] != '#')
        bits |= sel_key_bit(1, nodes[ni].name, slen(nodes[ni].name));
    if (nodes[ni].id_len > 0)
        bits |= sel_key_bit(3, aux_pool + nodes[ni].id_off, nodes[ni].id_len);
    if (nodes[ni].cls_len > 0) {
        const char *q = aux_pool + nodes[ni].cls_off;
        int n = nodes[ni].cls_len, i = 0;
        while (i < n) {
            while (i < n && is_space((unsigned char)q[i])) i++;
            if (i >= n) break;
            int st = i;
            while (i < n && !is_space((unsigned char)q[i])) i++;
            bits |= sel_key_bit(2, q + st, i - st);
        }
    }
    return bits;
}
static void rule_compute_chain(struct Rule *r) {
    int n = slen(r->sel), i = 0, np = 0;
    r->part_count = 0;
    r->bloom_ok = 0;
    r->need_bits = 0;
    for (int k = 0; k < 12; k++) r->part_comb[k] = 0;
    while (i < n && np < 12) {
        int cs, ce;
        while (i < n && is_space((unsigned char)r->sel[i])) i++;
        if (i >= n) break;
        cs = i;
        /* Ищем конец текущей части с учётом скобок и кавычек. */
        while (i < n) {
            char c = r->sel[i];
            if (c == '[') {
                i++;
                while (i < n && r->sel[i] != ']') {
                    if (r->sel[i] == '"' || r->sel[i] == '\'') {
                        char q = r->sel[i++];
                        while (i < n && r->sel[i] != q) {
                            if (r->sel[i] == '\\' && i + 1 < n) i++;
                            i++;
                        }
                        if (i < n) i++;
                    } else i++;
                }
                if (i < n) i++;
            } else if (c == '(') {
                int d = 1;
                i++;
                while (i < n && d > 0) {
                    if (r->sel[i] == '(') d++;
                    else if (r->sel[i] == ')') d--;
                    i++;
                }
            } else if (is_space((unsigned char)c) || c == '>' || c == '+' || c == '~') {
                break;
            } else i++;
        }
        ce = i;
        if (ce <= cs) { i++; continue; }
        np++;
        if (i < n) {
            int rel = 0, j = i;
            while (j < n && is_space((unsigned char)r->sel[j])) j++;
            if (j < n && (r->sel[j] == '>' || r->sel[j] == '+' || r->sel[j] == '~')) {
                rel = r->sel[j];
                j++;
                while (j < n && is_space((unsigned char)r->sel[j])) j++;
            }
            i = j;
            /* Сохраняем связь для следующей части. */
            if (np < 12) r->part_comb[np] = (unsigned char)(rel ? rel : ' ');
        }
    }
    r->part_count = (unsigned char)np;
    if (np > 0) {
        /* Повторно разбираем, чтобы заполнить смещения (они соответствуют
         * частям, найденным выше, с учётом комбинаторов). */
        int k = 0, j = 0;
        while (j < n && k < np) {
            while (j < n && is_space((unsigned char)r->sel[j])) j++;
            if (j < n && (r->sel[j] == '>' || r->sel[j] == '+' || r->sel[j] == '~')) {
                j++;
                while (j < n && is_space((unsigned char)r->sel[j])) j++;
            }
            int st = j;
            while (j < n) {
                char c = r->sel[j];
                if (c == '[') {
                    j++;
                    while (j < n && r->sel[j] != ']') {
                        if (r->sel[j] == '"' || r->sel[j] == '\'') {
                            char q = r->sel[j++];
                            while (j < n && r->sel[j] != q) {
                                if (r->sel[j] == '\\' && j + 1 < n) j++;
                                j++;
                            }
                            if (j < n) j++;
                        } else j++;
                    }
                    if (j < n) j++;
                } else if (c == '(') {
                    int d = 1;
                    j++;
                    while (j < n && d > 0) {
                        if (r->sel[j] == '(') d++;
                        else if (r->sel[j] == ')') d--;
                        j++;
                    }
                } else if (is_space((unsigned char)c) || c == '>' || c == '+' || c == '~') {
                    break;
                } else j++;
            }
            r->part_off[k] = (short)st;
            r->part_len[k] = (short)(j - st);
            k++;
        }
        if (k != np) { r->part_count = 0; return; }
    }
    if (np > 1) {
        unsigned long long bits = 0;
        int ok = 1;
        for (int k = 0; k < np - 1; k++) {
            bits |= sel_part_bits(r->sel + r->part_off[k], r->part_len[k]);
            if (r->part_comb[k + 1] == '+' || r->part_comb[k + 1] == '~') ok = 0;
        }
        r->bloom_ok = (unsigned char)ok;
        r->need_bits = bits;
    }
}
static int pseudo_supported(const char *name) {
    return str_ieq(name, "not") || str_ieq(name, "is") || str_ieq(name, "where") ||
           str_ieq(name, "matches") || str_ieq(name, "first-child") ||
           str_ieq(name, "last-child") || str_ieq(name, "only-child") ||
           str_ieq(name, "first-of-type") || str_ieq(name, "last-of-type") ||
           str_ieq(name, "nth-child") || str_ieq(name, "nth-of-type") ||
           str_ieq(name, "root") || str_ieq(name, "link") || str_ieq(name, "any-link") ||
           str_ieq(name, "empty");
}
static int selector_supported(const char *sel, int len) {
    int i = 0;
    while (i < len) {
        char c = sel[i];
        if (c == '"' || c == '\'') {
            char q = c;
            i++;
            while (i < len && sel[i] != q) {
                if (sel[i] == '\\' && i + 1 < len) i++;
                i++;
            }
            i++;
        } else if (c == '[') {
            i++;
            while (i < len && sel[i] != ']') {
                if (sel[i] == '"' || sel[i] == '\'') {
                    char q = sel[i++];
                    while (i < len && sel[i] != q) {
                        if (sel[i] == '\\' && i + 1 < len) i++;
                        i++;
                    }
                }
                i++;
            }
            if (i < len) i++;
        } else if (c == ':') {
            int st, nlen;
            char name[32];
            if (i + 1 < len && sel[i + 1] == ':') return 0;
            i++;
            st = i;
            while (i < len && ((sel[i] >= 'a' && sel[i] <= 'z') ||
                               (sel[i] >= 'A' && sel[i] <= 'Z') ||
                               (sel[i] >= '0' && sel[i] <= '9') || sel[i] == '-' ||
                               sel[i] == '_')) i++;
            nlen = i - st;
            if (nlen <= 0 || nlen >= (int)sizeof(name)) return 0;
            for (int k = 0; k < nlen; k++) name[k] = (char)lower_c((unsigned char)sel[st + k]);
            name[nlen] = 0;
            if (!pseudo_supported(name)) return 0;
        } else i++;
    }
    return 1;
}
static void css_add_rule(const char *sel, int sl, const struct Rule *tmpl) {
    struct Rule *r;
    if (sl <= 0 || rule_count >= MAX_RULES) return;
    if (sl >= (int)sizeof(rules[0].sel)) sl = (int)sizeof(rules[0].sel) - 1;
    r = &rules[rule_count];
    for (int k = 0; k < sl; k++) r->sel[k] = sel[k];
    while (sl > 0 && is_space((unsigned char)r->sel[sl - 1])) sl--;
    r->sel[sl] = 0;
    if (sl <= 0) return;
    if (!selector_supported(r->sel, sl)) return;
    r->spec = css_spec_for(r->sel, sl);
    r->nd = tmpl->nd;
    for (int k = 0; k < tmpl->nd; k++) r->decl[k] = tmpl->decl[k];
    rule_compute_key(r);
    rule_compute_chain(r);
    rule_next[rule_count] = (short)rule_bucket_head[r->bucket];
    rule_bucket_head[r->bucket] = rule_count;
    rule_count++;
}
static void css_add_selector_list(int sstart, int send, const struct Rule *tmpl) {
    int cs = sstart, depth = 0;
    for (int i = sstart; i <= send; i++) {
        char c = (i < send) ? css_text[i] : ',';
        if (i < send) {
            if (c == '"' || c == '\'') {
                char q = c;
                i++;
                while (i < send && css_text[i] != q) {
                    if (css_text[i] == '\\' && i + 1 < send) i++;
                    i++;
                }
                continue;
            }
            if (c == '(' || c == '[') depth++;
            else if ((c == ')' || c == ']') && depth > 0) depth--;
            if (c != ',' || depth > 0) continue;
        }
        {
            int a = cs, b = i;
            while (a < b && is_space((unsigned char)css_text[a])) a++;
            while (b > a && is_space((unsigned char)css_text[b - 1])) b--;
            if (b > a) css_add_rule(css_text + a, b - a, tmpl);
        }
        cs = i + 1;
    }
}
static void parse_css_range(int start, int end);
static void parse_css_rule_body(int bstart, int bend, int sstart, int send) {
    struct Rule tmpl;
    char body[4096];
    int bl = bend - bstart;
    if (send <= sstart) return;
    if (bl >= (int)sizeof(body)) bl = (int)sizeof(body) - 1;
    for (int k = 0; k < bl; k++) body[k] = css_text[bstart + k];
    body[bl] = 0;
    tmpl.nd = 0;
    tmpl.spec = 0;
    tmpl.sel[0] = 0;
    parse_decl_list(body, &tmpl);
    if (tmpl.nd <= 0) return;
    css_add_selector_list(sstart, send, &tmpl);
}
static void parse_css_range(int start, int end) {
    int i = start;
    while (i < end && rule_count < MAX_RULES) {
        int sstart, send, bstart, bend;
        while (i < end && (is_space((unsigned char)css_text[i]) || css_text[i] == ';')) i++;
        if (i >= end) break;
        if (css_text[i] == '@') {
            int ns = i + 1, ne = ns;
            char atname[24];
            int anl;
            while (ne < end && ((css_text[ne] >= 'a' && css_text[ne] <= 'z') ||
                                (css_text[ne] >= 'A' && css_text[ne] <= 'Z') ||
                                css_text[ne] == '-' || css_text[ne] == '_')) ne++;
            anl = ne - ns;
            if (anl >= (int)sizeof(atname)) anl = (int)sizeof(atname) - 1;
            for (int k = 0; k < anl; k++) atname[k] = (char)lower_c((unsigned char)css_text[ns + k]);
            atname[anl] = 0;
            {
                int j = ne;
                while (j < end && css_text[j] != '{' && css_text[j] != ';') {
                    if (css_text[j] == '"' || css_text[j] == '\'') {
                        char q = css_text[j++];
                        while (j < end && css_text[j] != q) {
                            if (css_text[j] == '\\' && j + 1 < end) j++;
                            j++;
                        }
                        if (j < end) j++;
                    } else j++;
                }
                if (j >= end) break;
                if (css_text[j] == ';') { i = j + 1; continue; }
                bend = css_skip_block(j, end);
                if (str_ieq(atname, "media")) {
                    if (css_media_matches(css_text + ne, j - ne))
                        parse_css_range(j + 1, bend > j + 1 ? bend - 1 : j + 1);
                } else if (str_ieq(atname, "supports") || str_ieq(atname, "layer") ||
                           str_ieq(atname, "container")) {
                    int cond_s = ne;
                    while (cond_s < j && is_space((unsigned char)css_text[cond_s])) cond_s++;
                    if (!str_ieq(atname, "supports") ||
                        !(css_text[cond_s] == 'n' && css_text[cond_s + 1] == 'o' &&
                          css_text[cond_s + 2] == 't' && is_space((unsigned char)css_text[cond_s + 3]))) {
                        if (str_ieq(atname, "layer") || !(cond_s + 4 < j &&
                            (css_text[cond_s] == 'n' && css_text[cond_s + 1] == 'o' &&
                             css_text[cond_s + 2] == 't')))
                            parse_css_range(j + 1, bend > j + 1 ? bend - 1 : j + 1);
                    }
                }
                i = bend;
            }
            continue;
        }
        sstart = i;
        while (i < end && css_text[i] != '{') {
            if (css_text[i] == '"' || css_text[i] == '\'') {
                char q = css_text[i++];
                while (i < end && css_text[i] != q) {
                    if (css_text[i] == '\\' && i + 1 < end) i++;
                    i++;
                }
                if (i < end) i++;
            } else i++;
        }
        if (i >= end) break;
        send = i;
        while (send > sstart && is_space((unsigned char)css_text[send - 1])) send--;
        i++;
        bstart = i;
        while (i < end) {
            char c = css_text[i];
            if (c == '"' || c == '\'') {
                char q = c;
                i++;
                while (i < end && css_text[i] != q) {
                    if (css_text[i] == '\\' && i + 1 < end) i++;
                    i++;
                }
                if (i < end) i++;
                continue;
            }
            if (c == '{') { i = css_skip_block(i, end); continue; }
            if (c == '}') break;
            i++;
        }
        bend = i;
        if (i < end) i++;
        parse_css_rule_body(bstart, bend, sstart, send);
    }
}
static void parse_css_rules(void) {
    int w = 0;
    /* Убираем комментарии. */
    for (int r = 0; r < css_len; ) {
        if (css_text[r] == '/' && r + 1 < css_len && css_text[r + 1] == '*') {
            r += 2;
            while (r + 1 < css_len && !(css_text[r] == '*' && css_text[r + 1] == '/')) r++;
            if (r + 1 < css_len) r += 2;
            css_text[w++] = ' ';
        } else css_text[w++] = css_text[r++];
    }
    css_len = w;
    css_text[css_len] = 0;
    parse_css_range(0, css_len);
}

static struct Style style_default(void) {
    struct Style s;
    for (unsigned k = 0; k < sizeof(s); k++) ((unsigned char *)&s)[k] = 0;
    s.fg = 0x000000;
    s.bg = TRANSPARENT;
    s.border_color = 0x000000;
    s.scale = 1;
    s.width = -1;
    s.height = -1;
    return s;
}
static int class_has(int ni, const char *cls, int clen) {
    const char *buf;
    int n, i = 0;
    if (ni < 0 || ni >= node_count) return 0;
    n = nodes[ni].cls_len;
    if (n <= 0) return 0;
    buf = aux_pool + nodes[ni].cls_off;
    while (i < n) {
        int s;
        while (i < n && is_space((unsigned char)buf[i])) i++;
        s = i;
        while (i < n && !is_space((unsigned char)buf[i])) i++;
        if (i - s == clen) {
            int ok = 1;
            for (int k = 0; k < clen; k++)
                if (buf[s + k] != cls[k]) { ok = 0; break; }
            if (ok) return 1;
        }
    }
    return 0;
}
static int attr_match(int ni, const char *sel, int len, int *used) {
    /* sel указывает на '['; разбирает [name], [name=val], [name^=val]... */
    char name[48], val[192];
    char op = 0;
    int i = 1, nl = 0, vl = 0;
    if (i < len && sel[i] == ']') return 0;
    while (i < len && is_space((unsigned char)sel[i])) i++;
    while (i < len && (sel[i] == '-' || sel[i] == '_' || sel[i] == ':' ||
                       (sel[i] >= 'a' && sel[i] <= 'z') ||
                       (sel[i] >= 'A' && sel[i] <= 'Z') ||
                       (sel[i] >= '0' && sel[i] <= '9'))) {
        if (nl < (int)sizeof(name) - 1) name[nl++] = (char)lower_c((unsigned char)sel[i]);
        i++;
    }
    name[nl] = 0;
    while (i < len && is_space((unsigned char)sel[i])) i++;
    if (i < len && sel[i] != ']') {
        if (sel[i] == '~' || sel[i] == '^' || sel[i] == '$' || sel[i] == '*' || sel[i] == '|') {
            op = sel[i++];
            if (i < len && sel[i] == '=') i++;
            else return 0;
        } else if (sel[i] == '=') { op = '='; i++; }
        else return 0;
        while (i < len && is_space((unsigned char)sel[i])) i++;
        if (i < len && (sel[i] == '"' || sel[i] == '\'')) {
            char q = sel[i++];
            while (i < len && sel[i] != q) {
                if (sel[i] == '\\' && i + 1 < len) i++;
                if (vl < (int)sizeof(val) - 1) val[vl++] = sel[i];
                i++;
            }
            if (i < len) i++;
        } else {
            while (i < len && sel[i] != ']' && !is_space((unsigned char)sel[i])) {
                if (vl < (int)sizeof(val) - 1) val[vl++] = sel[i];
                i++;
            }
        }
        while (i < len && is_space((unsigned char)sel[i])) i++;
    }
    if (i >= len || sel[i] != ']') return 0;
    *used = i + 1;
    val[vl] = 0;
    if (nl == 0) return 0;
    {
        char got[256];
        int gn;
        if (op == 0) return node_attr_present(ni, name);
        gn = node_attr(ni, name, got, sizeof(got));
        if (gn <= 0) return 0;
        if (op == '=') return slen(got) == vl && mem_cmp_ci_n(got, val, vl);
        if (op == '~') {
            int s = 0;
            while (s < gn) {
                int e;
                while (s < gn && is_space((unsigned char)got[s])) s++;
                e = s;
                while (e < gn && !is_space((unsigned char)got[e])) e++;
                if (e - s == vl && mem_cmp_ci_n(got + s, val, vl)) return 1;
                s = e;
            }
            return 0;
        }
        if (op == '^') return gn >= vl && mem_cmp_ci_n(got, val, vl);
        if (op == '$') return gn >= vl && mem_cmp_ci_n(got + gn - vl, val, vl);
        if (op == '*') {
            if (vl == 0) return 1;
            return mem_find_ci((const unsigned char *)got, gn, val) >= 0;
        }
        if (op == '|') return (gn == vl || (gn > vl && got[vl] == '-')) && mem_cmp_ci_n(got, val, vl);
    }
    return 0;
}
static int selector_matches(int ni, const char *sel);
static int simple_sel_match(int ni, const char *sel, int len);
static int next_element(int ni) {
    int p = nodes[ni].parent;
    if (p < 0) return -1;
    for (int c = nodes[ni].next; c >= 0; c = nodes[c].next)
        if (!nodes[c].is_text) return c;
    return -1;
}
static int child_index(int ni, int of_type, int *total) {
    int p = nodes[ni].parent, idx = 0, tot = 0;
    if (p < 0) { if (total) *total = 0; return 1; }
    for (int c = nodes[p].first; c >= 0; c = nodes[c].next) {
        if (nodes[c].is_text) continue;
        if (of_type && !str_ieq(nodes[c].name, nodes[ni].name)) continue;
        tot++;
        if (c == ni) idx = tot;
    }
    if (total) *total = tot;
    return idx;
}
static int nth_match_value(const char *s, int idx) {
    int sign = 1, a = 0, b = 0, i = 0, has_n = 0, any = 0, nb = 0;
    int len = slen(s);
    while (i < len && is_space((unsigned char)s[i])) i++;
    while (len > i && is_space((unsigned char)s[len - 1])) len--;
    {
        char buf[48];
        int n = len - i, k;
        if (n <= 0) return 0;
        if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
        for (k = 0; k < n; k++) buf[k] = (char)lower_c((unsigned char)s[i + k]);
        buf[n] = 0;
        if (str_ieq(buf, "odd")) return idx % 2 == 1;
        if (str_ieq(buf, "even")) return idx % 2 == 0;
        i = 0; len = n;
    }
    {
        char buf[48];
        int n = 0;
        for (int k = 0; k < len && n < (int)sizeof(buf) - 1; k++) buf[n++] = (char)lower_c((unsigned char)s[i + k]);
        buf[n] = 0;
        i = 0;
        if (buf[i] == '-') { sign = -1; i++; }
        else if (buf[i] == '+') i++;
        while (buf[i] >= '0' && buf[i] <= '9') { a = a * 10 + (buf[i] - '0'); any = 1; i++; }
        if (!any && buf[i] != 'n') return 0;
        if (buf[i] == 'n') {
            has_n = 1;
            if (!any) a = 1;
            a *= sign;
            i++;
            if (buf[i] == '+' || buf[i] == '-') {
                int bs = buf[i] == '-' ? -1 : 1;
                i++;
                nb = 0;
                while (buf[i] >= '0' && buf[i] <= '9') { nb = nb * 10 + (buf[i] - '0'); i++; }
                b = bs * nb;
            }
        } else {
            b = sign * a;
            a = 0;
        }
        if (!has_n) return idx == b;
        if (a == 0) return idx == b;
        {
            int diff = idx - b;
            if (diff == 0) return 1;
            return (diff % a == 0) && (diff / a >= 0);
        }
    }
}
static int arg_selector_simple(const char *s, int len) {
    int depth = 0;
    for (int i = 0; i < len; i++) {
        char c = s[i];
        if (c == '[' || c == '(') depth++;
        else if ((c == ']' || c == ')') && depth > 0) depth--;
        else if (depth == 0) {
            if (c == ',') return 0;
            if (is_space((unsigned char)c) || c == '>' || c == '+' || c == '~') return 0;
        }
    }
    return 1;
}
static int arg_simple_list_match(int ni, const char *s, int len) {
    if (arg_selector_simple(s, len)) return simple_sel_match(ni, s, len);
    {
        char buf[192];
        int n = len;
        if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
        for (int k = 0; k < n; k++) buf[k] = s[k];
        buf[n] = 0;
        return selector_matches(ni, buf);
    }
}
static int pseudo_arg_match(int ni, const char *arg, int len, int mode) {
    char buf[192];
    int a = 0, b = len;
    while (a < b && is_space((unsigned char)arg[a])) a++;
    while (b > a && is_space((unsigned char)arg[b - 1])) b--;
    if (b - a >= (int)sizeof(buf)) b = a + (int)sizeof(buf) - 1;
    if (mode == 1) {
        int depth = 0, cs = a, any = 0;
        for (int i = a; i <= b; i++) {
            char c = (i < b) ? arg[i] : ',';
            if (i < b) {
                if (c == '"' || c == '\'') {
                    char q = c;
                    i++;
                    while (i < b && arg[i] != q) {
                        if (arg[i] == '\\' && i + 1 < b) i++;
                        i++;
                    }
                    continue;
                }
                if (c == '[' || c == '(') depth++;
                else if ((c == ']' || c == ')') && depth > 0) depth--;
                if (c != ',' || depth > 0) continue;
            }
            {
                int s = cs, e = i;
                while (s < e && is_space((unsigned char)arg[s])) s++;
                while (e > s && is_space((unsigned char)arg[e - 1])) e--;
                if (e > s && arg_simple_list_match(ni, arg + s, e - s)) return 1;
                any = 1;
            }
            cs = i + 1;
        }
        (void)any;
        return 0;
    }
    for (int k = a; k < b; k++) buf[k - a] = arg[k];
    buf[b - a] = 0;
    if (mode == 2) {
        int idx = child_index(ni, 0, NULL);
        return nth_match_value(buf, idx);
    }
    if (mode == 3) {
        int idx = child_index(ni, 1, NULL);
        return nth_match_value(buf, idx);
    }
    return 0;
}
static int simple_sel_match(int ni, const char *sel, int len) {
    int i = 0;
    if (ni < 0 || ni >= node_count || nodes[ni].is_text) return 0;
    if (i < len && sel[i] == '*') i++;
    else if (i < len && (sel[i] == '-' || sel[i] == '_' ||
                         (sel[i] >= 'a' && sel[i] <= 'z') ||
                         (sel[i] >= 'A' && sel[i] <= 'Z'))) {
        int st = i;
        while (i < len && (sel[i] == '-' || sel[i] == '_' ||
                           (sel[i] >= 'a' && sel[i] <= 'z') ||
                           (sel[i] >= 'A' && sel[i] <= 'Z') ||
                           (sel[i] >= '0' && sel[i] <= '9'))) i++;
        if (slen(nodes[ni].name) != i - st) return 0;
        for (int k = 0; k < i - st; k++)
            if (nodes[ni].name[k] != lower_c((unsigned char)sel[st + k])) return 0;
    }
    while (i < len) {
        char c = sel[i];
        if (c == '.') {
            int s = ++i;
            while (i < len && sel[i] != '.' && sel[i] != '#' && sel[i] != '[' &&
                   sel[i] != ':' && sel[i] != '*') i++;
            if (!class_has(ni, sel + s, i - s)) return 0;
        } else if (c == '#') {
            int s = ++i;
            const char *id;
            while (i < len && sel[i] != '.' && sel[i] != '#' && sel[i] != '[' &&
                   sel[i] != ':' && sel[i] != '*') i++;
            if (nodes[ni].id_len != i - s) return 0;
            id = aux_pool + nodes[ni].id_off;
            for (int k = 0; k < i - s; k++) if (id[k] != sel[s + k]) return 0;
        } else if (c == '[') {
            int used = 0;
            if (!attr_match(ni, sel + i, len - i, &used)) return 0;
            i += used;
        } else if (c == ':') {
            int ns, nlen, arg_s = -1, arg_e = -1;
            char pname[32];
            if (i + 1 < len && sel[i + 1] == ':') return 0;
            i++;
            ns = i;
            while (i < len && ((sel[i] >= 'a' && sel[i] <= 'z') ||
                               (sel[i] >= 'A' && sel[i] <= 'Z') ||
                               (sel[i] >= '0' && sel[i] <= '9') || sel[i] == '-')) i++;
            nlen = i - ns;
            if (nlen <= 0 || nlen >= (int)sizeof(pname)) return 0;
            for (int k = 0; k < nlen; k++) pname[k] = (char)lower_c((unsigned char)sel[ns + k]);
            pname[nlen] = 0;
            if (i < len && sel[i] == '(') {
                int dep = 1;
                i++;
                arg_s = i;
                while (i < len && dep > 0) {
                    if (sel[i] == '(') dep++;
                    else if (sel[i] == ')') { dep--; if (dep == 0) break; }
                    else if (sel[i] == '"' || sel[i] == '\'') {
                        char q = sel[i++];
                        while (i < len && sel[i] != q) {
                            if (sel[i] == '\\' && i + 1 < len) i++;
                            i++;
                        }
                    }
                    i++;
                }
                arg_e = i;
                if (i < len && sel[i] == ')') i++;
            }
            if (str_ieq(pname, "not")) {
                if (arg_s < 0 || pseudo_arg_match(ni, sel + arg_s, arg_e - arg_s, 1)) return 0;
            } else if (str_ieq(pname, "is") || str_ieq(pname, "where") || str_ieq(pname, "matches")) {
                if (arg_s < 0 || !pseudo_arg_match(ni, sel + arg_s, arg_e - arg_s, 1)) return 0;
            } else if (str_ieq(pname, "first-child")) {
                if (child_index(ni, 0, NULL) != 1) return 0;
            } else if (str_ieq(pname, "last-child")) {
                int tot = 0, idx = child_index(ni, 0, &tot);
                if (idx != tot) return 0;
            } else if (str_ieq(pname, "only-child")) {
                int tot = 0, idx = child_index(ni, 0, &tot);
                if (idx != tot || tot != 1) return 0;
            } else if (str_ieq(pname, "first-of-type")) {
                if (child_index(ni, 1, NULL) != 1) return 0;
            } else if (str_ieq(pname, "last-of-type")) {
                int tot = 0, idx = child_index(ni, 1, &tot);
                if (idx != tot) return 0;
            } else if (str_ieq(pname, "nth-child")) {
                if (arg_s < 0 || !pseudo_arg_match(ni, sel + arg_s, arg_e - arg_s, 2)) return 0;
            } else if (str_ieq(pname, "nth-of-type")) {
                if (arg_s < 0 || !pseudo_arg_match(ni, sel + arg_s, arg_e - arg_s, 3)) return 0;
            } else if (str_ieq(pname, "root")) {
                if (!node_name_is(ni, "html")) return 0;
            } else if (str_ieq(pname, "link") || str_ieq(pname, "any-link")) {
                if (!node_name_is(ni, "a") || !node_attr_present(ni, "href")) return 0;
            } else if (str_ieq(pname, "empty")) {
                if (nodes[ni].first >= 0) return 0;
            } else {
                return 0;
            }
        } else {
            return 0;
        }
    }
    return 1;
}
static int parent_element(int ni) {
    int p = nodes[ni].parent;
    while (p >= 0 && nodes[p].is_text) p = nodes[p].parent;
    if (p >= 0 && str_ieq(nodes[p].name, "#root")) return -1;
    return p;
}
static int prev_element(int ni) {
    int p = nodes[ni].parent, prev = -1;
    if (p < 0) return -1;
    for (int c = nodes[p].first; c >= 0 && c != ni; c = nodes[c].next)
        if (!nodes[c].is_text) prev = c;
    return prev;
}
static int selector_chain_match(int ni, char **parts, int *plens, char *comb, int idx) {
    if (ni < 0) return 0;
    if (!simple_sel_match(ni, parts[idx], plens[idx])) return 0;
    if (idx == 0) return 1;
    {
        char rel = comb[idx];
        if (rel == '>') {
            int p = parent_element(ni);
            return p >= 0 && selector_chain_match(p, parts, plens, comb, idx - 1);
        }
        if (rel == ' ') {
            for (int a = parent_element(ni); a >= 0; a = parent_element(a))
                if (selector_chain_match(a, parts, plens, comb, idx - 1)) return 1;
            return 0;
        }
        if (rel == '+') {
            int pr = prev_element(ni);
            return pr >= 0 && selector_chain_match(pr, parts, plens, comb, idx - 1);
        }
        if (rel == '~') {
            for (int pr = prev_element(ni); pr >= 0; pr = prev_element(pr))
                if (selector_chain_match(pr, parts, plens, comb, idx - 1)) return 1;
            return 0;
        }
    }
    return 0;
}
static int selector_matches(int ni, const char *sel) {
    char copy[256];
    int n = slen(sel), i = 0;
    {
        int complex = 0;
        for (int k = 0; k < n; k++) {
            char c = sel[k];
            if (c == ',' || c == '>' || c == '+' || c == '~' || is_space((unsigned char)c)) {
                complex = 1;
                break;
            }
        }
        if (!complex) return simple_sel_match(ni, sel, n);
    }
    if (n >= (int)sizeof(copy)) n = (int)sizeof(copy) - 1;
    for (int k = 0; k < n; k++) copy[k] = sel[k];
    copy[n] = 0;
    while (i < n) {
        int cs = i;
        int ce;
        while (i < n && copy[i] != ',') i++;
        ce = i;
        if (i < n) i++;
        while (cs < ce && is_space((unsigned char)copy[cs])) cs++;
        while (ce > cs && is_space((unsigned char)copy[ce - 1])) ce--;
        if (cs >= ce) continue;
        {
            char *parts[12];
            int plens[12], np = 0, k = cs;
            char comb[12];
            while (k < ce && np < 12) {
                int have_rel = 0;
                char rel = ' ';
                while (k < ce && is_space((unsigned char)copy[k])) k++;
                if (k >= ce) break;
                if (copy[k] == '>' || copy[k] == '+' || copy[k] == '~') {
                    rel = copy[k++];
                    have_rel = 1;
                    while (k < ce && is_space((unsigned char)copy[k])) k++;
                    if (k >= ce) break;
                }
                {
                    int st = k;
                    while (k < ce && !is_space((unsigned char)copy[k]) &&
                           copy[k] != '>' && copy[k] != '+' && copy[k] != '~') {
                        if (copy[k] == '[') {
                            k++;
                            while (k < ce && copy[k] != ']') {
                                if (copy[k] == '"' || copy[k] == '\'') {
                                    char q = copy[k++];
                                    while (k < ce && copy[k] != q) {
                                        if (copy[k] == '\\' && k + 1 < ce) k++;
                                        k++;
                                    }
                                }
                                if (k < ce) k++;
                            }
                            if (k < ce) k++;
                        } else if (copy[k] == '(') {
                            int dep = 1;
                            k++;
                            while (k < ce && dep > 0) {
                                if (copy[k] == '(') dep++;
                                else if (copy[k] == ')') dep--;
                                k++;
                            }
                        } else k++;
                    }
                    comb[np] = np == 0 ? 0 : (have_rel ? rel : ' ');
                    parts[np] = copy + st;
                    plens[np] = k - st;
                    np++;
                }
            }
            if (np > 0 && selector_chain_match(ni, parts, plens, comb, np - 1)) return 1;
        }
    }
    return 0;
}
static void apply_decl(struct Style *st, const struct Decl *d) {
    switch (d->prop) {
    case P_COLOR: st->fg = d->color; break;
    case P_BG: st->bg = d->color; break;
    case P_BOLD: st->bold = d->val; break;
    case P_ITALIC: st->italic = d->val; break;
    case P_UNDERLINE: st->underline = d->val; break;
    case P_STRIKE: st->strike = d->val; break;
    case P_ALIGN: st->align = d->val; break;
    case P_DISPLAY: st->display = d->val; break;
    case P_MT: st->margin_t = d->val; break;
    case P_MB: st->margin_b = d->val; break;
    case P_ML: st->margin_l = d->val; break;
    case P_MR: st->margin_r = d->val; break;
    case P_PT: st->pad_t = d->val; break;
    case P_PB: st->pad_b = d->val; break;
    case P_PL: st->pad_l = d->val; break;
    case P_PR: st->pad_r = d->val; break;
    case P_BW: st->border_w = d->val > 8 ? 8 : d->val; break;
    case P_BC: st->border_color = d->color; break;
    case P_WIDTH: st->width = d->val > 0 ? d->val : -1; break;
    case P_HEIGHT: st->height = d->val > 0 ? d->val : -1; break;
    case P_SCALE: st->scale = d->val >= 2 ? 2 : 1; break;
    case P_PRE: st->pre = d->val; break;
    case P_OVERFLOW: st->clip = d->val; break;
    }
}
static void tag_defaults(const char *name, struct Style *st) {
    if (str_ieq(name, "body")) { st->margin_t = 8; st->margin_b = 8; st->margin_l = 8; st->margin_r = 8; }
    else if (str_ieq(name, "p")) { st->margin_t = 8; st->margin_b = 8; }
    else if (str_ieq(name, "h1") || str_ieq(name, "h2")) { st->scale = 2; st->bold = 1; st->margin_t = 8; st->margin_b = 8; }
    else if (str_ieq(name, "h3") || str_ieq(name, "h4") || str_ieq(name, "h5") || str_ieq(name, "h6")) { st->bold = 1; st->margin_t = 6; st->margin_b = 6; }
    else if (str_ieq(name, "ul") || str_ieq(name, "ol")) { st->margin_t = 6; st->margin_b = 6; st->pad_l = 22; }
    else if (str_ieq(name, "li")) { st->margin_t = 2; st->margin_b = 2; }
    else if (str_ieq(name, "blockquote")) { st->margin_l = 24; st->margin_r = 20; st->margin_t = 6; st->margin_b = 6; }
    else if (str_ieq(name, "pre")) { st->margin_t = 6; st->margin_b = 6; st->pad_l = 8; st->pad_t = 6; st->pad_b = 6; st->bg = 0xE8E8E8; st->pre = 1; }
    else if (str_ieq(name, "hr")) { st->margin_t = 8; st->margin_b = 8; }
    else if (str_ieq(name, "table")) { st->margin_t = 6; st->margin_b = 6; st->border_color = 0x404040; }
    else if (str_ieq(name, "td") || str_ieq(name, "th")) { st->pad_t = 3; st->pad_b = 3; st->pad_l = 5; st->pad_r = 5; }
    else if (str_ieq(name, "th")) { st->bold = 1; }
    else if (str_ieq(name, "center")) { st->align = 1; }
    else if (str_ieq(name, "b") || str_ieq(name, "strong")) st->bold = 1;
    else if (str_ieq(name, "i") || str_ieq(name, "em")) st->italic = 1;
    else if (str_ieq(name, "u")) st->underline = 1;
    else if (str_ieq(name, "s") || str_ieq(name, "strike")) st->strike = 1;
    else if (str_ieq(name, "big")) st->scale = 2;
    else if (str_ieq(name, "a")) { st->underline = 1; st->fg = 0x0000AA; }
    else if (str_ieq(name, "fieldset")) { st->border_w = 1; st->pad_t = 8; st->pad_b = 8; st->pad_l = 8; st->pad_r = 8; st->margin_t = 6; st->margin_b = 6; }
    else if (str_ieq(name, "legend")) { st->bold = 1; }
    else if (str_ieq(name, "head")) st->display = 3;
    else if (str_ieq(name, "script") || str_ieq(name, "style") || str_ieq(name, "title")) st->display = 3;
}
static int selector_rule_matches(int ni, const struct Rule *r) {
    if (r->bloom_ok && (r->need_bits & ~nodes[ni].anc_bloom)) return 0;
    if (r->part_count == 1) {
        return simple_sel_match(ni, r->sel + r->part_off[0], r->part_len[0]);
    }
    if (r->part_count > 1 && r->part_count <= 12) {
        char *parts[12];
        int plens[12];
        char comb[12];
        for (int k = 0; k < r->part_count; k++) {
            parts[k] = (char *)r->sel + r->part_off[k];
            plens[k] = r->part_len[k];
            comb[k] = (char)r->part_comb[k];
        }
        return selector_chain_match(ni, parts, plens, comb, r->part_count - 1);
    }
    return selector_matches(ni, r->sel);
}
static void collect_rule_matches(int ni, int kind, const char *key, int klen,
                                 int *match_idx, int *match_spec, int *nm) {
    int bucket = (int)rule_key_hash(kind, key, klen);
    for (int ri = rule_bucket_head[bucket]; ri >= 0; ri = rule_next[ri]) {
        struct Rule *r = &rules[ri];
        if (r->key_kind != kind || r->key_len != klen) continue;
        int eq = 1;
        for (int k = 0; k < klen; k++)
            if (r->key[k] != key[k]) { eq = 0; break; }
        if (!eq) continue;
        if (selector_rule_matches(ni, r) && *nm < MAX_RULES) {
            match_idx[*nm] = ri;
            match_spec[*nm] = r->spec;
            (*nm)++;
        }
    }
}
static struct Style compute_style(int ni, const struct Style *parent) {
    struct Style st = parent ? *parent : style_default();
    int i;
    if (ni < 0 || ni >= node_count) return st;
    st.bg = TRANSPARENT;
    st.margin_t = st.margin_b = st.margin_l = st.margin_r = 0;
    st.pad_t = st.pad_b = st.pad_l = st.pad_r = 0;
    st.border_w = 0;
    st.border_color = 0x000000;
    st.width = st.height = -1;
    st.display = 0;
    st.pre = 0;
    st.clip = 0;
    st.strike = 0;
    tag_defaults(nodes[ni].name, &st);
    {
        int match_idx[MAX_RULES], match_spec[MAX_RULES], nm = 0;
        const char *idbuf = aux_pool + nodes[ni].id_off;
        const char *clsbuf = aux_pool + nodes[ni].cls_off;
        int idn = nodes[ni].id_len;
        int clsn = nodes[ni].cls_len;
        collect_rule_matches(ni, 0, "", 0, match_idx, match_spec, &nm);
        {
            int tl = slen(nodes[ni].name);
            if (tl > 47) tl = 47;
            collect_rule_matches(ni, 1, nodes[ni].name, tl, match_idx, match_spec, &nm);
        }
        if (idn > 0) {
            if (idn > 47) idn = 47;
            collect_rule_matches(ni, 3, idbuf, idn, match_idx, match_spec, &nm);
        }
        if (clsn > 0) {
            int p = 0, tokens = 0;
            while (p < clsn && tokens < 24) {
                while (p < clsn && is_space((unsigned char)clsbuf[p])) p++;
                if (p >= clsn) break;
                int st = p;
                while (p < clsn && !is_space((unsigned char)clsbuf[p])) p++;
                int tl = p - st;
                if (tl > 47) tl = 47;
                if (tl > 0) collect_rule_matches(ni, 2, clsbuf + st, tl, match_idx, match_spec, &nm);
                tokens++;
            }
        }
        for (int a = 1; a < nm; a++) {
            int idx = match_idx[a], sp = match_spec[a], b = a - 1;
            while (b >= 0 && (match_spec[b] > sp ||
                              (match_spec[b] == sp && match_idx[b] > idx))) {
                match_idx[b + 1] = match_idx[b];
                match_spec[b + 1] = match_spec[b];
                b--;
            }
            match_idx[b + 1] = idx;
            match_spec[b + 1] = sp;
        }
        for (int a = 0; a < nm; a++) {
            struct Rule *r = &rules[match_idx[a]];
            for (int d = 0; d < r->nd; d++) apply_decl(&st, &r->decl[d]);
        }
    }
    {
        char inl[512];
        if (node_attr(ni, "style", inl, sizeof(inl)) > 0) {
            struct Rule ir;
            for (unsigned k = 0; k < sizeof(ir); k++) ((unsigned char *)&ir)[k] = 0;
            parse_decl_list(inl, &ir);
            for (int d = 0; d < ir.nd; d++) apply_decl(&st, &ir.decl[d]);
        }
    }
    if (node_name_is(ni, "table") && node_attr_present(ni, "border")) {
        if (!st.border_w) st.border_w = 1;
    }
    if (node_name_is(ni, "font")) {
        char col[32], sz[16];
        unsigned int c;
        if (node_attr(ni, "color", col, sizeof(col)) > 0 && (c = parse_color(col)) != 0)
            st.fg = c;
        if (node_attr(ni, "size", sz, sizeof(sz)) > 0) {
            int v = 0;
            if (parse_int_s(sz, &v) && (v >= 5)) st.scale = 2;
        }
    }
    return st;
}

/* ─── Содержимое узла/опции/якоря ──────────────────────────────────────── */
static void text_content_rec(int ni, char *out, int cap, int *ol) {
    if (ni < 0 || ni >= node_count) return;
    if (nodes[ni].is_text) {
        for (int i = 0; i < nodes[ni].text_len && *ol < cap - 1; i++)
            out[(*ol)++] = text_pool[nodes[ni].text_off + i];
        return;
    }
    for (int c = nodes[ni].first; c >= 0; c = nodes[c].next)
        text_content_rec(c, out, cap, ol);
}
static void text_content(int ni, char *out, int cap) {
    int ol = 0;
    out[0] = 0;
    text_content_rec(ni, out, cap, &ol);
    out[ol] = 0;
}
static int is_block_tag(const char *n) {
    static const char *tags[] = {"html", "body", "div", "p", "h1", "h2", "h3", "h4", "h5", "h6",
        "ul", "ol", "li", "pre", "blockquote", "hr", "table", "form", "fieldset", "legend",
        "center", "address", "article", "section", "header", "footer", "nav", "main", "aside",
        "figure", "figcaption", "dl", "dt", "dd", "caption"};
    for (unsigned i = 0; i < sizeof(tags) / sizeof(tags[0]); i++)
        if (str_ieq(n, tags[i])) return 1;
    return 0;
}

/* ─── Поля форм ────────────────────────────────────────────────────────── */
static int find_form_ancestor(int ni) {
    int p = nodes[ni].parent;
    while (p >= 0) {
        if (node_name_is(p, "form")) return p;
        p = nodes[p].parent;
    }
    return -1;
}
static int select_options(int node, int *out_nodes, int max) {
    int n = 0;
    for (int c = nodes[node].first; c >= 0; c = nodes[c].next) {
        if (nodes[c].is_text) continue;
        if (node_name_is(c, "option")) {
            if (n < max) out_nodes[n++] = c;
        } else if (node_name_is(c, "optgroup")) {
            for (int d = nodes[c].first; d >= 0; d = nodes[d].next)
                if (!nodes[d].is_text && node_name_is(d, "option") && n < max) out_nodes[n++] = d;
        }
    }
    return n;
}
static void select_apply_index(struct Field *f) {
    int opts[64];
    int n = select_options(f->node, opts, 64);
    f->opt_count = n;
    if (n <= 0) { f->value[0] = 0; f->len = 0; return; }
    if (f->sel_index < 0 || f->sel_index >= n) f->sel_index = 0;
    {
        char v[128], sv[128];
        text_content(opts[f->sel_index], v, sizeof(v));
        for (int k = 0; k < (int)sizeof(v) && v[k]; k++) {
            if (v[k] == '\n' || v[k] == '\r' || v[k] == '\t') v[k] = ' ';
        }
        while (v[0] == ' ') { for (int k = 0; v[k]; k++) v[k] = v[k + 1]; }
        {
            int l = slen(v);
            while (l > 0 && v[l - 1] == ' ') v[--l] = 0;
        }
        scopy(f->value, sizeof(f->value), v);
        f->len = slen(f->value);
        if (node_attr(opts[f->sel_index], "value", sv, sizeof(sv)) <= 0 || !sv[0])
            scopy(sv, sizeof(sv), v);
        scopy(f->submit_value, sizeof(f->submit_value), sv);
    }
}
static int add_field(int node, int type) {
    struct Field *f;
    if (field_count >= MAX_FIELDS) return -1;
    f = &fields[field_count];
    for (unsigned k = 0; k < sizeof(*f); k++) ((unsigned char *)f)[k] = 0;
    f->node = node;
    f->type = type;
    f->form_node = find_form_ancestor(node);
    node_attr(node, "name", f->name, sizeof(f->name));
    node_attr(node, "value", f->value, sizeof(f->value));
    f->def_value[0] = 0;
    scopy(f->def_value, sizeof(f->def_value), f->value);
    f->len = slen(f->value);
    f->cursor = f->len;
    f->checked = node_attr_present(node, "checked");
    f->def_checked = f->checked;
    if (type == FLD_TEXTAREA) {
        if (node_attr_present(node, "value")) { scopy(f->value, sizeof(f->value), f->def_value); }
        else text_content(node, f->value, sizeof(f->value));
        f->len = slen(f->value);
        f->cursor = f->len;
        scopy(f->def_value, sizeof(f->def_value), f->value);
    }
    if (type == FLD_SELECT) {
        int opts[64];
        int n = select_options(node, opts, 64);
        f->sel_index = 0;
        for (int i = 0; i < n; i++)
            if (node_attr_present(opts[i], "selected")) { f->sel_index = i; break; }
        select_apply_index(f);
        f->def_sel_index = f->sel_index;
        scopy(f->def_value, sizeof(f->def_value), f->value);
    }
    if (type == FLD_SUBMIT || type == FLD_RESET || type == FLD_BUTTON) {
        if (!f->value[0]) {
            text_content(node, f->value, sizeof(f->value));
            if (!f->value[0]) {
                if (type == FLD_RESET) scopy(f->value, sizeof(f->value), "Reset");
                else scopy(f->value, sizeof(f->value), "Submit");
            }
            f->len = slen(f->value);
        }
    }
    nodes[node].field_id = field_count;
    return field_count++;
}

static int is_void_tag(const char *n) {
    return str_ieq(n, "br") || str_ieq(n, "img") || str_ieq(n, "input") || str_ieq(n, "hr") ||
           str_ieq(n, "meta") || str_ieq(n, "link") || str_ieq(n, "base") ||
           str_ieq(n, "area") || str_ieq(n, "col") || str_ieq(n, "param") || str_ieq(n, "wbr");
}

static void add_anchor(const char *name) {
    int i;
    if (!name || !name[0] || anchor_count >= MAX_ANCHORS) return;
    for (i = 0; i < anchor_count; i++)
        if (str_ieq(anchor_name[i], name)) { anchor_y[i] = -1; return; }
    scopy(anchor_name[anchor_count], sizeof(anchor_name[anchor_count]), name);
    anchor_y[anchor_count] = -1;
    anchor_count++;
}
static int anchor_index(const char *name) {
    for (int i = 0; i < anchor_count; i++)
        if (str_ieq(anchor_name[i], name)) return i;
    return -1;
}
static void cache_node_attrs(void) {
    aux_used = 0;
    for (int ni = 0; ni < node_count; ni++) {
        char buf[256];
        int n;
        nodes[ni].cls_len = 0;
        nodes[ni].id_len = 0;
        if (nodes[ni].is_text) continue;
        n = node_attr(ni, "class", buf, sizeof(buf));
        if (n > 0 && aux_used + n <= (int)sizeof(aux_pool)) {
            nodes[ni].cls_off = aux_used;
            nodes[ni].cls_len = n;
            for (int k = 0; k < n; k++) aux_pool[aux_used++] = buf[k];
        }
        n = node_attr(ni, "id", buf, sizeof(buf));
        if (n > 0 && aux_used + n <= (int)sizeof(aux_pool)) {
            nodes[ni].id_off = aux_used;
            nodes[ni].id_len = n;
            for (int k = 0; k < n; k++) aux_pool[aux_used++] = buf[k];
        }
    }
    for (int ni = 0; ni < node_count; ni++) {
        unsigned long long pb = 0;
        int p = nodes[ni].parent;
        if (p >= 0 && p < node_count) pb = nodes[p].anc_bloom;
        if (p >= 0 && p != root_node && p < node_count) pb |= node_own_bits(p);
        nodes[ni].anc_bloom = pb;
    }
}
static void prepass_nodes(void) {
    link_count = 0;
    anchor_count = 0;
    field_count = 0;
    for (int ni = 0; ni < node_count; ni++) {
        struct Node *n = &nodes[ni];
        if (n->is_text) continue;
        if (node_name_is(ni, "a")) {
            char href[URL_CAP], abs[URL_CAP], frag[64], base[URL_CAP];
            n->link_id = -1;
            if (node_attr(ni, "href", href, sizeof(href)) > 0 && href[0]) {
                const char *pgbase = doc_base[0] ? doc_base : current_url;
                if (href[0] == '#') {
                    scopy(abs, sizeof(abs), pgbase);
                    url_strip_frag(abs, base, sizeof(base));
                    scopy(abs, sizeof(abs), base);
                    sappend(abs, sizeof(abs), href);
                } else if (!resolve_url(pgbase, href, abs, sizeof(abs))) {
                    abs[0] = 0;
                }
                if (abs[0]) unwrap_bing_url(abs, sizeof(abs));
                if (abs[0] && link_count < MAX_LINKS) {
                    url_get_frag(abs, frag, sizeof(frag));
                    scopy(links[link_count].url, sizeof(links[link_count].url), abs);
                    url_strip_frag(links[link_count].url, links[link_count].url, sizeof(links[link_count].url));
                    scopy(links[link_count].frag, sizeof(links[link_count].frag), frag);
                    n->link_id = link_count++;
                }
            }
        }
        {
            char an[48];
            if (node_attr(ni, "id", an, sizeof(an)) > 0 && an[0]) add_anchor(an);
            if (node_name_is(ni, "a") && node_attr(ni, "name", an, sizeof(an)) > 0 && an[0])
                add_anchor(an);
        }
        if (node_name_is(ni, "input")) {
            char ty[24];
            int ft = FLD_TEXT;
            if (node_attr(ni, "type", ty, sizeof(ty)) <= 0 || !ty[0]) scopy(ty, sizeof(ty), "text");
            if (str_ieq(ty, "password")) ft = FLD_PASSWORD;
            else if (str_ieq(ty, "checkbox")) ft = FLD_CHECKBOX;
            else if (str_ieq(ty, "radio")) ft = FLD_RADIO;
            else if (str_ieq(ty, "submit")) ft = FLD_SUBMIT;
            else if (str_ieq(ty, "reset")) ft = FLD_RESET;
            else if (str_ieq(ty, "button")) ft = FLD_BUTTON;
            else if (str_ieq(ty, "hidden")) ft = FLD_HIDDEN;
            else if (str_ieq(ty, "file")) ft = FLD_FILE;
            if (add_field(ni, ft) < 0) n->field_id = -1;
        } else if (node_name_is(ni, "textarea")) {
            if (add_field(ni, FLD_TEXTAREA) < 0) n->field_id = -1;
        } else if (node_name_is(ni, "select")) {
            if (add_field(ni, FLD_SELECT) < 0) n->field_id = -1;
        } else if (node_name_is(ni, "button")) {
            char ty[24];
            int ft = FLD_SUBMIT;
            if (node_attr(ni, "type", ty, sizeof(ty)) > 0) {
                if (str_ieq(ty, "reset")) ft = FLD_RESET;
                else if (str_ieq(ty, "button")) ft = FLD_BUTTON;
            }
            if (add_field(ni, ft) < 0) n->field_id = -1;
        }
        (void)is_void_tag;
    }
}

/* ─── Изображения ──────────────────────────────────────────────────────── */
static void reset_images(void) {
    for (int i = 0; i < image_count && i < MAX_IMAGES; i++) {
        if (images[i].used && images[i].ok) image_free(&images[i].img);
        images[i].used = 0;
        images[i].ok = 0;
    }
    image_count = 0;
}
static int load_image_url(const char *src, int *iw, int *ih) {
    char abs[URL_CAP], ctype[96], loc[URL_CAP], err[96];
    int len = 0, status = 0;
    struct ImageSlot *s;
    if (image_count >= MAX_IMAGES) return -1;
    if (!resolve_url(doc_base[0] ? doc_base : current_url, src, abs, sizeof(abs))) return -1;
    if (!fetch_url(abs, img_buf, IMG_CAP, &len, ctype, sizeof(ctype), loc, sizeof(loc),
                   &status, NULL, 0, err, sizeof(err))) return -1;
    s = &images[image_count];
    for (unsigned k = 0; k < sizeof(*s); k++) ((unsigned char *)s)[k] = 0;
    scopy(s->url, sizeof(s->url), abs);
    s->used = 1;
    if (image_load_memory(img_buf, len, &s->img, err, sizeof(err))) {
        s->ok = 1;
        *iw = s->img.width;
        *ih = s->img.height;
    } else {
        s->ok = 0;
        s->fail_w = 80;
        s->fail_h = 20;
        *iw = s->fail_w;
        *ih = s->fail_h;
    }
    return image_count++;
}

/* ─── Операции и горячие области ───────────────────────────────────────── */
static int add_op_rect(int x, int y, int w, int h, unsigned int color) {
    struct Op *o;
    if (op_count >= MAX_OPS) return -1;
    o = &ops[op_count];
    for (unsigned k = 0; k < sizeof(*o); k++) ((unsigned char *)o)[k] = 0;
    o->type = OP_RECT;
    o->x = x; o->y = y; o->w = w; o->h = h; o->color = color;
    return op_count++;
}
static void add_op_text(int x, int y, int w, int h, int toff, int tlen,
                        unsigned int fg, unsigned int bg, int bold, int italic,
                        int underline, int strike, int scale) {
    struct Op *o;
    if (op_count >= MAX_OPS || tlen <= 0) return;
    o = &ops[op_count++];
    for (unsigned k = 0; k < sizeof(*o); k++) ((unsigned char *)o)[k] = 0;
    o->type = OP_TEXT;
    o->x = x; o->y = y; o->w = w; o->h = h;
    o->color = fg; o->bg = bg;
    o->text_off = toff; o->text_len = tlen;
    o->bold = (unsigned char)bold; o->italic = (unsigned char)italic;
    o->underline = (unsigned char)underline; o->strike = (unsigned char)strike;
    o->scale = (unsigned char)scale;
}
static void add_op_image(int x, int y, int w, int h, int img_id) {
    struct Op *o;
    if (op_count >= MAX_OPS) return;
    o = &ops[op_count++];
    for (unsigned k = 0; k < sizeof(*o); k++) ((unsigned char *)o)[k] = 0;
    o->type = OP_IMAGE;
    o->x = x; o->y = y; o->w = w; o->h = h; o->image_id = img_id;
}
static void add_hot(int kind, int id, int x, int y, int w, int h) {
    if (hot_count >= MAX_HOTS) return;
    hots[hot_count].kind = kind;
    hots[hot_count].id = id;
    hots[hot_count].x = x; hots[hot_count].y = y;
    hots[hot_count].w = w; hots[hot_count].h = h;
    hot_count++;
}

/* ─── Поток строк и фрагменты ──────────────────────────────────────────── */
struct Flow {
    int x0, width;
    int x, y;
    int line_h;
    int align;
    int pre;
    int space_pending;
    int has;
};
static struct Frag lfrags[MAX_FRAGS];
static int lfrag_count;

static void flow_flush(struct Flow *f) {
    int line_w = 0, off = 0, k;
    if (!f->has && lfrag_count == 0) return;
    for (k = 0; k < lfrag_count; k++) {
        int r = lfrags[k].x + lfrags[k].w;
        if (r > line_w) line_w = r;
    }
    if (f->align == 1) off = (f->width - line_w) / 2;
    else if (f->align == 2) off = f->width - line_w;
    if (off < 0) off = 0;
    for (k = 0; k < lfrag_count; k++) {
        struct Frag *fr = &lfrags[k];
        int ax = f->x0 + off + fr->x;
        int ay = f->y;
        if (fr->type == 1) {
            add_op_text(ax, ay, fr->w, fr->h, fr->text_off, fr->text_len,
                        fr->fg, fr->bg, fr->bold, fr->italic, fr->underline,
                        fr->strike, fr->scale);
            if (fr->hot_kind) add_hot(fr->hot_kind, fr->hot_id, ax, ay, fr->w, fr->h);
        } else if (fr->type == 2) {
            if (fr->image_id >= 0) {
                add_op_image(ax, ay, fr->w, fr->h, fr->image_id);
                if (fr->hot_kind) add_hot(fr->hot_kind, fr->hot_id, ax, ay, fr->w, fr->h);
            }
        } else if (fr->type == 3) {
            if (fr->field_id >= 0 && fr->field_id < field_count) {
                fields[fr->field_id].x = ax;
                fields[fr->field_id].y = ay;
                fields[fr->field_id].w = fr->w;
                fields[fr->field_id].h = fr->h;
                add_hot(HOT_FIELD, fr->field_id, ax, ay, fr->w, fr->h);
            }
        }
    }
    f->y += (f->line_h > 0 ? f->line_h : 16);
    f->x = 0;
    f->has = 0;
    f->line_h = 0;
    f->space_pending = 0;
    lfrag_count = 0;
}
static void flow_ensure_frag_space(struct Flow *f) {
    if (lfrag_count >= MAX_FRAGS) flow_flush(f);
}
static void flow_add_frag_text(struct Flow *f, int toff, int tlen,
                               const struct Style *st, int link_id) {
    struct Frag *fr;
    int w, h;
    flow_ensure_frag_space(f);
    w = tlen * 8 * st->scale;
    h = 16 * st->scale;
    fr = &lfrags[lfrag_count++];
    for (unsigned k = 0; k < sizeof(*fr); k++) ((unsigned char *)fr)[k] = 0;
    fr->type = 1;
    fr->x = f->x;
    fr->w = w; fr->h = h;
    fr->text_off = toff; fr->text_len = tlen;
    fr->fg = st->fg; fr->bg = st->bg;
    fr->bold = st->bold; fr->italic = st->italic;
    fr->underline = st->underline; fr->strike = st->strike;
    fr->scale = st->scale;
    if (link_id >= 0) { fr->hot_kind = HOT_LINK; fr->hot_id = link_id; }
    if (h > f->line_h) f->line_h = h;
    f->has = 1;
}
static void flow_add_text(struct Flow *f, int toff, int tlen,
                          const struct Style *st, int link_id) {
    int i = 0, scale = st->scale;
    if (tlen <= 0) return;
    if (f->pre || st->pre) {
        int limit_w = f->width;
        while (i < tlen) {
            unsigned char c = (unsigned char)text_pool[toff + i];
            if (c == '\r') { i++; continue; }
            if (c == '\n') { flow_flush(f); i++; continue; }
            int maxc = limit_w / (8 * scale);
            if (maxc < 1) maxc = 1;
            if (f->x + 8 * scale > limit_w && f->has) flow_flush(f);
            {
                int pos = i, n = 0;
                while (pos < tlen && text_pool[toff + pos] != '\n' &&
                       text_pool[toff + pos] != '\r' &&
                       n < maxc && f->x + (n + 1) * 8 * scale <= limit_w) {
                    n++; pos++;
                }
                if (n <= 0) { flow_flush(f); continue; }
                flow_add_frag_text(f, toff + i, n, st, link_id);
                f->x += n * 8 * scale;
                i += n;
            }
        }
        return;
    }
    while (i < tlen) {
        unsigned char c = (unsigned char)text_pool[toff + i];
        if (is_space(c) || c == '\r' || c == '\n') {
            f->space_pending = 1;
            i++;
            continue;
        }
        {
            int s = i, wlen, ww, space_w = 8 * scale;
            while (i < tlen && !is_space((unsigned char)text_pool[toff + i])) i++;
            wlen = i - s;
            ww = wlen * 8 * scale;
            if (f->space_pending && f->has && f->x > 0) {
                if (f->x + space_w + ww > f->width) flow_flush(f);
                else f->x += space_w;
                f->space_pending = 0;
            }
            while (wlen > 0) {
                int maxc = f->width / (8 * scale);
                int remaining, take;
                if (maxc < 1) maxc = 1;
                if (f->x + maxc * 8 * scale > f->width && f->x > 0)
                    maxc = (f->width - f->x) / (8 * scale);
                if (maxc <= 0) { flow_flush(f); continue; }
                remaining = wlen;
                take = remaining < maxc ? remaining : maxc;
                flow_add_frag_text(f, toff + s, take, st, link_id);
                f->x += take * 8 * scale;
                s += take;
                wlen -= take;
                if (wlen > 0) flow_flush(f);
            }
        }
    }
}
static void flow_add_image_frag(struct Flow *f, int img_id, int w, int h, int link_id) {
    struct Frag *fr;
    if (f->has && f->x > 0 && f->x + w > f->width) flow_flush(f);
    if (f->has && f->space_pending) { f->x += 8; f->space_pending = 0; }
    flow_ensure_frag_space(f);
    fr = &lfrags[lfrag_count++];
    for (unsigned k = 0; k < sizeof(*fr); k++) ((unsigned char *)fr)[k] = 0;
    fr->type = 2;
    fr->x = f->x; fr->w = w; fr->h = h; fr->image_id = img_id;
    if (link_id >= 0) { fr->hot_kind = HOT_LINK; fr->hot_id = link_id; }
    if (h > f->line_h) f->line_h = h;
    f->x += w;
    f->has = 1;
}
static void flow_add_field_frag(struct Flow *f, int fid, int w, int h) {
    struct Frag *fr;
    if (f->has && f->x > 0 && f->x + w > f->width) flow_flush(f);
    if (f->has && f->space_pending) { f->x += 8; f->space_pending = 0; }
    flow_ensure_frag_space(f);
    fr = &lfrags[lfrag_count++];
    for (unsigned k = 0; k < sizeof(*fr); k++) ((unsigned char *)fr)[k] = 0;
    fr->type = 3;
    fr->x = f->x; fr->w = w; fr->h = h; fr->field_id = fid;
    if (h > f->line_h) f->line_h = h;
    f->x += w;
    f->has = 1;
}

/* ─── Размеры полей и их отрисовка ─────────────────────────────────────── */
static void field_size(int fid, int *w, int *h) {
    struct Field *f = &fields[fid];
    if (f->type == FLD_SUBMIT || f->type == FLD_RESET || f->type == FLD_BUTTON) {
        *w = slen(f->value) * 8 + 18;
        if (*w < 44) *w = 44;
        *h = 22;
    } else if (f->type == FLD_CHECKBOX || f->type == FLD_RADIO) {
        *w = 18; *h = 18;
    } else if (f->type == FLD_SELECT) {
        *w = slen(f->value) * 8 + 30;
        if (*w < 100) *w = 100;
        *h = 22;
    } else if (f->type == FLD_TEXTAREA) {
        int cols = 40, rows = 4;
        char tmp[16];
        if (node_attr(f->node, "cols", tmp, sizeof(tmp))) parse_int_s(tmp, &cols);
        if (node_attr(f->node, "rows", tmp, sizeof(tmp))) parse_int_s(tmp, &rows);
        if (cols < 4) cols = 4;
        if (cols > 100) cols = 100;
        if (rows < 1) rows = 1;
        if (rows > 20) rows = 20;
        *w = cols * 8 + 10;
        *h = rows * 16 + 8;
    } else {
        int size = 20;
        char tmp[16];
        if (node_attr(f->node, "size", tmp, sizeof(tmp))) parse_int_s(tmp, &size);
        if (size < 2) size = 2;
        if (size > 80) size = 80;
        *w = size * 8 + 8;
        *h = 22;
    }
}

/* ─── Макет ────────────────────────────────────────────────────────────── */
static int layout_block(int ni, int x, int y, int width, const struct Style *parent_style,
                        int form_node, int link_id);

static void record_anchor_node(int ni, int y) {
    char an[48];
    if (nodes[ni].id_len > 0 && nodes[ni].id_len < (int)sizeof(an)) {
        int n = nodes[ni].id_len;
        for (int k = 0; k < n; k++) an[k] = aux_pool[nodes[ni].id_off + k];
        an[n] = 0;
        int idx = anchor_index(an);
        if (idx >= 0 && anchor_y[idx] < 0) anchor_y[idx] = y;
    }
    if (node_name_is(ni, "a") && node_attr(ni, "name", an, sizeof(an)) > 0 && an[0]) {
        int idx = anchor_index(an);
        if (idx >= 0 && anchor_y[idx] < 0) anchor_y[idx] = y;
    }
}

static struct Style get_style_cached(int ni, const struct Style *parent) {
    if (ni >= 0 && ni < node_count && !nodes[ni].style_done) {
        nodes[ni].style = compute_style(ni, parent);
        nodes[ni].style_done = 1;
    }
    if (ni >= 0 && ni < node_count) return nodes[ni].style;
    return style_default();
}

static int layout_table_rows(int table_ni, int x, int y, int width,
                             const struct Style *pst, int form_node, int link_id) {
    for (int c = nodes[table_ni].first; c >= 0; c = nodes[c].next) {
        if (nodes[c].is_text) continue;
        if (node_name_is(c, "caption")) {
            y = layout_block(c, x, y, width, pst, form_node, link_id);
        } else if (node_name_is(c, "thead") || node_name_is(c, "tbody") ||
                   node_name_is(c, "tfoot")) {
            y = layout_table_rows(c, x, y, width, pst, form_node, link_id);
        } else if (node_name_is(c, "tr")) {
            int cells[24], nc = 0;
            for (int d = nodes[c].first; d >= 0; d = nodes[d].next) {
                if (!nodes[d].is_text &&
                    (node_name_is(d, "td") || node_name_is(d, "th")) && nc < 24)
                    cells[nc++] = d;
            }
            if (nc == 0) continue;
            {
                int cw = width / nc;
                int row_end = y;
                for (int k = 0; k < nc; k++) {
                    int cy;
                    int cx = x + k * cw;
                    /* Явный width у ячейки. */
                    cy = layout_block(cells[k], cx, y, cw, pst, form_node, link_id);
                    if (cy > row_end) row_end = cy;
                }
                y = row_end;
            }
        }
    }
    return y;
}

static void handle_inline_image(int ni, struct Flow *f, const struct Style *pst,
                                int link_id) {
    char src[URL_CAP], alt[96], tmp[24];
    int iw = 80, ih = 20, img_id = -1;
    struct Node *n = &nodes[ni];
    if (n->img_id > 0) {
        img_id = n->img_id - 1;
        iw = n->img_w; ih = n->img_h;
    } else if (n->img_id == -1 && node_attr(ni, "src", src, sizeof(src)) > 0 && src[0]) {
        img_id = load_image_url(src, &iw, &ih);
        if (img_id >= 0) {
            n->img_id = img_id + 1;
            n->img_w = iw; n->img_h = ih;
        } else {
            n->img_id = -2;
        }
    }
    if (n->img_id == -2 || img_id < 0) {
        char buf[128];
        int off2, len2;
        if (node_attr(ni, "alt", alt, sizeof(alt)) <= 0 || !alt[0])
            scopy(alt, sizeof(alt), "image");
        scopy(buf, sizeof(buf), "[");
        sappend(buf, sizeof(buf), alt);
        sappend(buf, sizeof(buf), "]");
        off2 = pool_add_str(buf);
        len2 = slen(buf);
        flow_add_text(f, off2, len2, pst, link_id);
        return;
    }
    if (node_attr(ni, "width", tmp, sizeof(tmp)) > 0) {
        int w = 0;
        if (parse_int_s(tmp, &w) && w > 0) {
            if (node_attr(ni, "height", tmp, sizeof(tmp)) > 0) {
                int h = 0;
                if (parse_int_s(tmp, &h) && h > 0) { iw = w; ih = h; }
                else { ih = ih * w / (iw > 0 ? iw : 1); iw = w; }
            } else { ih = ih * w / (iw > 0 ? iw : 1); iw = w; }
        }
    } else if (node_attr(ni, "height", tmp, sizeof(tmp)) > 0) {
        int h = 0;
        if (parse_int_s(tmp, &h) && h > 0) {
            iw = iw * h / (ih > 0 ? ih : 1);
            ih = h;
        }
    }
    if (iw > f->width && iw > 0) {
        ih = ih * f->width / iw;
        iw = f->width;
    }
    if (iw < 1) iw = 1;
    if (ih < 1) ih = 1;
    flow_add_image_frag(f, img_id, iw, ih, link_id);
}

static void layout_inline_children(int parent, struct Flow *f, const struct Style *pst,
                                   int form_node, int link_id) {
    for (int c = nodes[parent].first; c >= 0; c = nodes[c].next) {
        if (nodes[c].is_text) {
            flow_add_text(f, nodes[c].text_off, nodes[c].text_len, pst, link_id);
            continue;
        }
        {
            struct Style st = get_style_cached(c, pst);
            int child_link, child_form;
            if (st.display == 3) continue;
            record_anchor_node(c, f->y);
            if (node_name_is(c, "br")) { flow_flush(f); continue; }
            if (node_name_is(c, "img")) {
                handle_inline_image(c, f, &st, link_id);
                continue;
            }
            if (node_name_is(c, "input") || node_name_is(c, "textarea") ||
                node_name_is(c, "select") || node_name_is(c, "button")) {
                int fid = nodes[c].field_id;
                if (fid >= 0 && fid < field_count && fields[fid].type != FLD_HIDDEN) {
                    int w, h;
                    field_size(fid, &w, &h);
                    flow_add_field_frag(f, fid, w, h);
                }
                continue;
            }
            if (node_name_is(c, "hr")) {
                flow_flush(f);
                {
                    int ny = layout_block(c, f->x0, f->y, f->width, pst, form_node, link_id);
                    f->y = ny;
                }
                continue;
            }
            child_link = nodes[c].link_id >= 0 ? nodes[c].link_id : link_id;
            child_form = node_name_is(c, "form") ? c : form_node;
            if (is_block_tag(nodes[c].name) || st.display == 1) {
                flow_flush(f);
                {
                    int ny = layout_block(c, f->x0, f->y, f->width, pst, child_form, child_link);
                    f->y = ny;
                }
                f->x = 0;
                continue;
            }
            layout_inline_children(c, f, &st, child_form, child_link);
        }
    }
}

static int layout_block(int ni, int x, int y, int width, const struct Style *parent_style,
                        int form_node, int link_id) {
    struct Style st;
    int box_left, top, content_x, content_y, content_w, box_w;
    int bg_idx = -1;
    int content_bottom;
    int box_h;
    int child_form, child_link;
    int marker_off = -1, marker_len = 0;
    struct Flow flow;
    if (ni < 0 || ni >= node_count) return y;
    st = get_style_cached(ni, parent_style);
    if (st.display == 3) return y;
    if (st.clip && ((st.width >= 0 && st.width <= 2) || (st.height >= 0 && st.height <= 2)))
        return y;
    if (node_name_is(ni, "form")) form_node = ni;
    if (nodes[ni].link_id >= 0) link_id = nodes[ni].link_id;
    child_form = form_node;
    child_link = link_id;
    record_anchor_node(ni, y);
    if (node_name_is(ni, "hr")) {
        int hh = st.border_w > 0 ? st.border_w : 2;
        int left = x + st.margin_l;
        int ww = width - st.margin_l - st.margin_r;
        if (ww < 8) ww = 8;
        add_op_rect(left, y + st.margin_t, ww, hh, st.border_color);
        return y + st.margin_t + hh + st.margin_b;
    }
    if (node_name_is(ni, "li") && st.pad_l < 14) st.pad_l = 14;
    box_left = x + st.margin_l;
    top = y + st.margin_t;
    content_w = width - st.margin_l - st.margin_r - 2 * st.border_w - st.pad_l - st.pad_r;
    if (st.width > 0 && st.width < content_w) content_w = st.width;
    if (content_w < 16) content_w = 16;
    box_w = content_w + st.pad_l + st.pad_r + 2 * st.border_w;
    content_x = box_left + st.border_w + st.pad_l;
    content_y = top + st.border_w + st.pad_t;
    if (st.bg != TRANSPARENT) {
        bg_idx = add_op_rect(box_left, top, box_w, 0, st.bg);
        ops[bg_idx].w = box_w;
    }
    if (node_name_is(ni, "li")) {
        int ord = 0, num = 1;
        int par = nodes[ni].parent;
        if (par >= 0 && node_name_is(par, "ol")) {
            ord = 1;
            for (int s = nodes[par].first; s >= 0 && s != ni; s = nodes[s].next)
                if (!nodes[s].is_text && node_name_is(s, "li")) num++;
        }
        {
            char mark[16];
            int ml = 0;
            if (ord) {
                char digits[12]; int dn = 0, v = num;
                while (v > 0) { digits[dn++] = (char)('0' + v % 10); v /= 10; }
                while (dn > 0) mark[ml++] = digits[--dn];
                mark[ml++] = '.';
            } else {
                mark[ml++] = '*';
            }
            mark[ml] = 0;
            marker_off = pool_add_str(mark);
            marker_len = ml;
            add_op_text(box_left + 2, content_y, ml * 8 * st.scale, 16 * st.scale,
                        marker_off, marker_len, st.fg, TRANSPARENT,
                        st.bold, 0, 0, 0, st.scale);
        }
    }
    flow.x0 = content_x;
    flow.width = content_w;
    flow.x = 0;
    flow.y = content_y;
    flow.line_h = 0;
    flow.align = st.align;
    flow.pre = st.pre;
    flow.space_pending = 0;
    flow.has = 0;
    lfrag_count = 0;
    if (node_name_is(ni, "table")) {
        content_bottom = layout_table_rows(ni, content_x, content_y, content_w,
                                           &st, child_form, child_link);
    } else {
        layout_inline_children(ni, &flow, &st, child_form, child_link);
        flow_flush(&flow);
        content_bottom = flow.y;
    }
    {
        int content_h = content_bottom - content_y;
        if (content_h < 0) content_h = 0;
        if (node_name_is(ni, "img") || node_name_is(ni, "input") ||
            node_name_is(ni, "textarea") || node_name_is(ni, "select") ||
            node_name_is(ni, "button")) {
            /* такие теги обычно inline; если сюда попали — оставим пустой блок */
        }
        if (st.height > content_h) content_h = st.height;
        box_h = content_h + st.pad_t + st.pad_b + 2 * st.border_w;
        if (bg_idx >= 0) {
            ops[bg_idx].x = box_left;
            ops[bg_idx].y = top;
            ops[bg_idx].w = box_w;
            ops[bg_idx].h = box_h;
        }
        if (st.border_w > 0) {
            int bw = st.border_w;
            add_op_rect(box_left, top, box_w, bw, st.border_color);
            add_op_rect(box_left, top + box_h - bw, box_w, bw, st.border_color);
            add_op_rect(box_left, top, bw, box_h, st.border_color);
            add_op_rect(box_left + box_w - bw, top, bw, box_h, st.border_color);
        }
    }
    return top + box_h + st.margin_b;
}

static void layout_page(void) {
    int w = cw - SCROLLBAR_W;
    struct Style root_st = style_default();
    op_count = 0;
    hot_count = 0;
    lfrag_count = 0;
    for (int i = 0; i < field_count; i++) {
        fields[i].x = -10000;
        fields[i].y = -10000;
        fields[i].w = 0;
        fields[i].h = 0;
    }
    for (int i = 0; i < anchor_count; i++) anchor_y[i] = -1;
    if (w < 80) w = 80;
    {
        int endy = 0;
        for (int c = nodes[root_node].first; c >= 0; c = nodes[c].next) {
            if (nodes[c].is_text) {
                struct Flow f;
                f.x0 = 8; f.width = w - 16; f.x = 0; f.y = endy; f.line_h = 0;
                f.align = 0; f.pre = 0; f.space_pending = 0; f.has = 0;
                flow_add_text(&f, nodes[c].text_off, nodes[c].text_len, &root_st, -1);
                flow_flush(&f);
                endy = f.y;
            } else {
                endy = layout_block(c, 0, endy, w, &root_st, -1, -1);
            }
        }
        page_height = endy + 8;
    }
    content_view_h = ch - TOOLBAR_H - STATUS_H;
    if (content_view_h < 16) content_view_h = 16;
    if (scroll_y > page_height - content_view_h) {
        scroll_y = page_height - content_view_h;
        if (scroll_y < 0) scroll_y = 0;
    }
    if (scroll_y < 0) scroll_y = 0;
}

/* ─── Отрисовка окна ───────────────────────────────────────────────────── */
static int clip_x0, clip_y0, clip_x1, clip_y1;

static void set_clip(int x0, int y0, int x1, int y1) {
    clip_x0 = x0; clip_y0 = y0; clip_x1 = x1; clip_y1 = y1;
}
static void bpx(int x, int y, unsigned int c) {
    if (x < clip_x0 || y < clip_y0 || x >= clip_x1 || y >= clip_y1 ||
        x < 0 || y < 0 || x >= cw || y >= ch || !surf.px)
        return;
    surf.px[(unsigned)y * (unsigned)surf.stride + (unsigned)x] = c;
}
static void bfill(int x, int y, int w, int h, unsigned int c) {
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < clip_x0) x0 = clip_x0;
    if (y0 < clip_y0) y0 = clip_y0;
    if (x1 > clip_x1) x1 = clip_x1;
    if (y1 > clip_y1) y1 = clip_y1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > cw) x1 = cw;
    if (y1 > ch) y1 = ch;
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++)
            surf.px[(unsigned)yy * (unsigned)surf.stride + (unsigned)xx] = c;
}
static void bbevel_out(int x, int y, int w, int h) {
    bfill(x, y, w, 1, 0xFFFFFF);
    bfill(x, y, 1, h, 0xFFFFFF);
    bfill(x, y + h - 1, w, 1, 0x404040);
    bfill(x + w - 1, y, 1, h, 0x404040);
    bfill(x + 1, y + 1, w - 2, 1, 0xDFDFDF);
    bfill(x + 1, y + 1, 1, h - 2, 0xDFDFDF);
    bfill(x + 1, y + h - 2, w - 2, 1, 0x808080);
    bfill(x + w - 2, y + 1, 1, h - 2, 0x808080);
}
static void bbevel_in(int x, int y, int w, int h) {
    bfill(x, y, w, 1, 0x808080);
    bfill(x, y, 1, h, 0x808080);
    bfill(x, y + h - 1, w, 1, 0xFFFFFF);
    bfill(x + w - 1, y, 1, h, 0xFFFFFF);
    bfill(x + 1, y + 1, w - 2, 1, 0x404040);
    bfill(x + 1, y + 1, 1, h - 2, 0x404040);
    bfill(x + 1, y + h - 2, w - 2, 1, 0xDFDFDF);
    bfill(x + w - 2, y + 1, 1, h - 2, 0xDFDFDF);
}
static void draw_glyph(int x, int y, unsigned char ch, unsigned int fg,
                       unsigned int bg, int scale, int bold, int italic,
                       int underline, int strike) {
    if (scale < 1) scale = 1;
    if (bg != TRANSPARENT)
        bfill(x, y, 8 * scale, 16 * scale, bg);
    if (ch == 0) ch = ' ';
    for (int row = 0; row < 16; row++) {
        unsigned char bits = gfx_font_ready ? gfx_font[(unsigned)ch * 16 + (unsigned)row] : 0;
        int shift = italic ? (15 - row) / 5 : 0;
        for (int col = 0; col < 8; col++) {
            if (!((bits >> (7 - col)) & 1)) continue;
            for (int sy = 0; sy < scale; sy++)
                for (int sx = 0; sx < scale; sx++) {
                    int px = x + col * scale + sx + shift;
                    int py = y + row * scale + sy;
                    bpx(px, py, fg);
                    if (bold) bpx(px + 1, py, fg);
                }
        }
    }
    if (underline)
        bfill(x, y + 16 * scale - 2, 8 * scale, scale, fg);
    if (strike)
        bfill(x, y + 8 * scale - 1, 8 * scale, scale, fg);
}
static void draw_str_clip(int x, int y, const char *s, int len, unsigned int fg,
                          unsigned int bg, int scale, int bold, int italic,
                          int underline, int maxw) {
    int cwch = 8 * scale;
    for (int i = 0; i < len; i++) {
        int dx = i * cwch;
        if (dx + cwch + 1 > maxw) break;
        draw_glyph(x + dx, y, (unsigned char)s[i], fg, bg, scale, bold, italic, underline, 0);
    }
}
static void draw_btn(int x, int y, int w, int h, const char *label, int pressed) {
    bfill(x, y, w, h, 0xC0C0C0);
    if (pressed) bbevel_in(x, y, w, h); else bbevel_out(x, y, w, h);
    {
        int l = slen(label);
        draw_str_clip(x + (w - l * 8) / 2 + (pressed ? 1 : 0),
                      y + (h - 16) / 2 + (pressed ? 1 : 0),
                      label, l, 0x000000, 0xC0C0C0, 1, 0, 0, 0, w);
    }
}

static void draw_image_op(const struct Op *o, int sy) {
    struct ImageSlot *s;
    int dy0, dy1, dx0, dx1;
    if (o->image_id < 0 || o->image_id >= image_count) return;
    s = &images[o->image_id];
    if (!s->used || !s->ok) {
        bfill(o->x, sy, o->w, o->h, 0xE0E0E0);
        bfill(o->x, sy, o->w, 1, 0x808080);
        bfill(o->x, sy + o->h - 1, o->w, 1, 0x808080);
        bfill(o->x, sy, 1, o->h, 0x808080);
        bfill(o->x + o->w - 1, sy, 1, o->h, 0x808080);
        draw_glyph(o->x + 2, sy + 2, '?', 0x000000, TRANSPARENT, 1, 0, 0, 0, 0);
        return;
    }
    dy0 = sy; if (dy0 < clip_y0) dy0 = clip_y0;
    dy1 = sy + o->h; if (dy1 > clip_y1) dy1 = clip_y1;
    dx0 = o->x; if (dx0 < clip_x0) dx0 = clip_x0;
    dx1 = o->x + o->w; if (dx1 > clip_x1) dx1 = clip_x1;
    for (int py = dy0; py < dy1; py++) {
        int yy = py - sy;
        int iy = (o->h > 0) ? yy * s->img.height / o->h : 0;
        for (int px = dx0; px < dx1; px++) {
            int xx = px - o->x;
            int ix = (o->w > 0) ? xx * s->img.width / o->w : 0;
            unsigned char r = 0, g = 0, b = 0, a = 255;
            image_get_rgb(&s->img, ix, iy, &r, &g, &b, &a);
            {
                unsigned int c;
                if (a != 255) {
                    unsigned int old = surf.px[(unsigned)py * (unsigned)surf.stride + (unsigned)px];
                    unsigned int orr = (old >> 16) & 255, og = (old >> 8) & 255, ob = old & 255;
                    r = (unsigned char)((r * a + orr * (255 - a)) / 255);
                    g = (unsigned char)((g * a + og * (255 - a)) / 255);
                    b = (unsigned char)((b * a + ob * (255 - a)) / 255);
                }
                c = ((unsigned int)r << 16) | ((unsigned int)g << 8) | b;
                bpx(px, py, c);
            }
        }
    }
}

static void draw_field(int fid, int x, int y) {
    struct Field *f = &fields[fid];
    unsigned int fg = 0x000000, bg = 0xFFFFFF;
    if (f->type == FLD_HIDDEN) return;
    if (f->type == FLD_CHECKBOX || f->type == FLD_RADIO) {
        bfill(x, y + 1, 14, 14, bg);
        bfill(x, y + 1, 14, 1, 0x808080);
        bfill(x, y + 1, 1, 14, 0x808080);
        bfill(x, y + 14, 14, 1, 0xDFDFDF);
        bfill(x + 13, y + 1, 1, 14, 0xDFDFDF);
        if (f->checked) {
            if (f->type == FLD_CHECKBOX)
                draw_glyph(x + 3, y, 'x', fg, TRANSPARENT, 1, 1, 0, 0, 0);
            else
                draw_glyph(x + 3, y, 'o', fg, TRANSPARENT, 1, 1, 0, 0, 0);
        }
        return;
    }
    if (f->type == FLD_SUBMIT || f->type == FLD_RESET || f->type == FLD_BUTTON) {
        bfill(x, y + 1, f->w, f->h - 2, 0xC0C0C0);
        bbevel_out(x, y + 1, f->w, f->h - 2);
        {
            int l = f->len;
            draw_str_clip(x + (f->w - l * 8) / 2, y + (f->h - 16) / 2,
                          f->value, l, 0x000000, 0xC0C0C0, 1, 0, 0, 0, f->w - 4);
        }
        return;
    }
    if (f->type == FLD_SELECT) {
        bfill(x, y + 1, f->w, f->h - 2, bg);
        bbevel_in(x, y + 1, f->w, f->h - 2);
        draw_str_clip(x + 5, y + (f->h - 16) / 2, f->value, f->len, fg, TRANSPARENT,
                      1, 0, 0, 0, f->w - 26);
        draw_glyph(x + f->w - 16, y + (f->h - 16) / 2, 'v', fg, TRANSPARENT, 1, 1, 0, 0, 0);
        return;
    }
    if (f->type == FLD_TEXTAREA) {
        int cols = (f->w - 10) / 8;
        int row = 0, col = 0;
        if (cols < 1) cols = 1;
        bfill(x, y, f->w, f->h, bg);
        bbevel_in(x, y, f->w, f->h);
        for (int i = 0; i < f->len && row * 16 + 18 < f->h; i++) {
            unsigned char ch = (unsigned char)f->value[i];
            if (ch == '\n') { row++; col = 0; continue; }
            if (ch == '\r') continue;
            if (col >= cols) { col = 0; row++; }
            draw_glyph(x + 4 + col * 8, y + 4 + row * 16, ch, fg, TRANSPARENT, 1, 0, 0, 0, 0);
            col++;
        }
        if (focused_field == fid && focused) {
            int cx = (f->cursor <= f->len) ? f->cursor : f->len;
            int pr = 0, pc = 0;
            for (int i = 0; i < cx; i++) {
                unsigned char ch = (unsigned char)f->value[i];
                if (ch == '\n') { pr++; pc = 0; continue; }
                if (ch == '\r') continue;
                pc++;
                if (pc >= cols) { pc = 0; pr++; }
            }
            bfill(x + 4 + pc * 8, y + 4 + pr * 16, 2, 15, 0x000000);
        }
        return;
    }
    /* text/password/file */
    bfill(x, y + 1, f->w, f->h - 2, bg);
    bbevel_in(x, y + 1, f->w, f->h - 2);
    {
        int maxc = (f->w - 10) / 8;
        int start = 0;
        if (f->cursor > maxc) start = f->cursor - maxc;
        for (int i = start; i < f->len && i < start + maxc; i++) {
            char ch = f->type == FLD_PASSWORD ? '*' : f->value[i];
            draw_glyph(x + 5 + (i - start) * 8, y + (f->h - 16) / 2, (unsigned char)ch,
                       fg, TRANSPARENT, 1, 0, 0, 0, 0);
        }
        if (focused_field == fid && focused) {
            int cc = f->cursor - start;
            if (cc < 0) cc = 0;
            if (cc > maxc) cc = maxc;
            bfill(x + 5 + cc * 8, y + (f->h - 16) / 2, 2, 15, 0x000000);
        }
    }
}

static void draw_menu_overlay(void);
static void draw_save_dialog(void);

static void render_window(void) {
    int content_y0 = TOOLBAR_H;
    int content_y1 = TOOLBAR_H + content_view_h;
    if (!surf.px) return;
    /* Фон и панель навигации. */
    set_clip(0, 0, cw, ch);
    bfill(0, 0, cw, ch, 0xC0C0C0);
    bfill(0, 0, cw, TOOLBAR_H, 0xC0C0C0);
    bfill(0, TOOLBAR_H - 1, cw, 1, 0x808080);
    btn_w = 60; btn_h = 22; btn_y = 6;
    btn_back_x = 4;
    btn_fwd_x = btn_back_x + btn_w + 4;
    btn_reload_x = btn_fwd_x + btn_w + 4;
    btn_home_x = btn_reload_x + btn_w + 4;
    addr_x = btn_home_x + btn_w + 8;
    addr_y = 6;
    addr_h = 22;
    addr_w = cw - addr_x - 8;
    if (addr_w < 80) addr_w = 80;
    draw_btn(btn_back_x, btn_y, btn_w, btn_h, "Back", 0);
    draw_btn(btn_fwd_x, btn_y, btn_w, btn_h, "Forward", 0);
    draw_btn(btn_reload_x, btn_y, btn_w, btn_h, "Reload", 0);
    draw_btn(btn_home_x, btn_y, btn_w, btn_h, "Home", 0);
    bfill(addr_x, addr_y, addr_w, addr_h, 0xFFFFFF);
    bbevel_in(addr_x, addr_y, addr_w, addr_h);
    {
        int maxc = (addr_w - 10) / 8;
        int start = 0, i;
        if (addr_cursor > maxc) start = addr_cursor - maxc;
        if (addr_focused && addr_sel_all && focused && addr_len > 0 && i < addr_len + 1) {
            int endc = start + maxc;
            if (endc > addr_len) endc = addr_len;
            if (endc > start)
                bfill(addr_x + 5 + (start - start) * 8, addr_y + 3,
                      (endc - start) * 8, 15, 0x2A5DB0);
        }
        for (i = start; i < addr_len && i < start + maxc; i++)
            draw_glyph(addr_x + 5 + (i - start) * 8, addr_y + 3, (unsigned char)addr_buf[i],
                       (addr_focused && addr_sel_all && focused) ? 0xFFFFFF : 0x000000,
                       (addr_focused && addr_sel_all && focused) ? 0x2A5DB0 : TRANSPARENT,
                       1, 0, 0, 0, 0);
        if (addr_focused && focused && !addr_sel_all) {
            int cc = addr_cursor - start;
            if (cc < 0) cc = 0;
            if (cc > maxc) cc = maxc;
            bfill(addr_x + 5 + cc * 8, addr_y + 3, 2, 15, 0x000000);
        }
    }
    /* Страница. */
    set_clip(0, content_y0, cw - SCROLLBAR_W, content_y1);
    bfill(0, content_y0, cw - SCROLLBAR_W, content_view_h, 0xFFFFFF);
    for (int i = 0; i < op_count; i++) {
        struct Op *o = &ops[i];
        int sy = content_y0 + o->y - scroll_y;
        if (sy + o->h <= content_y0 || sy >= content_y1) continue;
        if (o->type == OP_RECT) {
            bfill(o->x, sy, o->w, o->h, o->color);
        } else if (o->type == OP_TEXT) {
            int sc = o->scale ? o->scale : 1;
            for (int k = 0; k < o->text_len; k++) {
                int gx = o->x + k * 8 * sc;
                if (gx + 8 * sc + 1 <= clip_x0 || gx >= clip_x1) continue;
                if (sy + 16 * sc <= clip_y0 || sy >= clip_y1) continue;
                draw_glyph(gx, sy, (unsigned char)text_pool[o->text_off + k],
                           o->color, o->bg, sc, o->bold, o->italic,
                           o->underline, o->strike);
            }
        } else if (o->type == OP_IMAGE) {
            draw_image_op(o, sy);
        }
    }
    set_clip(0, content_y0, cw - SCROLLBAR_W, content_y1);
    for (int i = 0; i < field_count; i++) {
        struct Field *f = &fields[i];
        int sy;
        if (f->type == FLD_HIDDEN || f->w <= 0 || f->h <= 0 || f->x < -5000) continue;
        sy = content_y0 + f->y - scroll_y;
        if (sy + f->h <= content_y0 || sy >= content_y1) continue;
        if (f->x >= cw - SCROLLBAR_W) continue;
        draw_field(i, f->x, sy);
    }
    /* Скроллбар. */
    set_clip(cw - SCROLLBAR_W, content_y0, cw, content_y1);
    bfill(cw - SCROLLBAR_W, content_y0, SCROLLBAR_W, content_view_h, 0xC0C0C0);
    bfill(cw - SCROLLBAR_W, content_y0, 1, content_view_h, 0x808080);
    if (page_height > content_view_h) {
        int th = content_view_h * content_view_h / page_height;
        int ty;
        if (th < 18) th = 18;
        if (th > content_view_h) th = content_view_h;
        ty = content_y0 + (content_view_h - th) * scroll_y / (page_height - content_view_h);
        bfill(cw - SCROLLBAR_W + 2, ty, SCROLLBAR_W - 4, th, 0xC0C0C0);
        bbevel_out(cw - SCROLLBAR_W + 2, ty, SCROLLBAR_W - 4, th);
    }
    /* Статусная строка. */
    set_clip(0, ch - STATUS_H, cw, ch);
    bfill(0, ch - STATUS_H, cw, STATUS_H, 0xC0C0C0);
    bfill(0, ch - STATUS_H, cw, 1, 0xFFFFFF);
    {
        const char *msg = hover_url[0] ? hover_url : (status_msg[0] ? status_msg : current_url);
        int l = slen(msg);
        draw_str_clip(6, ch - STATUS_H + 2, msg, l, 0x000000, 0xC0C0C0, 1, 0, 0, 0, cw - 12);
    }
    set_clip(0, 0, cw, ch);
    if (menu_open) draw_menu_overlay();
    if (prompt_action) draw_save_dialog();
    win->dirty++;
    win->dmg_x = 0; win->dmg_y = 0; win->dmg_w = 0; win->dmg_h = 0;
}

/* ─── Загрузка страниц ─────────────────────────────────────────────────── */
static int bytes_contains_ci(const unsigned char *b, int n, const char *needle) {
    return mem_find_ci(b, n, needle) >= 0;
}
static void detect_charset(const char *ctype) {
    page_cp1251 = 0;
    if (ctype && (bytes_contains_ci((const unsigned char *)ctype, slen(ctype), "1251")))
        page_cp1251 = 1;
    if (!page_cp1251) {
        int scan = html_len < 2048 ? html_len : 2048;
        if (bytes_contains_ci(html_buf, scan, "1251")) page_cp1251 = 1;
    }
}
static void update_window_title(void) {
    char t[32];
    int i = 0, k = 0;
    scopy(t, sizeof(t), "Browser");
    k = slen(t);
    if (doc_title[0]) { t[k++] = ' '; t[k++] = '-'; t[k++] = ' '; }
    for (i = 0; doc_title[i] && k < 31; i++) t[k++] = doc_title[i];
    if (k == 0) { scopy(t, sizeof(t), "Browser"); k = slen(t); }
    t[k] = 0;
    for (i = 0; i < 31 && t[i]; i++) win->title[i] = t[i];
    win->title[i] = 0;
    win->dirty++;
}
static void finish_page(const char *url, const char *ctype, const char *frag, int push_hist) {
    int ai;
    addr_sel_all = 0;
    reset_images();
    text_used = 0;
    css_len = 0;
    css_text[0] = 0;
    rule_count = 0;
    for (int i = 0; i < RULE_BUCKETS; i++) rule_bucket_head[i] = -1;
    page_cp1251 = 0;
    doc_title[0] = 0;
    scopy(current_url, sizeof(current_url), url);
    scopy(doc_base, sizeof(doc_base), url);
    if (push_hist) {
        if (hist_pos + 1 < hist_count) hist_count = hist_pos + 1;
        if (hist_count >= MAX_HIST) {
            for (int i = 1; i < MAX_HIST; i++) scopy(hist[i - 1], URL_CAP, hist[i]);
            hist_count = MAX_HIST - 1;
        }
        scopy(hist[hist_count], URL_CAP, url);
        hist_count++;
        hist_pos = hist_count - 1;
    }
    detect_charset(ctype);
    parse_html();
    cache_node_attrs();
    parse_css_rules();
    prepass_nodes();
    layout_page();
    scroll_y = 0;
    if (frag && frag[0]) {
        ai = anchor_index(frag);
        if (ai >= 0 && anchor_y[ai] >= 0) scroll_y = anchor_y[ai] - 8;
    }
    if (scroll_y > page_height - content_view_h) scroll_y = page_height - content_view_h;
    if (scroll_y < 0) scroll_y = 0;
    if (slen(current_url) < URL_CAP - 1 && !str_ieq(current_url, "about:home")) {
        scopy(addr_buf, sizeof(addr_buf), current_url);
        addr_len = slen(addr_buf);
        addr_cursor = addr_len;
    } else if (str_ieq(current_url, "about:home")) {
        addr_buf[0] = 0;
        addr_len = 0;
        addr_cursor = 0;
    }
    status_msg[0] = 0;
    hover_url[0] = 0;
    update_window_title();
}

static void load_builtin(const char *html, const char *url) {
    html_len = slen(html);
    if (html_len > PAGE_CAP - 1) html_len = PAGE_CAP - 1;
    for (int i = 0; i < html_len; i++) html_buf[i] = (unsigned char)html[i];
    finish_page(url, "text/html; charset=utf-8", "", 1);
    if (str_ieq(url, "about:home")) {
        for (int i = 0; i < field_count; i++) {
            if (fields[i].type == FLD_TEXT) {
                addr_focused = 0;
                focused_field = i;
                fields[i].cursor = fields[i].len;
                break;
            }
        }
    }
}

static const char *HOME_HTML =
"<!DOCTYPE html><html><head><title>VitaminOS Search</title><style>"
"body{background-color:#EDF2F8;color:#1F2933;margin:16px}"
"h1{color:#174EA6;font-size:36px;margin-top:18px;margin-bottom:4px}"
".sub{color:#52606D;margin-top:0}"
".card{background-color:#FFFFFF;border:2px solid #174EA6;padding:16px;margin:14px 0}"
".links{background-color:#FFFFFF;border:1px solid #9AA5B1;padding:12px;margin:12px 0}"
"a{color:#174EA6}"
"input{background-color:#FFFFFF}"
"</style></head><body>"
"<div style=\"text-align:center\">"
"<h1>VitaminOS Search</h1>"
"<p class=\"sub\">Search the web</p>"
"<div class=\"card\"><form action=\"https://www.bing.com/search\" method=\"get\">"
"<input type=\"hidden\" name=\"ensearch\" value=\"1\">"
"<p><input type=\"text\" name=\"q\" size=\"42\"> "
"<input type=\"submit\" value=\"Search\"></p>"
"</form></div>"
"<p>Type a query above and press Enter, or enter a URL in the address bar.</p>"
"</div>"
"<div class=\"links\">"
"<p>Quick links: <a href=\"https://example.com/\">Example</a> | "
"<a href=\"https://en.wikipedia.org/\">Wikipedia</a> | "
"<a href=\"https://old.reddit.com/\">old.reddit.com</a> | "
"<a href=\"https://news.ycombinator.com/\">Hacker News</a></p>"
"<p>Browser supports HTML/CSS, images, forms, HTTP/HTTPS and local files.</p>"
"</div>"
"</body></html>";

static void show_error_page(const char *url, const char *msg) {
    char page[512];
    scopy(page, sizeof(page), "<html><body><h2>Cannot load page</h2><p>");
    sappend(page, sizeof(page), msg);
    sappend(page, sizeof(page), "</p><p>");
    sappend(page, sizeof(page), url);
    sappend(page, sizeof(page), "</p></body></html>");
    html_len = slen(page);
    for (int i = 0; i < html_len; i++) html_buf[i] = (unsigned char)page[i];
    finish_page("about:error", "text/html; charset=utf-8", "", 0);
    scopy(status_msg, sizeof(status_msg), msg);
    hover_url[0] = 0;
}

static void navigate_abs(const char *url_in, const char *frag_in, int push_hist,
                         const char *post_body) {
    char url[URL_CAP], next[URL_CAP], ctype[96], location[URL_CAP], err[96];
    char frag[64];
    int status = 0, post_len = post_body ? slen(post_body) : 0;
    const char *body = post_body;
    scopy(url, sizeof(url), url_in);
    url_get_frag(url, frag, sizeof(frag));
    url_strip_frag(url, url, sizeof(url));
    unwrap_bing_url(url, sizeof(url));
    if (frag_in && frag_in[0]) scopy(frag, sizeof(frag), frag_in);
    if (str_ieq(url, "about:home")) {
        load_builtin(HOME_HTML, "about:home");
        return;
    }
    {
    int hop = 0, tries = 0;
    while (hop < 6) {
        int len = 0;
        if (!fetch_url(url, html_buf, PAGE_CAP, &len, ctype, sizeof(ctype),
                       location, sizeof(location), &status, body, post_len,
                       err, sizeof(err))) {
            show_error_page(url, err[0] ? err : "network error");
            return;
        }
        html_len = len;
        if ((status == 301 || status == 302 || status == 303 || status == 307 ||
             status == 308) && location[0]) {
            if (!resolve_url(url, location, next, sizeof(next))) break;
            scopy(url, sizeof(url), next);
            unwrap_bing_url(url, sizeof(url));
            url_get_frag(url, frag, sizeof(frag));
            url_strip_frag(url, url, sizeof(url));
            if (status == 303 || status == 302 || status == 301) { body = NULL; post_len = 0; }
            hop++;
            continue;
        }
        /* Bing иногда отдаёт пустую выдачу (class="b_no") — повторяем запрос. */
        if (tries < 4 && mem_find_ci((const unsigned char *)url, slen(url), "bing.com/search") >= 0 &&
            mem_find_ci(html_buf, html_len, "class=\"b_no\"") >= 0) {
            tries++;
            abi_sleep(abi_ticks() + 80);
            continue;
        }
        break;
    }
    }
    if (ctype[0] && bytes_contains_ci((const unsigned char *)ctype, slen(ctype), "image/")) {
        char page[URL_CAP + 128];
        scopy(page, sizeof(page), "<html><body><img src=\"");
        sappend(page, sizeof(page), url);
        sappend(page, sizeof(page), "\"></body></html>");
        html_len = slen(page);
        for (int i = 0; i < html_len; i++) html_buf[i] = (unsigned char)page[i];
        ctype[0] = 0;
        page_cp1251 = 0;
    }
    finish_page(url, ctype, frag, push_hist);
}

/* ─── Контекстное меню и диалог сохранения ─────────────────────────────── */
enum {
    BR_M_BACK = 1, BR_M_FWD, BR_M_RELOAD, BR_M_HOME,
    BR_M_OPEN_LINK, BR_M_COPY_LINK, BR_M_SAVE_LINK,
    BR_M_SAVE_IMAGE, BR_M_COPY_IMAGE,
    BR_M_COPY_ADDR, BR_M_SAVE_PAGE, BR_M_CLOSE
};

struct br_menu_item {
    const char *label;
    int action;
};

static const struct br_menu_item br_menu_items[] = {
    { "Back", BR_M_BACK },
    { "Forward", BR_M_FWD },
    { "Reload", BR_M_RELOAD },
    { "Home", BR_M_HOME },
    { "-", 0 },
    { "Open Link", BR_M_OPEN_LINK },
    { "Copy Link Address", BR_M_COPY_LINK },
    { "Save Link As...", BR_M_SAVE_LINK },
    { "Save Image As...", BR_M_SAVE_IMAGE },
    { "Copy Image Address", BR_M_COPY_IMAGE },
    { "-", 0 },
    { "Copy Page Address", BR_M_COPY_ADDR },
    { "Save Page As...", BR_M_SAVE_PAGE },
    { "-", 0 },
    { "Close Window", BR_M_CLOSE },
};
#define BR_MENU_COUNT ((int)(sizeof(br_menu_items) / sizeof(br_menu_items[0])))

static void reload_current(void);
static void scroll_clamp(void);
static void menu_activate(int idx);

/* Находит картинку под точкой клика в координатах клиентской области. */
static int image_at(int mx, int my) {
    int py = my - TOOLBAR_H + scroll_y;
    for (int i = op_count - 1; i >= 0; i--) {
        const struct Op *o = &ops[i];
        if (o->type == OP_IMAGE && o->image_id >= 0 && o->image_id < image_count &&
            mx >= o->x && mx < o->x + o->w && py >= o->y && py < o->y + o->h)
            return o->image_id;
    }
    return -1;
}

static int menu_item_enabled(int idx) {
    int act;
    if (idx < 0 || idx >= BR_MENU_COUNT) return 0;
    act = br_menu_items[idx].action;
    if (act == 0) return 0;
    if (act == BR_M_BACK) return hist_pos > 0;
    if (act == BR_M_FWD) return hist_pos + 1 < hist_count;
    if (act == BR_M_OPEN_LINK || act == BR_M_COPY_LINK || act == BR_M_SAVE_LINK)
        return ctx_link >= 0 && ctx_link < link_count && links[ctx_link].url[0];
    if (act == BR_M_SAVE_IMAGE || act == BR_M_COPY_IMAGE)
        return ctx_image >= 0 && ctx_image < image_count &&
               images[ctx_image].ok && images[ctx_image].url[0];
    if (act == BR_M_SAVE_PAGE) return html_len > 0;
    return 1;
}

static int menu_height(void) {
    int h = BR_MENU_PAD * 2;
    for (int i = 0; i < BR_MENU_COUNT; i++)
        h += br_menu_items[i].action ? BR_MENU_ITEM_H : BR_MENU_SEP_H;
    return h;
}

static int menu_hit(int x, int y) {
    int iy = menu_y + BR_MENU_PAD;
    if (x < menu_x || x >= menu_x + BR_MENU_W) return -1;
    for (int i = 0; i < BR_MENU_COUNT; i++) {
        int ih = br_menu_items[i].action ? BR_MENU_ITEM_H : BR_MENU_SEP_H;
        if (y >= iy && y < iy + ih)
            return br_menu_items[i].action ? i : -1;
        iy += ih;
    }
    return -1;
}

static void menu_close(void) {
    if (!menu_open) return;
    menu_open = 0;
    menu_sel = -1;
    need_render = 1;
}

static void menu_open_at(int x, int y) {
    int mh = menu_height();
    int maxx = cw - BR_MENU_W - 4;
    int maxy = ch - mh - 4;
    if (maxx < 4) maxx = 4;
    if (maxy < 4) maxy = 4;
    if (x < 4) x = 4;
    if (x > maxx) x = maxx;
    if (y < 4) y = 4;
    if (y > maxy) y = maxy;
    menu_x = x; menu_y = y; menu_sel = -1; menu_open = 1;
    need_render = 1;
}

static void draw_menu_overlay(void) {
    int mh = menu_height();
    int x = menu_x, y = menu_y;
    int iy = y + BR_MENU_PAD;
    set_clip(0, 0, cw, ch);
    bfill(x + 3, y + 3, BR_MENU_W, mh, 0x808080);
    bfill(x, y, BR_MENU_W, mh, 0xC0C0C0);
    bbevel_out(x, y, BR_MENU_W, mh);
    for (int i = 0; i < BR_MENU_COUNT; i++) {
        int act = br_menu_items[i].action;
        if (act == 0) {
            int sy = iy + BR_MENU_SEP_H / 2;
            bfill(x + 8, sy, BR_MENU_W - 16, 1, 0x808080);
            bfill(x + 8, sy + 1, BR_MENU_W - 16, 1, 0xFFFFFF);
            iy += BR_MENU_SEP_H;
            continue;
        }
        if (i == menu_sel && menu_item_enabled(i)) {
            bfill(x + 2, iy, BR_MENU_W - 4, BR_MENU_ITEM_H, 0x000080);
            draw_str_clip(x + 10, iy + 2, br_menu_items[i].label,
                          slen(br_menu_items[i].label), 0xFFFFFF, 0x000080,
                          1, 0, 0, 0, BR_MENU_W - 20);
        } else {
            draw_str_clip(x + 10, iy + 2, br_menu_items[i].label,
                          slen(br_menu_items[i].label),
                          menu_item_enabled(i) ? 0x000000 : 0x808080,
                          0xC0C0C0, 1, 0, 0, 0, BR_MENU_W - 20);
        }
        iy += BR_MENU_ITEM_H;
    }
}

static void menu_move(int delta) {
    int n = BR_MENU_COUNT;
    int i = menu_sel;
    int guard = 0;
    if (menu_sel < 0) i = delta > 0 ? -1 : n;
    while (guard++ <= n) {
        i += delta;
        if (i < 0) i = n - 1;
        if (i >= n) i = 0;
        if (menu_item_enabled(i)) {
            if (menu_sel != i) { menu_sel = i; need_render = 1; }
            return;
        }
    }
}

/* Домашний каталог текущего пользователя для пути по умолчанию. */
static void home_prefix(char *out, int cap) {
    char user[64];
    out[0] = 0;
    if (abi_getuid() != 0 && abi_whoami(user, sizeof(user)) > 0 && user[0]) {
        scopy(out, cap, "/home/");
        sappend(out, cap, user);
    } else {
        scopy(out, cap, "/root");
    }
}

/* Имя файла по умолчанию из URL (без query/fragment), с запасным именем. */
static void default_save_path(char *out, int cap, const char *url,
                              const char *fallback) {
    char home[128], name[64];
    int i = 0, n = 0, last_slash = -1;
    home_prefix(home, sizeof(home));
    while (url[i] && url[i] != '?' && url[i] != '#') i++;
    for (int k = 0; k < i; k++)
        if (url[k] == '/') last_slash = k;
    for (int k = last_slash + 1; k < i && n < (int)sizeof(name) - 1; k++) {
        char c = url[k];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
            name[n++] = c;
    }
    name[n] = 0;
    if (name[0] == 0 || (name[0] == '.' && name[1] == 0))
        scopy(name, sizeof(name), fallback);
    scopy(out, cap, home);
    sappend(out, cap, "/");
    sappend(out, cap, name);
}

static void prompt_begin(int action, const char *title, const char *url,
                         const char *fallback) {
    prompt_action = action;
    scopy(prompt_title, sizeof(prompt_title), title);
    scopy(prompt_url, sizeof(prompt_url), url);
    default_save_path(prompt_buf, sizeof(prompt_buf), url, fallback);
    prompt_len = slen(prompt_buf);
    prompt_cursor = prompt_len;
    prompt_sel_all = 0;
    prompt_err[0] = 0;
    need_render = 1;
}

static void draw_save_dialog(void) {
    int dw = cw - 60, dh = 126;
    int dx, dy, bx, by, bw, bh, maxc, start, i;
    if (dw > 460) dw = 460;
    if (dw < 240) dw = cw - 16;
    if (dw < 180) dw = cw;
    dx = (cw - dw) / 2;
    dy = (ch - dh) / 2;
    if (dy < TOOLBAR_H + 4) dy = TOOLBAR_H + 4;
    set_clip(0, 0, cw, ch);
    bfill(dx + 3, dy + 3, dw, dh, 0x808080);
    bfill(dx, dy, dw, dh, 0xC0C0C0);
    bbevel_out(dx, dy, dw, dh);
    bfill(dx + 2, dy + 2, dw - 4, 20, 0x000080);
    draw_str_clip(dx + 8, dy + 4, prompt_title, slen(prompt_title),
                  0xFFFFFF, 0x000080, 1, 1, 0, 0, dw - 16);
    draw_str_clip(dx + 12, dy + 32, "Save to path:", 13,
                  0x000000, 0xC0C0C0, 1, 0, 0, 0, dw - 24);
    bx = dx + 12; by = dy + 52; bw = dw - 24; bh = 22;
    bfill(bx, by, bw, bh, 0xFFFFFF);
    bbevel_in(bx, by, bw, bh);
    maxc = (bw - 10) / 8;
    if (maxc < 1) maxc = 1;
    start = prompt_cursor > maxc ? prompt_cursor - maxc : 0;
    for (i = start; i < prompt_len && i < start + maxc; i++)
        draw_glyph(bx + 5 + (i - start) * 8, by + 3,
                   (unsigned char)prompt_buf[i], 0x000000, 0xFFFFFF,
                   1, 0, 0, 0, 0);
    if (prompt_cursor >= start && prompt_cursor <= start + maxc)
        bfill(bx + 5 + (prompt_cursor - start) * 8, by + 3, 2, 16, 0x000000);
    if (prompt_err[0])
        draw_str_clip(dx + 12, dy + 80, prompt_err, slen(prompt_err),
                      0x800000, 0xC0C0C0, 1, 0, 0, 0, dw - 24);
    draw_str_clip(dx + 12, dy + dh - 18, "Enter = Save   Esc = Cancel", 27,
                  0x404040, 0xC0C0C0, 1, 0, 0, 0, dw - 24);
}

static void do_save_prompt(void) {
    char full[PATH_CAP], ctype[96], loc[URL_CAP], err[96];
    unsigned char *buf;
    int cap, len = 0, status = 0;
    if (prompt_len <= 0) {
        scopy(prompt_err, sizeof(prompt_err), "Enter a path");
        need_render = 1;
        return;
    }
    if (prompt_buf[0] == '/') {
        scopy(full, sizeof(full), prompt_buf);
    } else {
        home_prefix(full, sizeof(full));
        sappend(full, sizeof(full), "/");
        sappend(full, sizeof(full), prompt_buf);
    }
    if (prompt_action == BR_M_SAVE_PAGE) {
        buf = html_buf;
        cap = PAGE_CAP;
        len = html_len;
    } else {
        if (!fetch_url(prompt_url, img_buf, IMG_CAP, &len, ctype, sizeof(ctype),
                       loc, sizeof(loc), &status, NULL, 0, err, sizeof(err))) {
            scopy(prompt_err, sizeof(prompt_err), err[0] ? err : "download failed");
            need_render = 1;
            return;
        }
        buf = img_buf;
        cap = IMG_CAP;
    }
    if (len <= 0 || len > cap) {
        scopy(prompt_err, sizeof(prompt_err), "nothing to save");
        need_render = 1;
        return;
    }
    if (abi_vfs_write(full, buf, (unsigned int)len) != 0) {
        scopy(prompt_err, sizeof(prompt_err), "cannot write file");
        need_render = 1;
        return;
    }
    prompt_action = 0;
    scopy(status_msg, sizeof(status_msg), "Saved to ");
    sappend(status_msg, sizeof(status_msg), full);
    need_render = 1;
}

static void handle_prompt_key(unsigned int sc) {
    unsigned int base = sc & 0x7F;
    if (sc == 0xE0) { e0_state = 1; return; }
    if (sc & 0x80) {
        if (base == 0x2A || base == 0x36) shift_down = 0;
        if (base == 0x1D) ctrl_down = 0;
        e0_state = 0;
        return;
    }
    if (base == 0x2A || base == 0x36) { shift_down = 1; e0_state = 0; return; }
    if (base == 0x1D) { ctrl_down = 1; e0_state = 0; return; }
    if (base == 0x38) { e0_state = 0; return; }
    if (e0_state) {
        e0_state = 0;
        prompt_sel_all = 0;
        if (base == 0x4B && prompt_cursor > 0) prompt_cursor--;
        else if (base == 0x4D && prompt_cursor < prompt_len) prompt_cursor++;
        else if (base == 0x47) prompt_cursor = 0;
        else if (base == 0x4F) prompt_cursor = prompt_len;
        else if (base == 0x53 && prompt_cursor < prompt_len) {
            for (int i = prompt_cursor; i < prompt_len; i++)
                prompt_buf[i] = prompt_buf[i + 1];
            prompt_len--;
            prompt_buf[prompt_len] = 0;
        }
        need_render = 1;
        return;
    }
    if (base == 0x01) { prompt_action = 0; need_render = 1; return; }
    if (base == 0x0E && prompt_cursor > 0) {
        prompt_sel_all = 0;
        for (int i = prompt_cursor - 1; i < prompt_len; i++)
            prompt_buf[i] = prompt_buf[i + 1];
        prompt_cursor--;
        prompt_len--;
        prompt_buf[prompt_len] = 0;
        prompt_err[0] = 0;
        need_render = 1;
        return;
    }
    if (base == 0x1C) { do_save_prompt(); return; }
    if (ctrl_down) {
        char l = gfx_scancode_letter(base);
        if (l == 'a') {
            prompt_len = 0;
            prompt_cursor = 0;
            prompt_buf[0] = 0;
            prompt_sel_all = 1;
            prompt_err[0] = 0;
            need_render = 1;
            return;
        }
        if (l == 'v' && clip_buf[0]) {
            int i = 0;
            if (prompt_sel_all) {
                prompt_len = 0;
                prompt_cursor = 0;
                prompt_buf[0] = 0;
                prompt_sel_all = 0;
            }
            while (clip_buf[i] && prompt_len < PATH_CAP - 2) {
                for (int k = prompt_len; k > prompt_cursor; k--)
                    prompt_buf[k] = prompt_buf[k - 1];
                prompt_buf[prompt_cursor++] = clip_buf[i++];
                prompt_len++;
            }
            prompt_buf[prompt_len] = 0;
            prompt_err[0] = 0;
            need_render = 1;
            return;
        }
    }
    {
        unsigned int cp = abi_kbtranslate_shift(base, shift_down);
        unsigned char b = cp1251_byte(cp);
        if (cp == 0 || b < 0x20 || b == 0x7F) return;
        if (prompt_sel_all) {
            prompt_len = 0;
            prompt_cursor = 0;
            prompt_buf[0] = 0;
            prompt_sel_all = 0;
        }
        if (prompt_len >= PATH_CAP - 2) return;
        for (int i = prompt_len; i > prompt_cursor; i--)
            prompt_buf[i] = prompt_buf[i - 1];
        prompt_buf[prompt_cursor++] = (char)b;
        prompt_len++;
        prompt_buf[prompt_len] = 0;
        prompt_err[0] = 0;
        need_render = 1;
    }
}

static void handle_menu_key(unsigned int sc) {
    unsigned int base = sc & 0x7F;
    if (sc == 0xE0) { e0_state = 1; return; }
    if (sc & 0x80) {
        if (base == 0x2A || base == 0x36) shift_down = 0;
        if (base == 0x1D) ctrl_down = 0;
        e0_state = 0;
        return;
    }
    if (base == 0x2A || base == 0x36) { shift_down = 1; e0_state = 0; return; }
    if (base == 0x1D) { ctrl_down = 1; e0_state = 0; return; }
    if (base == 0x38) { e0_state = 0; return; }
    if (e0_state) {
        e0_state = 0;
        if (base == 0x48) menu_move(-1);
        else if (base == 0x50) menu_move(1);
        return;
    }
    if (base == 0x01 || base == 0x03) { menu_close(); return; }
    if (base == 0x1C) {
        if (menu_sel >= 0 && menu_item_enabled(menu_sel))
            menu_activate(menu_sel);
        return;
    }
    menu_close();
}

static void menu_activate(int idx) {
    int act;
    if (idx < 0 || idx >= BR_MENU_COUNT || !menu_item_enabled(idx)) return;
    act = br_menu_items[idx].action;
    menu_close();
    if (act == BR_M_BACK) {
        if (hist_pos > 0) { hist_pos--; navigate_abs(hist[hist_pos], "", 0, NULL); }
    } else if (act == BR_M_FWD) {
        if (hist_pos + 1 < hist_count) { hist_pos++; navigate_abs(hist[hist_pos], "", 0, NULL); }
    } else if (act == BR_M_RELOAD) {
        reload_current();
    } else if (act == BR_M_HOME) {
        load_builtin(HOME_HTML, "about:home");
    } else if (act == BR_M_OPEN_LINK) {
        struct LinkInfo *li = &links[ctx_link];
        if (li->frag[0] && str_ieq(li->url, current_url)) {
            int ai = anchor_index(li->frag);
            if (ai >= 0 && anchor_y[ai] >= 0) {
                scroll_y = anchor_y[ai] - 8;
                scroll_clamp();
            }
        } else {
            navigate_abs(li->url, li->frag, 1, NULL);
        }
    } else if (act == BR_M_COPY_LINK) {
        scopy(clip_buf, sizeof(clip_buf), links[ctx_link].url);
        scopy(status_msg, sizeof(status_msg), "Link address copied");
    } else if (act == BR_M_COPY_IMAGE) {
        scopy(clip_buf, sizeof(clip_buf), images[ctx_image].url);
        scopy(status_msg, sizeof(status_msg), "Image address copied");
    } else if (act == BR_M_COPY_ADDR) {
        scopy(clip_buf, sizeof(clip_buf), current_url[0] ? current_url : addr_buf);
        scopy(status_msg, sizeof(status_msg), "Page address copied");
    } else if (act == BR_M_SAVE_IMAGE) {
        prompt_begin(act, "Save Image", images[ctx_image].url, "image.bin");
    } else if (act == BR_M_SAVE_LINK) {
        prompt_begin(act, "Save Link", links[ctx_link].url, "download.bin");
    } else if (act == BR_M_SAVE_PAGE) {
        prompt_begin(act, "Save Page", current_url[0] ? current_url : addr_buf, "page.html");
    } else if (act == BR_M_CLOSE) {
        win->close_req = 1;
        win->dirty++;
    }
    need_render = 1;
}

static void append_encoded(char *out, int cap, const char *s);
static int input_looks_like_url(const char *s) {
    int dot = 0, colon = 0, any = 0;
    if (str_ieq(s, "localhost")) return 1;
    if (s[0] == 'l' && s[1] == 'o' && s[2] == 'c' && s[3] == 'a' && s[4] == 'l' &&
        s[5] == 'h' && s[6] == 'o' && s[7] == 's' && s[8] == 't' && s[9] == ':')
        return 1;
    for (int i = 0; s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (is_space(c)) return 0;
        if (c < 0x20 || c == 0x7F) return 0;
        if (c == '.') dot = 1;
        if (c == ':') colon = 1;
        any = 1;
    }
    return any && (dot || colon);
}
static int host_looks_local(const char *s) {
    int i = 0, numeric = 1;
    if (s[0] == 'l' && s[1] == 'o' && s[2] == 'c' && s[3] == 'a' && s[4] == 'l' &&
        s[5] == 'h' && s[6] == 'o' && s[7] == 's' && s[8] == 't')
        return 1;
    while (s[i] && s[i] != '/' && s[i] != '?' && s[i] != '#' && s[i] != ':') {
        if (!((s[i] >= '0' && s[i] <= '9') || s[i] == '.')) { numeric = 0; break; }
        i++;
    }
    return numeric && i > 0;
}

static void navigate_input(const char *input) {
    char tmp[URL_CAP], abs[URL_CAP], frag[64];
    const char *p = skip_spaces(input);
    int n;
    while (*p && is_space((unsigned char)*p)) p++;
    scopy(tmp, sizeof(tmp), p);
    n = slen(tmp);
    while (n > 0 && is_space((unsigned char)tmp[n - 1])) tmp[--n] = 0;
    if (!tmp[0]) return;
    if (tmp[0] == '#') {
        url_get_frag(tmp, frag, sizeof(frag));
        {
            int ai = anchor_index(frag);
            if (ai >= 0 && anchor_y[ai] >= 0) {
                scroll_y = anchor_y[ai] - 8;
                if (scroll_y < 0) scroll_y = 0;
            }
        }
        return;
    }
    if (str_ieq(tmp, "about:home")) { load_builtin(HOME_HTML, "about:home"); return; }
    if (url_has_scheme(tmp) || tmp[0] == '/') {
        scopy(abs, sizeof(abs), tmp);
    } else if (input_looks_like_url(tmp)) {
        /* Для реальных сайтов по умолчанию HTTPS; локальные адреса — HTTP. */
        scopy(abs, sizeof(abs), host_looks_local(tmp) ? "http://" : "https://");
        sappend(abs, sizeof(abs), tmp);
    } else {
        /* Поиск по умолчанию — Bing (отдаёт обычный HTML без JS). */
        static char q[URL_CAP];
        q[0] = 0;
        append_encoded(q, sizeof(q), tmp);
        scopy(abs, sizeof(abs), "https://www.bing.com/search?q=");
        sappend(abs, sizeof(abs), q);
        sappend(abs, sizeof(abs), "&ensearch=1");
    }
    if (abs[0] == '/') {
        char f[URL_CAP];
        scopy(f, sizeof(f), "file://");
        sappend(f, sizeof(f), abs);
        scopy(abs, sizeof(abs), f);
    }
    navigate_abs(abs, "", 1, NULL);
}

/* ─── Формы ────────────────────────────────────────────────────────────── */
static unsigned int cp1251_cp(unsigned char c) {
    if (c < 0x80) return c;
    if (c == 0xA8) return 0x0401;
    if (c == 0xB8) return 0x0451;
    if (c >= 0xC0) return 0x0410 + (c - 0xC0);
    if (c == 0xB9) return 0x2116;
    if (c == 0xA0) return ' ';
    if (c == 0xAB) return 0x00AB;
    if (c == 0xBB) return 0x00BB;
    if (c == 0x96) return 0x2013;
    if (c == 0x97) return 0x2014;
    if (c == 0x85) return 0x2026;
    if (c >= 0xA0) return c;
    return '?';
}
static void append_encoded(char *out, int cap, const char *s) {
    static const char *hex = "0123456789ABCDEF";
    int o = slen(out);
    if (!s) return;
    for (int i = 0; s[i] && o < cap - 12; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80 && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                         c == '.' || c == '~')) {
            out[o++] = (char)c;
        } else if (c == ' ') {
            out[o++] = '+';
        } else {
            unsigned int cp = cp1251_cp(c);
            unsigned char ub[4];
            int un = 0;
            if (cp < 0x80) { ub[un++] = (unsigned char)cp; }
            else if (cp < 0x800) {
                ub[un++] = (unsigned char)(0xC0 | (cp >> 6));
                ub[un++] = (unsigned char)(0x80 | (cp & 0x3F));
            } else {
                ub[un++] = (unsigned char)(0xE0 | (cp >> 12));
                ub[un++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
                ub[un++] = (unsigned char)(0x80 | (cp & 0x3F));
            }
            for (int k = 0; k < un; k++) {
                out[o++] = '%'; out[o++] = hex[ub[k] >> 4]; out[o++] = hex[ub[k] & 15];
            }
        }
    }
    out[o] = 0;
}
static int field_is_submit_type(int type) {
    return type == FLD_SUBMIT || type == FLD_RESET || type == FLD_BUTTON || type == FLD_FILE;
}
static void reset_form(int form_node) {
    for (int i = 0; i < field_count; i++) {
        struct Field *f = &fields[i];
        if (f->form_node != form_node) continue;
        scopy(f->value, sizeof(f->value), f->def_value);
        f->len = slen(f->value);
        f->cursor = f->len;
        f->checked = f->def_checked;
        if (f->type == FLD_SELECT) { f->sel_index = f->def_sel_index; select_apply_index(f); }
    }
}
static int strchr2(const char *s, char c);
static void submit_form(int form_node, int submitter) {
    struct Field *sf = (submitter >= 0 && submitter < field_count) ? &fields[submitter] : NULL;
    char action[URL_CAP], method[24], body[4096], target[URL_CAP];
    int is_post = 0;
    if (!sf) return;
    if (sf->type == FLD_RESET) { reset_form(form_node); return; }
    if (form_node < 0) form_node = sf->form_node;
    action[0] = 0;
    if (form_node >= 0) {
        node_attr(form_node, "action", action, sizeof(action));
        node_attr(form_node, "method", method, sizeof(method));
        if (str_ieq(method, "post")) is_post = 1;
    }
    if (action[0]) {
        if (!resolve_url(current_url, action, target, sizeof(target))) scopy(target, sizeof(target), current_url);
    } else {
        scopy(target, sizeof(target), current_url);
    }
    url_strip_frag(target, target, sizeof(target));
    body[0] = 0;
    for (int i = 0; i < field_count; i++) {
        struct Field *f = &fields[i];
        if (f->form_node != form_node) continue;
        if (f->type == FLD_HIDDEN || f->type == FLD_TEXT || f->type == FLD_PASSWORD ||
            f->type == FLD_TEXTAREA || f->type == FLD_SELECT) {
            if (!f->name[0]) continue;
        } else if (f->type == FLD_CHECKBOX || f->type == FLD_RADIO) {
            if (!f->checked || !f->name[0]) continue;
        } else continue;
        if (body[0]) sappend(body, sizeof(body), "&");
        append_encoded(body, sizeof(body), f->name);
        sappend(body, sizeof(body), "=");
        if ((f->type == FLD_CHECKBOX || f->type == FLD_RADIO) && !f->len)
            sappend(body, sizeof(body), "on");
        else if (f->type == FLD_SELECT)
            append_encoded(body, sizeof(body), f->submit_value);
        else
            append_encoded(body, sizeof(body), f->value);
    }
    if (is_post) {
        navigate_abs(target, "", 1, body);
    } else {
        if (body[0]) {
            char withq[URL_CAP + 2048];
            scopy(withq, sizeof(withq), target);
            sappend(withq, sizeof(withq), strchr2(target, '?') ? "&" : "?");
            sappend(withq, sizeof(withq), body);
            navigate_abs(withq, "", 1, NULL);
        } else {
            navigate_abs(target, "", 1, NULL);
        }
    }
}

/* ─── Клики и ввод ─────────────────────────────────────────────────────── */
static int strchr2(const char *s, char c) {
    while (*s) { if (*s == c) return 1; s++; }
    return 0;
}
static void focus_address(void) {
    addr_focused = 1;
    focused_field = -1;
    addr_cursor = addr_len;
    addr_sel_all = addr_len > 0;
}
static void focus_field(int fid) {
    if (fid < 0 || fid >= field_count) return;
    addr_focused = 0;
    addr_sel_all = 0;
    focused_field = fid;
    fields[fid].cursor = fields[fid].len;
}
static void toggle_field(int fid) {
    struct Field *f;
    if (fid < 0 || fid >= field_count) return;
    f = &fields[fid];
    if (f->type == FLD_SUBMIT) submit_form(f->form_node, fid);
    else if (f->type == FLD_RESET) reset_form(f->form_node);
    else if (f->type == FLD_CHECKBOX) { f->checked = !f->checked; }
    else if (f->type == FLD_RADIO) {
        int fn = f->form_node;
        for (int i = 0; i < field_count; i++)
            if (fields[i].type == FLD_RADIO && fields[i].form_node == fn &&
                str_ieq(fields[i].name, f->name))
                fields[i].checked = 0;
        f->checked = 1;
    } else if (f->type == FLD_SELECT) {
        if (f->opt_count > 0) {
            f->sel_index = (f->sel_index + 1) % f->opt_count;
            select_apply_index(f);
        }
    } else if (f->type == FLD_BUTTON) {
        /* без JS — просто фокус */
        focus_field(fid);
    } else {
        focus_field(fid);
    }
}
static void scroll_clamp(void) {
    int maxs = page_height - content_view_h;
    if (maxs < 0) maxs = 0;
    if (scroll_y > maxs) scroll_y = maxs;
    if (scroll_y < 0) scroll_y = 0;
}
static int hot_at(int mx, int my) {
    int py = my - TOOLBAR_H + scroll_y;
    for (int i = hot_count - 1; i >= 0; i--)
        if (mx >= hots[i].x && mx < hots[i].x + hots[i].w &&
            py >= hots[i].y && py < hots[i].y + hots[i].h)
            return i;
    return -1;
}
static void handle_click(int mx, int my) {
    if (my < TOOLBAR_H) {
        if (my >= btn_y && my < btn_y + btn_h) {
            if (mx >= btn_back_x && mx < btn_back_x + btn_w) {
                if (hist_pos > 0) {
                    hist_pos--;
                    navigate_abs(hist[hist_pos], "", 0, NULL);
                }
                return;
            }
            if (mx >= btn_fwd_x && mx < btn_fwd_x + btn_w) {
                if (hist_pos + 1 < hist_count) {
                    hist_pos++;
                    navigate_abs(hist[hist_pos], "", 0, NULL);
                }
                return;
            }
            if (mx >= btn_reload_x && mx < btn_reload_x + btn_w) {
                if (current_url[0] && !str_ieq(current_url, "about:home"))
                    navigate_abs(current_url, "", 0, NULL);
                else load_builtin(HOME_HTML, "about:home");
                return;
            }
            if (mx >= btn_home_x && mx < btn_home_x + btn_w) {
                load_builtin(HOME_HTML, "about:home");
                return;
            }
        }
        if (mx >= addr_x && mx < addr_x + addr_w && my >= addr_y && my < addr_y + addr_h) {
            focus_address();
            addr_sel_all = 0;
        }
        return;
    }
    if (my >= ch - STATUS_H) return;
    if (mx >= cw - SCROLLBAR_W) {
        int view = content_view_h;
        if (page_height > view) {
            int th = view * view / page_height;
            if (th < 18) th = 18;
            int ty = TOOLBAR_H + (view - th) * scroll_y / (page_height - view);
            if (my >= ty && my < ty + th) {
                sb_dragging = 1;
                sb_drag_off = my - ty;
            } else if (my < ty) {
                scroll_y -= content_view_h - 24;
                scroll_clamp();
            } else {
                scroll_y += content_view_h - 24;
                scroll_clamp();
            }
        }
        return;
    }
    {
        int h = hot_at(mx, my);
        if (h >= 0) {
            struct Hot *ht = &hots[h];
            if (ht->kind == HOT_LINK) {
                struct LinkInfo *li = &links[ht->id];
                if (li->frag[0] && str_ieq(li->url, current_url)) {
                    int ai = anchor_index(li->frag);
                    if (ai >= 0 && anchor_y[ai] >= 0) {
                        scroll_y = anchor_y[ai] - 8;
                        scroll_clamp();
                    }
                } else {
                    navigate_abs(li->url, li->frag, 1, NULL);
                }
            } else if (ht->kind == HOT_FIELD) {
                toggle_field(ht->id);
            }
        } else {
            focused_field = -1;
            addr_focused = 0;
        }
    }
}

static void addr_insert(unsigned char c) {
    if (addr_sel_all) {
        addr_sel_all = 0;
        addr_len = 0;
        addr_cursor = 0;
        addr_buf[0] = 0;
    }
    if (addr_len >= URL_CAP - 2) return;
    for (int i = addr_len; i > addr_cursor; i--) addr_buf[i] = addr_buf[i - 1];
    addr_buf[addr_cursor++] = (char)c;
    addr_len++;
    addr_buf[addr_len] = 0;
}
static void addr_backspace(void) {
    if (addr_sel_all) {
        addr_sel_all = 0;
        addr_len = 0;
        addr_cursor = 0;
        addr_buf[0] = 0;
        return;
    }
    if (addr_cursor <= 0) return;
    for (int i = addr_cursor - 1; i < addr_len; i++) addr_buf[i] = addr_buf[i + 1];
    addr_cursor--; addr_len--;
    addr_buf[addr_len] = 0;
}
static void field_insert(struct Field *f, unsigned char c) {
    if (f->len >= (int)sizeof(f->value) - 2) return;
    if (f->cursor > f->len) f->cursor = f->len;
    for (int i = f->len; i > f->cursor; i--) f->value[i] = f->value[i - 1];
    f->value[f->cursor++] = (char)c;
    f->len++;
    f->value[f->len] = 0;
}
static void field_backspace(struct Field *f) {
    if (f->cursor <= 0) return;
    for (int i = f->cursor - 1; i < f->len; i++) f->value[i] = f->value[i + 1];
    f->cursor--; f->len--;
    f->value[f->len] = 0;
}
static void focus_next_field(int dir) {
    int start = focused_field;
    if (start < 0) start = dir > 0 ? -1 : field_count;
    for (int step = 1; step <= field_count + 1; step++) {
        int i = start + dir * step;
        if (i < 0) i = field_count - 1;
        if (i >= field_count) i = 0;
        if (fields[i].type != FLD_HIDDEN) {
            focus_field(i);
            return;
        }
    }
}

static void reload_current(void) {
    if (current_url[0] && !str_ieq(current_url, "about:home") && !str_ieq(current_url, "about:error"))
        navigate_abs(current_url, "", 0, NULL);
    else load_builtin(HOME_HTML, "about:home");
}

static void handle_scancode_internal(unsigned int sc, int e0);
static void handle_scancode(unsigned int sc) {
    e0_state = 0;
    handle_scancode_internal(sc, 0);
}

static void handle_special_key(unsigned int key) {
    if (addr_focused) {
        if (addr_sel_all) {
            addr_sel_all = 0;
            if (key == K_LEFT || key == K_HOME) addr_cursor = 0;
            else if (key == K_RIGHT || key == K_END) addr_cursor = addr_len;
            return;
        }
        if (key == K_LEFT && addr_cursor > 0) addr_cursor--;
        else if (key == K_RIGHT && addr_cursor < addr_len) addr_cursor++;
        else if (key == K_HOME) addr_cursor = 0;
        else if (key == K_END) addr_cursor = addr_len;
        else if (key == K_DELETE && addr_cursor < addr_len) {
            for (int i = addr_cursor; i < addr_len; i++) addr_buf[i] = addr_buf[i + 1];
            addr_len--; addr_buf[addr_len] = 0;
        }
        return;
    }
    if (focused_field >= 0 && focused_field < field_count) {
        struct Field *f = &fields[focused_field];
        if (key == K_LEFT && f->cursor > 0) f->cursor--;
        else if (key == K_RIGHT && f->cursor < f->len) f->cursor++;
        else if (key == K_HOME) f->cursor = 0;
        else if (key == K_END) f->cursor = f->len;
        else if (key == K_DELETE && f->cursor < f->len) {
            for (int i = f->cursor; i < f->len; i++) f->value[i] = f->value[i + 1];
            f->len--; f->value[f->len] = 0;
        }
        return;
    }
    if (key == K_UP) scroll_y -= 40;
    else if (key == K_DOWN) scroll_y += 40;
    else if (key == K_PGUP) scroll_y -= content_view_h - 24;
    else if (key == K_PGDN) scroll_y += content_view_h - 24;
    else if (key == K_HOME) scroll_y = 0;
    else if (key == K_END) scroll_y = page_height;
    else if (key == K_LEFT) {
        if (hist_pos > 0) { hist_pos--; navigate_abs(hist[hist_pos], "", 0, NULL); }
    } else if (key == K_RIGHT) {
        if (hist_pos + 1 < hist_count) { hist_pos++; navigate_abs(hist[hist_pos], "", 0, NULL); }
    }
    scroll_clamp();
}

static void handle_scancode_internal(unsigned int sc, int e0) {
    int base = (int)(sc & 0x7F);
    if (prompt_action || menu_open) {
        if (prompt_action) handle_prompt_key(sc);
        else handle_menu_key(sc);
        return;
    }
    int release = (sc & 0x80) != 0;
    if (sc == 0xE0) { e0_state = 1; return; }
    if (release) {
        if (base == 0x2A || base == 0x36) shift_down = 0;
        if (base == 0x1D) ctrl_down = 0;
        e0_state = 0;
        return;
    }
    if (base == 0x2A || base == 0x36) { shift_down = 1; e0_state = 0; return; }
    if (base == 0x1D) { ctrl_down = 1; e0_state = 0; return; }
    if (base == 0x38) { e0_state = 0; return; }
    if (e0) {
        unsigned int key = 0;
        if (base == 0x48) key = K_UP;
        else if (base == 0x50) key = K_DOWN;
        else if (base == 0x4B) key = K_LEFT;
        else if (base == 0x4D) key = K_RIGHT;
        else if (base == 0x47) key = K_HOME;
        else if (base == 0x4F) key = K_END;
        else if (base == 0x49) key = K_PGUP;
        else if (base == 0x51) key = K_PGDN;
        else if (base == 0x53) key = K_DELETE;
        if (key) { handle_special_key(key); e0_state = 0; return; }
        e0_state = 0;
    }
    if (ctrl_down) {
        char l = gfx_scancode_letter((unsigned int)base);
        if (l == 'l') { focus_address(); return; }
        if (l == 'r') { reload_current(); return; }
        if (l == 'q') { win->close_req = 1; win->dirty++; return; }
        if (l == 'v' && addr_focused && clip_buf[0]) {
            for (int i = 0; clip_buf[i]; i++)
                addr_insert((unsigned char)clip_buf[i]);
            return;
        }
    }
    if (base == 0x3F) { reload_current(); return; } /* F5 */
    if (base == 0x44) { win->close_req = 1; win->dirty++; return; } /* F10 */
    if (base == 0x01) { addr_focused = 0; addr_sel_all = 0; focused_field = -1; return; }
    if (base == 0x0E) {
        if (addr_focused) { addr_backspace(); return; }
        if (focused_field >= 0 && focused_field < field_count) {
            field_backspace(&fields[focused_field]); return;
        }
        if (hist_pos > 0) { hist_pos--; navigate_abs(hist[hist_pos], "", 0, NULL); }
        return;
    }
    if (base == 0x0F) {
        if (addr_focused) { addr_focused = 0; addr_sel_all = 0; focus_next_field(1); }
        else if (focused_field >= 0) focus_next_field(1);
        else focus_address();
        return;
    }
    if (base == 0x1C) {
        if (addr_focused) {
            addr_buf[addr_len] = 0;
            navigate_input(addr_buf);
            addr_focused = 0;
            addr_sel_all = 0;
            return;
        }
        if (focused_field >= 0 && focused_field < field_count) {
            struct Field *f = &fields[focused_field];
            if (f->type == FLD_TEXTAREA) {
                field_insert(f, '\n');
            } else if (f->type == FLD_CHECKBOX || f->type == FLD_RADIO ||
                       f->type == FLD_SELECT) {
                toggle_field(focused_field);
            } else {
                submit_form(f->form_node, focused_field);
            }
            return;
        }
        return;
    }
    if (addr_focused || (focused_field >= 0 && focused_field < field_count)) {
        if (addr_focused && addr_sel_all && base == 0x4B) {
            addr_sel_all = 0; addr_len = 0; addr_cursor = 0; addr_buf[0] = 0;
        }
        unsigned int cp = abi_kbtranslate_shift(base, shift_down);
        unsigned char b = cp1251_byte(cp);
        if (cp == 0 || b < 0x20 || b == 0x7F) return;
        if (addr_focused) addr_insert(b);
        else field_insert(&fields[focused_field], b);
        return;
    }
}

static void poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    int lx, ly, delta;
    unsigned int b;
    if (m->magic != MOUSE_MAGIC) return;
    /* Пока открыт диалог сохранения, счётчики мыши только синхронизируем,
     * чтобы не накапливать события и не трогать страницу/меню. */
    if (prompt_action) {
        last_mouse_wheel = (unsigned int)m->wheel;
        last_mouse_seq = m->seq;
        prev_mouse_buttons = m->buttons;
        return;
    }
    lx = m->x - win->x;
    ly = m->y - (win->y + WIN_TITLE_H);
    delta = (int)m->wheel - (int)last_mouse_wheel;
    last_mouse_wheel = (unsigned int)m->wheel;
    if (delta != 0 && !menu_open && focused &&
        lx >= 0 && ly >= 0 && lx < cw && ly < ch) {
        scroll_y -= delta * 3 * 16;
        scroll_clamp();
        need_render = 1;
    }
    if (m->seq == last_mouse_seq) return;
    last_mouse_seq = m->seq;
    need_render = 1;
    b = m->buttons;
    if (menu_open) {
        int right_press = (b & MOUSE_RIGHT) && !(prev_mouse_buttons & MOUSE_RIGHT);
        int left_press = (b & MOUSE_LEFT) && !(prev_mouse_buttons & MOUSE_LEFT);
        if (right_press) {
            if (lx >= 0 && lx < cw && ly >= 0 && ly < ch) {
                ctx_link = -1;
                ctx_image = -1;
                if (ly >= TOOLBAR_H && ly < ch - STATUS_H && lx < cw - SCROLLBAR_W) {
                    int h = hot_at(lx, ly);
                    if (h >= 0 && hots[h].kind == HOT_LINK) ctx_link = hots[h].id;
                    ctx_image = image_at(lx, ly);
                }
                menu_open_at(lx, ly);
            } else menu_close();
        } else if (left_press) {
            int h = menu_hit(lx, ly);
            if (h >= 0 && menu_item_enabled(h))
                menu_activate(h);
            else
                menu_close();
        } else {
            int h = menu_hit(lx, ly);
            if (h >= 0 && menu_item_enabled(h)) {
                if (menu_sel != h) { menu_sel = h; need_render = 1; }
            } else if (menu_sel != -1) {
                menu_sel = -1;
                need_render = 1;
            }
        }
        prev_mouse_buttons = b;
        return;
    }
    if ((b & MOUSE_RIGHT) && !(prev_mouse_buttons & MOUSE_RIGHT)) {
        if (focused && lx >= 0 && lx < cw && ly >= 0 && ly < ch) {
            ctx_link = -1;
            ctx_image = -1;
            if (ly >= TOOLBAR_H && ly < ch - STATUS_H && lx < cw - SCROLLBAR_W) {
                int h = hot_at(lx, ly);
                if (h >= 0 && hots[h].kind == HOT_LINK) ctx_link = hots[h].id;
                ctx_image = image_at(lx, ly);
            }
            menu_open_at(lx, ly);
        }
        prev_mouse_buttons = b;
        return;
    }
    if ((b & MOUSE_LEFT) && !(prev_mouse_buttons & MOUSE_LEFT)) {
        if (focused && lx >= 0 && ly >= 0 && lx < cw && ly < ch)
            handle_click(lx, ly);
    }
    if (!(b & MOUSE_LEFT)) {
        if (sb_dragging) { sb_dragging = 0; }
        if (focused && lx >= 0 && ly >= 0 && lx < cw && ly < ch) {
            int h = (ly >= TOOLBAR_H && ly < ch - STATUS_H && lx < cw - SCROLLBAR_W)
                    ? hot_at(lx, ly) : -1;
            if (h >= 0 && hots[h].kind == HOT_LINK) {
                scopy(hover_url, sizeof(hover_url), links[hots[h].id].url);
            } else hover_url[0] = 0;
        } else hover_url[0] = 0;
    }
    if (sb_dragging && (b & MOUSE_LEFT) && focused) {
        int view = content_view_h;
        if (page_height > view && cw > 0) {
            int th = view * view / page_height;
            int track = view - th;
            int y = ly - sb_drag_off - TOOLBAR_H;
            if (th < 18) th = 18;
            track = view - th;
            if (track < 1) track = 1;
            if (y < 0) y = 0;
            if (y > track) y = track;
            scroll_y = y * (page_height - view) / track;
            scroll_clamp();
            need_render = 1;
        }
    }
    prev_mouse_buttons = b;
}

static void drain_keys(void) {
    while (abi_kbhit()) (void)abi_kbread();
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int i;
    (void)vga_offset;
    if (argc > 2 && argv[1] && vu_streq(argv[1], "--can-open")) {
        const char *p = argv[2] ? argv[2] : "";
        int n = slen(p);
        while (n > 0 && p[n - 1] != '.' && p[n - 1] != '/') n--;
        if (n > 0 && (str_ieq(p + n - 1, ".html") || str_ieq(p + n - 1, ".htm")))
            VU_EXIT_CODE(0);
        VU_EXIT_CODE(1);
    }
    slot_id = 0;
    if (argc > 1 && argv[1] && argv[1][0] >= '0' && argv[1][0] <= '9')
        slot_id = (unsigned int)(argv[1][0] - '0');
    if (gfx_begin() != 0) return;
    win = 0;
    for (;;) {
        for (i = 0; i < MAX_WIN; i++) {
            if (WINS[i].magic == WIN_MAGIC && WINS[i].state != WIN_FREE &&
                WINS[i].slot == slot_id) {
                win = &WINS[i];
                break;
            }
        }
        if (win) break;
        abi_sleep(abi_ticks() + 1);
    }
    surf = gfx_surface_for(slot_id);
    if (!surf.px) return;
    win->pid = (unsigned int)abi_getpid();
    cw = (int)win->w;
    ch = (int)win->h - WIN_TITLE_H;
    if (cw > surf.w) cw = surf.w;
    if (ch > surf.h) ch = surf.h;
    if (cw < 320) cw = 320;
    if (ch < 200) ch = 200;
    content_view_h = ch - TOOLBAR_H - STATUS_H;
    if (content_view_h < 16) content_view_h = 16;
    last_w = (int)win->w;
    last_h = (int)win->h;
    last_mouse_seq = MOUSE->seq;
    last_mouse_wheel = MOUSE->wheel;
    prev_mouse_buttons = MOUSE->buttons;
    focused = (win->flags & WIN_FOCUSED) != 0;
    home_url[0] = 0;
    addr_buf[0] = 0;
    addr_len = 0;
    addr_cursor = 0;
    addr_sel_all = 0;
    hist_count = 0;
    hist_pos = -1;
    {
        static const char *home = "about:home";
        if (argc > 2 && argv[2] && argv[2][0]) {
            navigate_input(argv[2]);
        } else {
            load_builtin(HOME_HTML, home);
        }
    }
    need_render = 1;
    for (;;) {
        int now_focused;
        int active = 0;
        if (win->close_req || win->magic != WIN_MAGIC) break;
        if ((int)win->w != last_w || (int)win->h != last_h) {
            last_w = (int)win->w;
            last_h = (int)win->h;
            cw = (int)win->w;
            ch = (int)win->h - WIN_TITLE_H;
            if (cw > surf.w) cw = surf.w;
            if (ch > surf.h) ch = surf.h;
            content_view_h = ch - TOOLBAR_H - STATUS_H;
            if (content_view_h < 16) content_view_h = 16;
            layout_page();
            need_render = 1;
            active = 1;
        }
        now_focused = (win->flags & WIN_FOCUSED) != 0;
        if (now_focused != focused) {
            focused = now_focused;
            drain_keys();
            shift_down = ctrl_down = 0;
            e0_state = 0;
            need_render = 1;
            active = 1;
        }
        if (focused) {
            while (abi_kbhit()) { handle_scancode((unsigned int)abi_kbread()); need_render = 1; }
            poll_mouse();
            if (win->close_req || win->magic != WIN_MAGIC) break;
        } else {
            poll_mouse();
        }
        if (need_render) {
            render_window();
            need_render = 0;
        }
        if (!focused || !abi_kbhit())
            abi_sleep(abi_ticks() + 1);
        (void)active;
    }
    net_close_conn();
    win->close_req = 1;
    win->dirty++;
}
