/* installer: установка VitaminOS26 на выбранный диск.
 *
 *   installer
 *
 * Программа ring 3: пошаговый мастер (диск -> программы -> учётная запись ->
 * подтверждение) целиком здесь. Привилегированная часть (загрузчик,
 * копирование VITAFS, учётная запись на цели) выполняется ядром по системному
 * вызову install - см. src/install.rs и SYS_INSTALL в src/syscall.rs.
 *
 * На установочном носителе ядро запускает её само (маркер /etc/installer),
 * на live/установленной системе - вручную из шелла. Нужны права root.
 */

#include "../common/vgasize.h"
#include "../common/vitauser.h"

#define MAX_DISKS 16
#define MAX_PROGS 64
#define NAME_LEN  16

/* Раскладка совпадает с USER_DISK_SIZE в src/syscall.rs. Для live-диска
 * index == NO_TARGET: его видно в списке, но выбрать нельзя. */
#define NO_TARGET 0xFFFFFFFFu

typedef struct {
    unsigned int index;
    unsigned int mib;
    unsigned int live;
    char name[16];
    char model[40];
} vin_disk;

static vin_disk disks[MAX_DISKS];
static int ndisks;
static int has_target;
static char progs[MAX_PROGS][NAME_LEN];
static unsigned char keep[MAX_PROGS];
static int nprogs;

static int sel_disk;
static int sel_prog;

/* ─── Экран ───────────────────────────────────────────────────────────── */

static int cur_row;
static int cur_col;
static unsigned char cur_attr = 0x0F;

static void screen_at(int row, int col, unsigned char ch, unsigned char attr) {
    if (row < 0 || col < 0 || row >= (int)g_screen_h || col >= (int)g_screen_w)
        return;
    volatile unsigned char *vga = (volatile unsigned char *)0xB8000;
    int idx = (row * (int)g_screen_w + col) * 2;
    vga[idx] = ch;
    vga[idx + 1] = attr;
}

static void clear_screen(void) {
    for (int i = 0; i < (int)(g_screen_w * g_screen_h); i++)
        screen_at(i / (int)g_screen_w, i % (int)g_screen_w, ' ', 0x07);
    cur_row = 0;
    cur_col = 0;
    cur_attr = 0x0F;
}

/* CP1251 - та же кодовая страница, что у ядра (src/vga.rs). Исходники в
 * UTF-8, поэтому кириллицу перед записью в 0xB8000 переводим. */
static unsigned char cp1251(unsigned int cp) {
    if (cp < 0x80)
        return (unsigned char)cp;
    if (cp == 0x0401)
        return 0xA8; /* Ё */
    if (cp == 0x0451)
        return 0xB8; /* ё */
    if (cp >= 0x0410 && cp <= 0x042F)
        return (unsigned char)(cp - 0x0410 + 0xC0); /* А..Я */
    if (cp >= 0x0430 && cp <= 0x044F)
        return (unsigned char)(cp - 0x0430 + 0xE0); /* а..я */
    if (cp >= 0xA0 && cp <= 0xFF)
        return (unsigned char)cp;
    return '?';
}

static unsigned int utf8_next(const unsigned char **pp) {
    const unsigned char *p = *pp;
    unsigned int c = *p++;
    if (c < 0x80) {
        *pp = p;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && (p[0] & 0xC0) == 0x80) {
        unsigned int cp = ((c & 0x1F) << 6) | (p[0] & 0x3F);
        *pp = p + 1;
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && (p[0] & 0xC0) == 0x80 &&
        (p[1] & 0xC0) == 0x80) {
        unsigned int cp = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) |
                          (p[1] & 0x3F);
        *pp = p + 2;
        return cp;
    }
    *pp = p;
    return '?';
}

static void cur_putc(unsigned int cp) {
    unsigned char ch = cp1251(cp);
    if (ch == '\n') {
        cur_col = 0;
        cur_row++;
        return;
    }
    if (ch == '\r') {
        cur_col = 0;
        return;
    }
    if (cur_col >= (int)g_screen_w) {
        cur_col = 0;
        cur_row++;
    }
    if (cur_row >= (int)g_screen_h) {
        /* Без прокрутки: экран установщика статичен, лишнее просто не влезает. */
        cur_row = (int)g_screen_h - 1;
    }
    screen_at(cur_row, cur_col, ch, cur_attr);
    cur_col++;
}

