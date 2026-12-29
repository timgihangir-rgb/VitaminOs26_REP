/* sudouser: sudo и управление учётными записями в одной программе.
 *
 *   sudouser <программа> [аргументы...]   выполнить команду от root
 *   sudouser adduser <имя>                создать учётную запись
 *   sudouser removeuser <имя>             удалить учётную запись
 *   sudouser -v                           только проверить пароль
 *
 * Пароль текущего пользователя проверяет ядро (системный вызов auth): при
 * успехе оно поднимает uid этой задачи до root, поэтому отдельного setuid в
 * системе нет - иначе любая программа повысила бы себя сама.
 *
 * Управление учётками требует root. Если программа уже запущена от root
 * (например, через псевдоним `sudo adduser`), пароль не спрашивается; иначе
 * sudouser сам просит пароль текущего пользователя, как sudo.
 *
 * Домашний каталог удалённой учётки не трогается: под ним могут лежать нужные
 * данные, убрать его - осознанное действие администратора.
 *
 * ВАЖНО: `_start` обязан быть первой функцией в main.c - ядро выполняет
 * бинарник с самого первого байта. */

#include "../common/vitauser.h"

#define ATTEMPTS 3
#define PASS_MAX 65

static int ask_password(void);
static int do_adduser(const char *name);
static int do_removeuser(const char *name);
static void usage(void);

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    vu_init(vga_offset);

    /* sudo -v: только проверить пароль. Так шелл узнаёт, что права можно
     * поднимать, не запуская команду. */
    if (argc == 2 && vu_streq(argv[1], "-v")) {
        if (abi_getuid() == 0)
            VU_EXIT_CODE(0);
        if (!ask_password())
            VU_EXIT_CODE(1);
        VU_EXIT_CODE(0);
    }

    if (argc >= 2 && (vu_streq(argv[1], "adduser") ||
                      vu_streq(argv[1], "removeuser"))) {
        if (argc != 3) {
            usage();
            VU_EXIT_CODE(1);
        }
        int add = vu_streq(argv[1], "adduser");
        if (abi_getuid() != 0 && !ask_password())
            VU_EXIT_CODE(1);
        VU_EXIT_CODE(add ? do_adduser(argv[2]) : do_removeuser(argv[2]));
    }

    if (argc < 2) {
        usage();
        VU_EXIT_CODE(1);
    }

    if (abi_getuid() != 0 && !ask_password())
        VU_EXIT_CODE(1);

    /* Команду и её аргументы копируем в свой буфер: указатели на строки из
     * argv ядро прочитает уже после возврата отсюда, а исходные строки живут
     * на user-стеке шелла и в любой момент могут быть затёрты. */
    static char store[8][128];
    static const char *args[9];
    int n = 0;
    for (unsigned long i = 1; i < argc && n < 8; i++) {
        unsigned long j = 0;
        while (argv[i][j] && j < sizeof store[0] - 1) {
            store[n][j] = argv[i][j];
            j++;
        }
        store[n][j] = '\0';
        args[n] = store[n];
        n++;
    }

    int pid = abi_exec(store[0], (unsigned int)n, args);
    if (pid < 0) {
        vu_puts("sudouser: cannot run ", ATTR_RED);
        vu_puts(store[0], ATTR_WHITE);
        vu_puts("\n", ATTR_WHITE);
        VU_EXIT_CODE(1);
    }

    abi_wait((unsigned int)pid);
    /* Дочерняя команда/шелл могла рисовать ниже нашего курсора: берём
     * фактическую позицию, иначе шелл вернёт prompt на старую строку. */
    {
        unsigned long pos = (unsigned long)abi_ioctl(1, 0);
        if (pos != (unsigned long)-1) {
            vu_row = (unsigned int)(pos >> 16);
            vu_col = (unsigned int)(pos & 0xFFFF);
        }
    }
    VU_EXIT_CODE(0);
}

/* Спрашивает пароль текущего пользователя. Успех поднимает uid задачи до
 * root (это делает ядро). Три неудачи - отказ. */
static int ask_password(void) {
    char user[32];
    if (abi_whoami(user, sizeof user) <= 0)
        user[0] = '?';
    user[sizeof user - 1] = '\0';

    char pass[PASS_MAX];
    int ok = 0;
    for (int attempt = 0; attempt < ATTEMPTS; attempt++) {
        vu_puts("[sudouser] password for ", ATTR_CYAN);
        vu_puts(user, ATTR_WHITE);
        vu_puts(": ", ATTR_WHITE);
        vu_read_line(pass, sizeof pass, 0);
        vu_put('\n', ATTR_WHITE);
        if (abi_auth(pass) == 0) {
            ok = 1;
            break;
        }
        vu_puts("Sorry, try again.\n", ATTR_RED);
    }

    /* Пароль в дампе задачи не нужен. */
    for (unsigned i = 0; i < sizeof pass; i++)
        pass[i] = '\0';

    if (!ok) {
        vu_puts("sudouser: 3 incorrect password attempts\n", ATTR_RED);
        return 0;
    }
    return 1;
}

static int do_adduser(const char *name) {
    char pass[PASS_MAX];
    char again[PASS_MAX];

    vu_puts("New password for ", ATTR_CYAN);
    vu_puts(name, ATTR_WHITE);
    vu_puts(": ", ATTR_WHITE);
    vu_read_line(pass, sizeof pass, 0);
    vu_put('\n', ATTR_WHITE);
    vu_puts("Retype password: ", ATTR_WHITE);
    vu_read_line(again, sizeof again, 0);
    vu_put('\n', ATTR_WHITE);

    if (!vu_streq(pass, again)) {
        for (unsigned i = 0; i < sizeof pass; i++) {
            pass[i] = '\0';
            again[i] = '\0';
        }
        vu_puts("adduser: passwords do not match\n", ATTR_RED);
        return 1;
    }

    int r = abi_useradd(name, pass);
    for (unsigned i = 0; i < sizeof pass; i++) {
        pass[i] = '\0';
        again[i] = '\0';
    }

    if (r == 0) {
        vu_puts("user ", ATTR_GREEN);
        vu_puts(name, ATTR_WHITE);
        vu_puts(" created, home directory /home/", ATTR_WHITE);
        vu_puts(name, ATTR_WHITE);
        vu_puts("\n", ATTR_WHITE);
        return 0;
    }
    if (r == -3) {
        vu_puts("adduser: unusable name (letters, digits, dash, underscore)\n",
                ATTR_RED);
        return 1;
    }
    vu_puts("adduser: cannot create user (it exists already?)\n", ATTR_RED);
    return 1;
}

static int do_removeuser(const char *name) {
    if (abi_userdel(name) == 0) {
        vu_puts("user ", ATTR_GREEN);
        vu_puts(name, ATTR_WHITE);
        vu_puts(" removed\n", ATTR_WHITE);
        vu_puts("note: /home/", ATTR_CYAN);
        vu_puts(name, ATTR_CYAN);
        vu_puts(" was left in place\n", ATTR_CYAN);
        return 0;
    }
    vu_puts("removeuser: no such user, or it cannot be removed\n", ATTR_RED);
    return 1;
}

static void usage(void) {
    vu_puts("usage: sudouser <program> [arguments...]\n", ATTR_WHITE);
    vu_puts("       sudouser adduser <name>\n", ATTR_WHITE);
    vu_puts("       sudouser removeuser <name>\n", ATTR_WHITE);
    vu_puts("       sudouser -v\n", ATTR_WHITE);
}
