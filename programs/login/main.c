/* login: экран входа в VitaminOS26.
 *
 *   login
 *
 * Запускается init-системой из /etc/rc.conf:
 *
 *   login bin login session
 *
 * Внешний вид и поведение настраиваются в /etc/login.conf. Формат строк -
 * `ключ = значение`, `#` и `;` начинают комментарий. Полный список ключей и
 * заводские значения - в /etc/login.conf (tools/mkfs.py, LOGIN_CONF).
 *
 * Пароль проверяет ядро: abi_login() (SYS_LOGIN) сверяет пару имя/пароль с
 * /etc/shadow и запоминает выбранную учётную запись. Ядро переводит на неё
 * сеанс уже после выхода этой программы - сама программа прав не поднимает
 * и не опускает.
 *
 * ВАЖНО: `_start` обязан быть первой функцией в main.c - ядро выполняет
 * бинарник с самого первого байта. */

#include "../common/vitauser.h"

#define CONF_MAX 4096
#define NAME_MAX 64

static char conf_buf[CONF_MAX];

static char cfg_title[64] = "VitaminOS26 login";
static char cfg_login_prompt[32] = "login:";
static char cfg_password_prompt[32] = "password:";
static char cfg_welcome[96] = "Welcome, %s.";
static char cfg_error[64] = "Login incorrect";
static char cfg_too_many[64] = "Too many attempts";
static char cfg_root_denied[96] =
    "root may not log in on the console; use sudouser";

static int cfg_attempts = 3;
static int cfg_clear_screen = 1;
static int cfg_title_row = 2;
static int cfg_margin = 2;

static unsigned char cfg_title_color = 0x0A;   /* light green */
static unsigned char cfg_prompt_color = 0x0F;  /* white */
static unsigned char cfg_error_color = 0x0C;   /* light red */
static unsigned char cfg_success_color = 0x0A; /* light green */

static void load_config(void);
static void apply_key(const char *key, const char *value);
static void copy_str(char *dst, unsigned int cap, const char *src);
static unsigned int text_cells(const char *s);
static void put_text(const char *s, unsigned char attr);
static void center_text(int row, const char *s, unsigned char attr);
static void prompt_label(const char *label);
static void write_line(const char *s, unsigned char attr);
static void next_line(void);
static void format_welcome(char *out, unsigned int cap, const char *tmpl,
                           const char *name);

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    (void)argc;
    (void)argv;

    vu_init(vga_offset);
    load_config();

    if (cfg_clear_screen) {
        abi_ioctl(3, 0); /* CLEAR */
        vu_row = 0;
        vu_col = 0;
    }

    int title_row = cfg_title_row;
    if (title_row < 0)
        title_row = 0;
    if (title_row >= (int)vu_rows)
        title_row = (int)vu_rows - 1;

    center_text(title_row, cfg_title, cfg_title_color);

    vu_row = (unsigned int)title_row + 2;
    vu_col = 0;

    int attempts = cfg_attempts;
    if (attempts < 1)
        attempts = 1;
    if (attempts > 10)
        attempts = 10;

    char name[NAME_MAX];
    char password[NAME_MAX];

    for (int attempt = 0; attempt < attempts; attempt++) {
        prompt_label(cfg_login_prompt);
        vu_read_line(name, sizeof name, 1);

        if (name[0] == '\0')
            continue;

        if (vu_streq(name, "root")) {
            write_line(cfg_root_denied, cfg_error_color);
            continue;
        }

        prompt_label(cfg_password_prompt);
        vu_read_line(password, sizeof password, 0);
        vu_put('\n', cfg_prompt_color);

        int r = abi_login(name, password);

        for (unsigned int i = 0; i < sizeof password; i++)
            password[i] = '\0';

        if (r >= 0) {
            char welcome[128];
            format_welcome(welcome, sizeof welcome, cfg_welcome, name);
            write_line(welcome, cfg_success_color);
            VU_EXIT_CODE(0);
        }

        write_line(cfg_error, cfg_error_color);
    }

    write_line(cfg_too_many, cfg_error_color);
    VU_EXIT_CODE(1);
}

/* ─── Экран ────────────────────────────────────────────────────────────── */

static void next_line(void) {
    if (vu_row + 1 < vu_rows)
        vu_row++;
    vu_col = 0;
}

