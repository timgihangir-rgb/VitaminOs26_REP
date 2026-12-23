/* programs/termtest/main.c — генератор проверочных последовательностей
 * для терминала и долгая программа для проверки Ctrl+C. */

#include "../common/vitauser.h"

static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    vu_init(vga_offset);
    const char *mode = argc > 1 ? argv[1] : "help";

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
    vu_puts("usage: termtest loop|utf8|colors\n", ATTR_WHITE);
    VU_EXIT();
}
