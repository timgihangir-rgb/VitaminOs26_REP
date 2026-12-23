/* programs/ttytest/main.c — проверка ядерного TTY без графики.
 *
 * Запускается из текстового шелла (у самой программы TTY_NONE, поэтому её
 * собственный vu_puts пишет в VGA). Открывает TTY, общается с kernel-задачей
 * шелла через master-канал и печатает PASS/FAIL в текстовый экран.
 *
 * Для проверки пароля образ должен содержать учётную запись tim:testpass123
 * (см. tools/mkfs.py --user). */

#include "../common/vitauser.h"

#define OUT_MAX 4096
#define TTY_LINE_MAX 256

static char out[OUT_MAX];
static unsigned int out_len;
static char cmd[TTY_LINE_MAX];

static void report(int ok, const char *name) {
    vu_puts(ok ? "[PASS] " : "[FAIL] ", ok ? ATTR_GREEN : ATTR_RED);
    vu_puts(name, ATTR_WHITE);
    vu_puts("\n", ATTR_WHITE);
}

static unsigned int contains(const char *needle) {
    unsigned int i, n = 0;
    while (needle[n]) n++;
    if (n == 0 || n > out_len) return 0;
    for (i = 0; i + n <= out_len; i++) {
        unsigned int j;
        for (j = 0; j < n; j++)
            if (out[i + j] != needle[j]) break;
        if (j == n) return 1;
    }
    return 0;
}

static void drain(int tty, unsigned int limit) {
    unsigned int waited = 0;
    while (out_len < limit && waited < 1500) {
        int n = out_len < OUT_MAX - 1
            ? abi_tty_read(tty, out + out_len, OUT_MAX - 1 - out_len)
            : 0;
        if (n > 0) {
            out_len += (unsigned int)n;
            out[out_len] = 0;
            waited = 0;
            continue;
        }
        abi_sleep(abi_ticks() + 1);
        waited++;
    }
    out[out_len] = 0;
}

static void send(int tty, const char *s, unsigned int len) {
    unsigned int done = 0;
    while (done < len) {
        int n = abi_tty_write(tty, s + done, len - done);
        if (n <= 0) {
            abi_sleep(abi_ticks() + 1);
            continue;
        }
        done += (unsigned int)n;
    }
}

static void send_str(int tty, const char *s) {
    unsigned int n = 0;
    while (s[n]) n++;
    send(tty, s, n);
}

static unsigned int task_count(void) {
    struct vu_sysinfo info;
    if (abi_sysinfo(&info, sizeof info) < 0)
        return 0;
    return info.task_count;
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    int tty, i, ok;
    unsigned int base_tasks, after_tasks;
    (void)argc; (void)argv;
    vu_init(vga_offset);

    base_tasks = task_count();
    tty = abi_tty_open();
    ok = (tty >= 0);
    report(ok, "tty_open");
    if (!ok)
        VU_EXIT_CODE(1);

    /* 1. echo hello: эхо ввода + вывод команды, ONLCR (\r\n). */
    out_len = 0; out[0] = 0;
    send_str(tty, "echo hello\n");
    drain(tty, 200);
    report(contains("echo hello") && contains("hello\r\n"), "echo hello + echo/ONLCR");

    /* 2. Кириллица в UTF-8 по всему пути. */
    out_len = 0; out[0] = 0;
    send_str(tty, "echo \xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82\n");
    drain(tty, 300);
    report(contains("\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82"), "utf8 echo");

    /* 3. clear: ESC[2J / ESC[H. */
    out_len = 0; out[0] = 0;
    send_str(tty, "clear\n");
    drain(tty, 200);
    report(contains("\x1b[2J") || contains("\x1b[H"), "clear ANSI");

    /* 4. sudo -v: приглашение пароля, пароль без эха, возврат к приглашению. */
    out_len = 0; out[0] = 0;
    send_str(tty, "sudo -v\n");
    drain(tty, 120);
    ok = contains("[sudouser] password");
    report(ok, "sudo password prompt");
    if (ok) {
        send_str(tty, "testpass123\n");
        drain(tty, 400);
        report(!contains("testpass123") && !contains("Sorry"),
               "sudo password no echo + auth");
    }

    /* 5. Ctrl+C прерывает долгую foreground-программу. */
    out_len = 0; out[0] = 0;
    send_str(tty, "run termtest loop\n");
    drain(tty, 140);
    send(tty, "\x03", 1);
    out_len = 0; out[0] = 0;
    drain(tty, 160);
    report(contains("^C"), "ctrl+c interrupt");

    /* 6. Чужой доступ к TTY и неверные указатели не роняют ядро. */
    report(abi_tty_read((int)TTY_NONE, cmd, sizeof cmd) < 0 &&
           abi_tty_poll((int)TTY_NONE) < 0 &&
           abi_read(0, (void *)0x1234, 16) < 0 &&
           abi_write(1, (void *)0x1234, 16) < 0,
           "bad id/pointer rejected");

    /* 7. Закрытие TTY и 30 повторов — без утечки слотов задач. */
    abi_tty_close(tty);
    after_tasks = task_count();
    report(after_tasks == base_tasks, "close releases tasks");

    for (i = 0; i < 30; i++) {
        int t = abi_tty_open();
        if (t < 0) { report(0, "30x open/close"); break; }
        send_str(t, "echo ok\n");
        out_len = 0; out[0] = 0;
        drain(t, 16);
        abi_tty_close(t);
    }
    after_tasks = task_count();
    report(after_tasks == base_tasks, "30x open/close no slot leak");

    VU_EXIT_CODE(0);
}