static void prompt_label(const char *label) {
    unsigned int margin = (unsigned int)cfg_margin;
    if (margin >= vu_cols)
        margin = 0;
    vu_col = margin;
    put_text(label, cfg_prompt_color);
    vu_put(' ', cfg_prompt_color);
}

static void write_line(const char *s, unsigned char attr) {
    if (vu_col != 0)
        next_line();
    unsigned int margin = (unsigned int)cfg_margin;
    if (margin >= vu_cols)
        margin = 0;
    vu_col = margin;
    put_text(s, attr);
    next_line();
}

static void center_text(int row, const char *s, unsigned char attr) {
    if (row < 0)
        row = 0;
    if (row >= (int)vu_rows)
        row = (int)vu_rows - 1;
    unsigned int len = text_cells(s);
    unsigned int col = 0;
    if (len < vu_cols)
        col = (vu_cols - len) / 2;
    vu_row = (unsigned int)row;
    vu_col = col;
    put_text(s, attr);
}

/* UTF-8 -> CP1251: конфиг может быть набран по-русски, а в видеопамять
 * кладётся один байт на ячейку (см. vga::code_page в ядре). */
static unsigned int utf8_next(const unsigned char *s, unsigned int *len) {
    unsigned int c = s[0];
    if (c < 0x80) {
        *len = 1;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && s[1]) {
        *len = 2;
        return ((c & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && s[1] && s[2]) {
        *len = 3;
        return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *len = 4;
        return ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
               ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *len = 1;
    return '?';
}

static unsigned char to_cp1251(unsigned int c) {
    if (c == 0x0401)
        return 0xA8;
    if (c == 0x0451)
        return 0xB8;
    if (c >= 0x0410 && c <= 0x042F)
        return (unsigned char)(0xC0 + (c - 0x0410));
    if (c >= 0x0430 && c <= 0x044F)
        return (unsigned char)(0xE0 + (c - 0x0430));
    if (c >= 0x20 && c <= 0x7E)
        return (unsigned char)c;
    if (c >= 0xA0 && c <= 0xFF)
        return (unsigned char)c;
    if (c == '\t')
        return ' ';
    return '?';
}

static unsigned int text_cells(const char *s) {
    unsigned int n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned int len = 1;
        utf8_next(p, &len);
        p += len;
        n++;
    }
    return n;
}

static void put_text(const char *s, unsigned char attr) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned int len = 1;
        unsigned int c = utf8_next(p, &len);
        p += len;
        if (c == '\n') {
            vu_put('\n', attr);
            continue;
        }
        vu_put((char)to_cp1251(c), attr);
    }
}

/* ─── Конфиг ───────────────────────────────────────────────────────────── */

static char *trim_left(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static void trim_right(char *s) {
    int n = 0;
    while (s[n])
        n++;
    while (n > 0) {
        char c = s[n - 1];
        if (c != ' ' && c != '\t' && c != '\r')
            break;
        s[--n] = '\0';
    }
}

static int parse_int(const char *s, int fallback) {
    int v = 0;
    int any = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        any = 1;
        s++;
    }
    return any ? v : fallback;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int parse_color(const char *s, int fallback) {
    int v = 0;
    int any = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        while (hex_digit(*s) >= 0) {
            v = v * 16 + hex_digit(*s);
            any = 1;
            s++;
        }
        return any ? (v & 0xFF) : fallback;
    }
    if (s[0] >= '0' && s[0] <= '9')
        return parse_int(s, fallback) & 0xFF;

    if (vu_streq(s, "black"))
        return 0x00;
    if (vu_streq(s, "blue"))
        return 0x01;
    if (vu_streq(s, "green"))
        return 0x02;
    if (vu_streq(s, "cyan"))
        return 0x03;
    if (vu_streq(s, "red"))
        return 0x04;
    if (vu_streq(s, "magenta"))
        return 0x05;
    if (vu_streq(s, "brown") || vu_streq(s, "yellow"))
        return 0x06;
    if (vu_streq(s, "light_grey") || vu_streq(s, "light_gray") ||
        vu_streq(s, "grey") || vu_streq(s, "gray"))
        return 0x07;
    if (vu_streq(s, "dark_grey") || vu_streq(s, "dark_gray"))
        return 0x08;
    if (vu_streq(s, "light_blue"))
        return 0x09;
    if (vu_streq(s, "light_green"))
        return 0x0A;
    if (vu_streq(s, "light_cyan"))
        return 0x0B;
    if (vu_streq(s, "light_red"))
        return 0x0C;
    if (vu_streq(s, "light_magenta"))
        return 0x0D;
    if (vu_streq(s, "light_yellow"))
        return 0x0E;
    if (vu_streq(s, "white"))
        return 0x0F;
    return fallback;
}