static void cur_puts(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p)
        cur_putc(utf8_next(&p));
}

static void cur_put_backspace(void) {
    if (cur_col > 0) {
        cur_col--;
        screen_at(cur_row, cur_col, ' ', cur_attr);
    }
}

static void cur_dec(unsigned int v) {
    char tmp[12];
    int n = 0;
    if (v == 0) {
        cur_putc('0');
        return;
    }
    while (v > 0 && n < (int)sizeof tmp) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0)
        cur_putc((unsigned int)(unsigned char)tmp[--n]);
}

static void cur_at(int row, int col, unsigned char attr) {
    cur_row = row;
    cur_col = col;
    cur_attr = attr;
}

/* Пауза на несколько тиков: композитор должен успеть отрисовать кадр до
 * того, как программа уйдёт в долгий системный вызов установки. */
static void settle_ticks(unsigned int n) {
    unsigned long long target = abi_ticks() + n;
    while (abi_ticks() < target)
        abi_hlt();
}

/* ─── Клавиатура ──────────────────────────────────────────────────────── */

#define K_UP    0x100
#define K_DOWN  0x101
#define K_ENTER 0x102
#define K_SPACE 0x103
#define K_TAB   0x104
#define K_ESC   0x105
/* Печатный символ: понадобился для "A - выбрать всё/ничего". */
#define K_CHAR(c) (0x200 | (unsigned char)(c))

static int menu_key(void) {
    int shift = 0;
    for (;;) {
        while (!abi_kbhit())
            abi_hlt();
        int sc = abi_kbread();
        if (sc == 0xE0) {
            while (!abi_kbhit())
                abi_hlt();
            sc = abi_kbread();
            if (sc & 0x80)
                continue;
            switch (sc) {
            case 0x48:
                return K_UP;
            case 0x50:
                return K_DOWN;
            case 0x1C:
                return K_ENTER;
            default:
                continue;
            }
        }
        if (sc & 0x80) {
            if (sc == 0xAA || sc == 0xB6)
                shift = 0;
            continue;
        }
        if (sc == 0x2A || sc == 0x36) {
            shift = 1;
            continue;
        }
        switch (sc) {
        case 0x01:
            return K_ESC;
        case 0x0F:
            return K_TAB;
        case 0x1C:
            return K_ENTER;
        case 0x39:
            return K_SPACE;
        default:
            break;
        }
        char c = vu_ascii((unsigned int)sc, shift);
        if (c)
            return K_CHAR(c);
    }
}

/* Строка с Esc: на пустом поле - отмена (-1), на набранной - очистка.
 * echo == 0 для пароля. */
static int read_line_esc(char *buf, int max, int echo) {
    int n = 0;
    int shift = 0;
    for (;;) {
        while (!abi_kbhit())
            abi_hlt();
        int sc = abi_kbread();
        if (sc == 0xE0) {
            while (!abi_kbhit())
                abi_hlt();
            (void)abi_kbread();
            continue;
        }
        if (sc & 0x80) {
            if (sc == 0xAA || sc == 0xB6)
                shift = 0;
            continue;
        }
        if (sc == 0x2A || sc == 0x36) {
            shift = 1;
            continue;
        }
        if (sc == 0x1C) {
            if (echo)
                cur_putc('\n');
            buf[n] = '\0';
            return n;
        }
        if (sc == 0x01) {
            if (n == 0) {
                if (echo)
                    cur_putc('\n');
                buf[0] = '\0';
                return -1;
            }
            while (n > 0) {
                n--;
                if (echo)
                    cur_put_backspace();
            }
            continue;
        }
        if (sc == 0x0E) {
            if (n > 0) {
                n--;
                if (echo)
                    cur_put_backspace();
            }
            continue;
        }
        if (n >= max - 1)
            continue;
        char c = vu_ascii((unsigned int)sc, shift);
        if (!c)
            continue;
        buf[n++] = c;
        if (echo)
            cur_putc((unsigned int)(unsigned char)c);
    }
}

