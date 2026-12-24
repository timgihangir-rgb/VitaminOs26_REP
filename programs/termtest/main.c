/* programs/termtest/main.c — генератор проверочных последовательностей
 * для терминала и долгая программа для проверки Ctrl+C. */

#include "../common/vitauser.h"

static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void wr(const char *s) {
    unsigned int n = 0;
    while (s[n]) n++;
    while (n > 0) {
        long w = abi_write(1, s, n);
        if (w <= 0) break;
        s += w;
        n -= (unsigned int)w;
    }
}

static void wr_attr(const char *s, char attr) {
    vu_puts(s, attr);
}

static void num(unsigned int v, char out[12]) {
    unsigned int n = 0, i;
    if (v == 0) { out[0] = '0'; out[1] = 0; return; }
    while (v > 0 && n < 10) { out[n++] = (char)('0' + v % 10); v /= 10; }
    for (i = 0; i < n; i++) out[i] = (char)out[n - 1 - i];
    out[n] = 0;
}

static void test_cursor(void) {
    wr("\x1b[2J\x1b[H");
    wr_attr("CURSOR TEST\n", ATTR_CYAN);
    wr("ABCDEFGH\x1b[2DXY\r\n");           /* CUB + CR/LF */
    wr("12345678\x1b[5GZ\r\n");            /* CHA */
    wr("row1\nrow2\nrow3\x1b[2A\x1b[3CHI\r\n"); /* CUU + CUF */
    wr("line\x1b[1B\x1b[2K");              /* CUD + EL */
    wr("\x1b[10;1H\x1b[sSAVED\x1b[uRESTORED\r\n"); /* CUP + save/restore */
    wr("\x1b[15;10H\x1b[1;20r");           /* DECSTBM region + CUP */
    wr("REGION-TOP\r\nREGION-BOT\r\n");
    wr("\x1b[r\x1b[20;1H");                /* reset region */
    wr("ED-0-BEFORE-THIS\x1b[1J\x1b[20;1H"); /* ED 1 */
    wr("AFTER\r\n");
}

static void test_alt(void) {
    wr("MAIN-BEFORE\r\n");
    wr("\x1b[?1049h\x1b[2J\x1b[H");
    wr_attr("ALTERNATE SCREEN\n", ATTR_GREEN);
    wr("ALT-CONTENT\n");
    abi_sleep(abi_ticks() + 700);
    wr("\x1b[?1049l");
    wr("MAIN-AFTER\r\n");
}

static void test_lines(unsigned int n) {
    char buf[32];
    unsigned int i;
    for (i = 1; i <= n; i++) {
        num(i, buf);
        wr("scrollback line ");
        wr(buf);
        wr("\r\n");
    }
}

static void test_dsr(void) {
    unsigned long saved = (unsigned long)abi_tty_ioctl(0, TTY_IOCTL_GET_FLAGS, 0);
    char rep[32];
    int n = 0;
    unsigned long deadline;
    abi_tty_ioctl(0, TTY_IOCTL_SET_FLAGS, TTY_ONLCR);
    wr("\x1b[6n");
    deadline = abi_ticks() + 300;
    while (n < 30 && abi_ticks() < deadline) {
        char c = 0;
        long r = abi_read(0, &c, 1);
        if (r > 0) {
            rep[n++] = c;
            if (c == 'R') break;
        } else {
            abi_sleep(abi_ticks() + 1);
        }
    }
    abi_tty_ioctl(0, TTY_IOCTL_SET_FLAGS, saved);
    if (n > 4 && rep[0] == 0x1B && rep[1] == '[' && rep[n - 1] == 'R')
        wr_attr("DSR OK\n", ATTR_GREEN);
    else
        wr_attr("DSR FAIL\n", ATTR_RED);
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    const char *mode = argc > 1 ? argv[1] : "help";
    vu_init(vga_offset);

    if (streq(mode, "loop")) {
        vu_puts("termtest: loop (Ctrl+C to stop)\n", ATTR_CYAN);
        for (;;)
            abi_sleep(abi_ticks() + 50);
    }
    if (streq(mode, "utf8")) {
        vu_puts("ASCII: ABC 0123\n", ATTR_WHITE);
        vu_puts("CP1251: \xCF\xF0\xE8\xE2\xE5\xF2 \xEC\xE8\xF0\n", ATTR_GREEN);
        vu_puts("UTF8: \xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 "
                "\xD0\xBC\xD0\xB8\xD1\x80\n", ATTR_CYAN);
        VU_EXIT();
    }
    if (streq(mode, "colors")) {
        vu_puts("white\n", ATTR_WHITE);
        vu_puts("green\n", ATTR_GREEN);
        vu_puts("cyan\n", ATTR_CYAN);
        vu_puts("red\n", ATTR_RED);
        VU_EXIT();
    }
    if (streq(mode, "cursor")) { test_cursor(); VU_EXIT(); }
    if (streq(mode, "alt")) { test_alt(); VU_EXIT(); }
    if (streq(mode, "lines")) {
        unsigned int n = (argc > 2 && argv[2][0] >= '0' && argv[2][0] <= '9')
            ? (unsigned int)(argv[2][0] - '0') : 60;
        test_lines(n);
        VU_EXIT();
    }
    if (streq(mode, "dsr")) { test_dsr(); VU_EXIT(); }
    vu_puts("usage: termtest loop|utf8|colors|cursor|alt|lines N|dsr\n", ATTR_WHITE);
    VU_EXIT();
}