static void apply_key(const char *key, const char *value) {
    if (vu_streq(key, "title"))
        copy_str(cfg_title, sizeof cfg_title, value);
    else if (vu_streq(key, "login_prompt"))
        copy_str(cfg_login_prompt, sizeof cfg_login_prompt, value);
    else if (vu_streq(key, "password_prompt"))
        copy_str(cfg_password_prompt, sizeof cfg_password_prompt, value);
    else if (vu_streq(key, "welcome"))
        copy_str(cfg_welcome, sizeof cfg_welcome, value);
    else if (vu_streq(key, "error"))
        copy_str(cfg_error, sizeof cfg_error, value);
    else if (vu_streq(key, "too_many"))
        copy_str(cfg_too_many, sizeof cfg_too_many, value);
    else if (vu_streq(key, "root_denied"))
        copy_str(cfg_root_denied, sizeof cfg_root_denied, value);
    else if (vu_streq(key, "attempts"))
        cfg_attempts = parse_int(value, cfg_attempts);
    else if (vu_streq(key, "clear_screen"))
        cfg_clear_screen = vu_streq(value, "on") || vu_streq(value, "yes") ||
                           vu_streq(value, "1");
    else if (vu_streq(key, "title_row"))
        cfg_title_row = parse_int(value, cfg_title_row);
    else if (vu_streq(key, "margin"))
        cfg_margin = parse_int(value, cfg_margin);
    else if (vu_streq(key, "color_title"))
        cfg_title_color = (unsigned char)parse_color(value, cfg_title_color);
    else if (vu_streq(key, "color_prompt"))
        cfg_prompt_color = (unsigned char)parse_color(value, cfg_prompt_color);
    else if (vu_streq(key, "color_error"))
        cfg_error_color = (unsigned char)parse_color(value, cfg_error_color);
    else if (vu_streq(key, "color_success"))
        cfg_success_color = (unsigned char)parse_color(value, cfg_success_color);
}

static void load_config(void) {
    int n = abi_vfs_read("/etc/login.conf", conf_buf, sizeof conf_buf - 1);
    if (n <= 0) {
        conf_buf[0] = '\0';
        return;
    }
    if (n >= (int)sizeof conf_buf)
        n = (int)sizeof conf_buf - 1;
    conf_buf[n] = '\0';

    char *line = conf_buf;
    while (*line) {
        char *end = line;
        while (*end && *end != '\n' && *end != '\r')
            end++;
        char saved = *end;
        *end = '\0';

        char *text = trim_left(line);
        trim_right(text);
        if (*text && *text != '#' && *text != ';') {
            char *eq = text;
            while (*eq && *eq != '=')
                eq++;
            if (*eq == '=') {
                *eq = '\0';
                char *key = trim_left(text);
                trim_right(key);
                char *value = trim_left(eq + 1);
                trim_right(value);
                if (*key)
                    apply_key(key, value);
            }
        }

        if (!saved)
            break;
        line = end + 1;
        if (saved == '\r' && *line == '\n')
            line++;
    }
}

static void copy_str(char *dst, unsigned int cap, const char *src) {
    unsigned int i = 0;
    if (cap == 0)
        return;
    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void format_welcome(char *out, unsigned int cap, const char *tmpl,
                           const char *name) {
    unsigned int o = 0;
    unsigned int i = 0;
    if (cap == 0)
        return;
    while (tmpl[i] && o + 1 < cap) {
        if (tmpl[i] == '%' && tmpl[i + 1] == 's') {
            unsigned int j = 0;
            while (name[j] && o + 1 < cap)
                out[o++] = name[j++];
            i += 2;
        } else {
            out[o++] = tmpl[i++];
        }
    }
    out[o] = '\0';
}