static int line_len(const char *s) {
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static int valid_name(const char *name) {
    int n = line_len(name);
    if (n == 0 || n > 31)
        return 0;
    if (!((name[0] >= 'a' && name[0] <= 'z') ||
          (name[0] >= 'A' && name[0] <= 'Z')))
        return 0;
    for (int i = 1; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return 0;
    }
    return !(name[0] == 'r' && name[1] == 'o' && name[2] == 'o' &&
             name[3] == 't' && name[4] == '\0');
}

/* ─── Экраны ──────────────────────────────────────────────────────────── */

static int ask_confirm(const char *question) {
    clear_screen();
    cur_at(0, 0, ATTR_GREEN);
    cur_puts("VitaminOS26 Installer");
    cur_at(2, 0, 0x07);
    cur_puts(question);
    cur_at(4, 0, 0x07);
    cur_puts("[Enter=да, Esc=нет] ");
    for (;;) {
        int k = menu_key();
        if (k == K_ENTER)
            return 1;
        if (k == K_ESC)
            return 0;
    }
}

static int count_selected(void) {
    int n = 0;
    for (int i = 0; i < nprogs; i++)
        if (keep[i])
            n++;
    return n;
}

static void footer_hint(int line, const char *text) {
    cur_at((int)g_screen_h - line, 0, 0x08);
    cur_puts(text);
}

static void disk_move(int dir) {
    for (int i = sel_disk + dir; i >= 0 && i < ndisks; i += dir) {
        if (!disks[i].live) {
            sel_disk = i;
            return;
        }
    }
}

/* Шаг 1: целевой диск. 1 - дальше, 0 - выйти из установщика. */
static int screen_disk(void) {
    for (;;) {
        clear_screen();
        cur_at(0, 0, ATTR_GREEN);
        cur_puts("VitaminOS26 Installer");
        cur_at(1, 0, 0x07);
        cur_puts("Шаг 1 из 4: куда установить систему.");

        int row = 3;
        if (!has_target) {
            cur_at(row++, 2, ATTR_RED);
            cur_puts("Второго диска нет. Установить можно только на диск,");
            cur_at(row++, 2, ATTR_RED);
            cur_puts("отличный от того, с которого запущен установщик.");
            row++;
        }
        for (int i = 0; i < ndisks; i++) {
            int selected = (i == sel_disk) && !disks[i].live;
            cur_at(row, 2,
                   selected ? ATTR_CYAN : (disks[i].live ? 0x08 : 0x07));
            cur_puts(selected ? "> " : "  ");
            cur_puts(disks[i].name);
            cur_puts(" - ");
            cur_dec(disks[i].mib);
            cur_puts(" МиБ");
            if (disks[i].model[0]) {
                cur_puts(", ");
                cur_puts(disks[i].model);
            }
            if (disks[i].live)
                cur_puts(" [live - установка невозможна]");
            row++;
        }

        if (has_target)
            footer_hint(3, "Стрелки - выбор диска, Enter - далее, Esc - выход");
        else
            footer_hint(3, "Esc - выход");

        int k = menu_key();
        if (k == K_UP && has_target)
            disk_move(-1);
        else if (k == K_DOWN && has_target)
            disk_move(1);
        else if (k == K_ENTER && has_target)
            return 1;
        else if (k == K_ESC) {
            if (ask_confirm("Выйти из установщика?"))
                return 0;
        }
    }
}

static void programs_toggle_all(void) {
    int all = nprogs > 0 && count_selected() == nprogs;
    for (int i = 0; i < nprogs; i++)
        keep[i] = all ? 0 : 1;
}

/* Шаг 2: выбор программ. 1 - дальше, 0 - назад к диску. */
static int screen_programs(void) {
    for (;;) {
        clear_screen();
        cur_at(0, 0, ATTR_GREEN);
        cur_puts("VitaminOS26 Installer");
        cur_at(1, 0, 0x07);
        cur_puts("Шаг 2 из 4: какие программы установить.");

        cur_at(2, 2, 0x07);
        cur_puts("Выбрано ");
        cur_dec((unsigned int)count_selected());
        cur_puts(" из ");
        cur_dec((unsigned int)nprogs);
        cur_puts(". Отмеченные программы будут установлены.");

        int first_row = 4;
        int footer = (int)g_screen_h - 3;
        int per_page = footer - first_row;
        if (per_page < 1)
            per_page = 1;
        int first = 0;
        if (sel_prog >= per_page)
            first = sel_prog - per_page + 1;

        for (int i = first; i < nprogs && i < first + per_page; i++) {
            int at = (i == sel_prog);
            cur_at(first_row + (i - first), 2, at ? ATTR_CYAN : 0x07);
            cur_puts(at ? "> " : "  ");
            cur_puts(keep[i] ? "[x] " : "[ ] ");
            cur_puts(progs[i]);
        }
        if (first > 0) {
            cur_at(first_row, (int)g_screen_w - 8, 0x08);
            cur_puts("^ выше");
        }
        if (nprogs > first + per_page) {
            cur_at(first_row + per_page - 1, (int)g_screen_w - 8, 0x08);
            cur_puts("v ниже");
        }

        footer_hint(3, "Пробел - вкл/выкл, A - выбрать всё или ничего");
        footer_hint(2, "Enter - далее, Esc - назад к выбору диска");

        int k = menu_key();
        if (k == K_UP) {
            if (sel_prog > 0)
                sel_prog--;
        } else if (k == K_DOWN) {
            if (sel_prog + 1 < nprogs)
                sel_prog++;
        } else if (k == K_SPACE) {
            if (nprogs > 0)
                keep[sel_prog] = !keep[sel_prog];
        } else if (k == K_CHAR('a') || k == K_CHAR('A')) {
            programs_toggle_all();
        } else if (k == K_ENTER) {
            return 1;
        } else if (k == K_ESC) {
            return 0;
        }
    }
}

static void wait_enter(void) {
    cur_puts("\n\nНажмите Enter...");
    for (;;) {
        int k = menu_key();
        if (k == K_ENTER)
            return;
    }
}

/* Шаг 3: учётная запись. 0 - готово, -1 - назад к выбору программ
 * (Esc на пустом имени). */
static int ask_account(char *name, char *pass, char *again) {
    for (;;) {
        clear_screen();
        cur_at(0, 0, ATTR_GREEN);
        cur_puts("VitaminOS26 Installer");
        cur_at(1, 0, 0x07);
        cur_puts("Шаг 3 из 4: учётная запись администратора.");
        cur_at(3, 2, 0x07);
        cur_puts("Имя пользователя: ");
        int n = read_line_esc(name, 64, 1);
        if (n < 0)
            return -1;
        if (!valid_name(name)) {
            cur_at(5, 2, ATTR_RED);
            cur_puts("Не подходит: латинская буква, дальше буквы, цифры, дефис,");
            cur_at(6, 2, ATTR_RED);
            cur_puts("подчёркивание; до 31 символа. Имя \"root\" занято.");
            wait_enter();
            continue;
        }

        cur_at(5, 2, 0x07);
        cur_puts("Пароль: ");
        read_line_esc(pass, 128, 0);
        cur_puts("\n  Пароль ещё раз: ");
        read_line_esc(again, 128, 0);
        if (!vu_streq(pass, again)) {
            cur_at(8, 2, ATTR_RED);
            cur_puts("Пароли не совпадают.");
            wait_enter();
            continue;
        }
        if (line_len(pass) < 4) {
            cur_at(8, 2, ATTR_RED);
            cur_puts("Пароль короче 4 символов.");
            wait_enter();
            continue;
        }
        return 0;
    }
}

/* Шаг 4: сводка и подтверждение. 1 - установить, 0 - назад к учётной записи. */
static int screen_confirm(const char *name) {
    clear_screen();
    cur_at(0, 0, ATTR_GREEN);
    cur_puts("VitaminOS26 Installer");
    cur_at(1, 0, 0x07);
    cur_puts("Шаг 4 из 4: проверьте и подтвердите установку.");

    int row = 3;
    cur_at(row++, 2, 0x07);
    cur_puts("Диск: ");
    cur_puts(disks[sel_disk].name);
    cur_puts(" - ");
    cur_dec(disks[sel_disk].mib);
    cur_puts(" МиБ");
    if (disks[sel_disk].model[0]) {
        cur_puts(", ");
        cur_puts(disks[sel_disk].model);
    }
    cur_at(row++, 2, 0x07);
    cur_puts("Пользователь: ");
    cur_puts(name);
    cur_at(row++, 2, 0x07);
    cur_puts("Программ: ");
    cur_dec((unsigned int)count_selected());
    cur_puts(" из ");
    cur_dec((unsigned int)nprogs);
    row++;

    cur_at(row++, 2, ATTR_RED);
    cur_puts("Всё, что сейчас есть на диске, будет стёрто.");
    cur_at(row++, 2, 0x07);
    cur_puts("Enter - установить, Esc - назад.");
    for (;;) {
        int k = menu_key();
        if (k == K_ENTER)
            return 1;
        if (k == K_ESC)
            return 0;
    }
}

static void wipe(char *buf, int size) {
    for (int i = 0; i < size; i++)
        buf[i] = '\0';
}

/* ─── Установка ───────────────────────────────────────────────────────── */

static void build_drop(char *buf, int max) {
    int n = 0;
    buf[0] = '\0';
    for (int i = 0; i < nprogs; i++) {
        if (keep[i])
            continue;
        int j = 0;
        while (progs[i][j] && n < max - 2) {
            buf[n++] = progs[i][j++];
        }
        if (n < max - 1)
            buf[n++] = '\n';
    }
    buf[n] = '\0';
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    (void)argc;
    (void)argv;
    (void)vga_offset;

    vga_read_grid();

    if (abi_getuid() != 0) {
        clear_screen();
        cur_at(0, 0, ATTR_RED);
        cur_puts("installer: нужны права root, запустите через sudouser");
        return;
    }

    int n = abi_disk_list(disks, MAX_DISKS);
    ndisks = n < 0 ? 0 : (n > MAX_DISKS ? MAX_DISKS : n);

    static char binbuf[2048];
    int len = abi_bin_list(binbuf, sizeof binbuf);
    nprogs = 0;
    if (len > 0) {
        int i = 0;
        while (i < len && nprogs < MAX_PROGS) {
            int j = 0;
            while (i < len && binbuf[i] != '\n' && j < NAME_LEN - 1)
                progs[nprogs][j++] = binbuf[i++];
            while (i < len && binbuf[i] != '\n')
                i++;
            if (i < len && binbuf[i] == '\n')
                i++;
            if (j == 0)
                continue;
            progs[nprogs][j] = '\0';
            keep[nprogs] = 1;
            nprogs++;
        }
    }

    has_target = 0;
    sel_disk = 0;
    for (int i = 0; i < ndisks; i++) {
        if (!disks[i].live) {
            if (!has_target)
                sel_disk = i;
            has_target = 1;
        }
    }
    sel_prog = 0;

    static char name[64];
    static char pass[128];
    static char again[128];
    static char drop[1024];

    for (;;) {
        if (!screen_disk())
            return;

        /* Шаги 2-4 можно проходить назад: Esc на экране программ возвращает
         * к диску, Esc на учётной записи - к программам, Esc на подтверждении
         * - обратно к учётной записи. */
        int go_install = 0;
        while (!go_install) {
            if (!screen_programs())
                break;

            for (;;) {
                if (ask_account(name, pass, again) < 0) {
                    wipe(name, sizeof name);
                    wipe(pass, sizeof pass);
                    wipe(again, sizeof again);
                    break;
                }
                if (screen_confirm(name)) {
                    go_install = 1;
                    break;
                }
            }
        }
        if (!go_install)
            continue;

        build_drop(drop, sizeof drop);

        clear_screen();
        cur_at(0, 0, ATTR_GREEN);
        cur_puts("VitaminOS26 Installer");
        cur_at(2, 0, 0x07);
        cur_puts("Установка... не выключайте питание.");
        settle_ticks(3);

        int r = abi_install(disks[sel_disk].index, drop, name, pass);
        wipe(pass, sizeof pass);
        wipe(again, sizeof again);

        clear_screen();
        cur_at(0, 0, ATTR_GREEN);
        cur_puts("VitaminOS26 Installer");
        if (r == 0) {
            cur_at(2, 0, ATTR_GREEN);
            cur_puts("Готово. Перезагрузка...");
            wipe(name, sizeof name);
            settle_ticks(3);
            abi_reboot();
            return;
        }

        cur_at(2, 0, ATTR_RED);
        cur_puts("Ошибка установки (код ");
        if (r < 0) {
            cur_putc('-');
            cur_dec((unsigned int)(-r));
        } else {
            cur_dec((unsigned int)r);
        }
        cur_puts(").");
        cur_at(3, 0, 0x07);
        cur_puts("Данные на целевом диске могли остаться нетронутыми.");
        wait_enter();
        wipe(name, sizeof name);
    }
}
