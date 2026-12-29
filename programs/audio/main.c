/* programs/audio/main.c — управление звуком VitaminOS26.
 *
 * Команда редактирует личный ~/audio.conf (fallback /etc/audio.conf):
 *   audio                  статус (бэкенд драйвера, конфиг, сервер)
 *   audio show             показать файл настроек
 *   audio vol 0..100       громкость
 *   audio mute on|off      приглушение
 *   audio startup on|off   стартовый джингл
 *   audio builtin on|off   встроенная мелодия, если нет startup.wav
 *   audio file PATH        файл стартового WAV (относительно ~)
 *   audio play PATH        проиграть WAV через звуковой сервер
 *   audio tone FREQ MS     тестовый тон (48 кГц) */

#include "../common/vitauser.h"
#include "../common/audio.h"

static void put_str(const char *s) {
    vu_puts(s, ATTR_WHITE);
}

static void put_int(int v) {
    char buf[16];
    int i = 0;
    if (v < 0) {
        vu_put('-', ATTR_WHITE);
        v = -v;
    }
    if (v == 0)
        buf[i++] = '0';
    while (v > 0 && i < (int)sizeof(buf)) {
        buf[i++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (i > 0)
        vu_put(buf[--i], ATTR_WHITE);
}

static int parse_uint(const char *s, int *out) {
    int v = 0, any = 0;
    while (*s >= '0' && *s <= '9') {
        any = 1;
        v = v * 10 + (*s - '0');
        if (v > 1000000)
            return 0;
        s++;
    }
    while (*s == ' ' || *s == '\t')
        s++;
    if (!any || *s)
        return 0;
    *out = v;
    return 1;
}

static int bool_arg(const char *s, int *out) {
    if (ac_streq(s, "on") || ac_streq(s, "yes") || ac_streq(s, "1")) {
        *out = 1;
        return 1;
    }
    if (ac_streq(s, "off") || ac_streq(s, "no") || ac_streq(s, "0")) {
        *out = 0;
        return 1;
    }
    return 0;
}

static int server_running(void) {
    struct vu_proc procs[64];
    int n = abi_proc_list(procs, 64);
    int i;
    for (i = 0; i < n && i < 64; i++) {
        if (procs[i].state != 3 && ac_streq(procs[i].name, "sndsrv"))
            return 1;
    }
    return 0;
}

static const char *backend_name(unsigned int b) {
    if (b == AUDIO_BACKEND_AC97)
        return "AC'97 (PCM 48000 stereo s16le)";
    if (b == AUDIO_BACKEND_PCSPK)
        return "PC speaker (tone fallback)";
    return "none";
}

static void cmd_status(void) {
    struct vu_audio_info info;
    struct audio_conf c;
    char path[160];
    int have_info = abi_audio_info(&info) == 0;
    audio_conf_load(&c);
    put_str("Audio backend: ");
    put_str(have_info ? backend_name(info.backend) : "unavailable");
    put_str("\nConfig: ");
    if (audio_conf_path(path, sizeof(path)))
        put_str(path);
    else
        put_str("(none)");
    put_str("\nServer (sndsrv): ");
    put_str(server_running() ? "running" : "stopped");
    put_str("\nEnabled: ");
    put_str(c.enabled ? "on" : "off");
    put_str("\nVolume: ");
    put_int(c.volume);
    put_str("\nMuted: ");
    put_str(c.muted ? "on" : "off");
    put_str("\nStartup sound: ");
    put_str(c.startup_sound ? "on" : "off");
    put_str(" (builtin: ");
    put_str(c.startup_builtin ? "on" : "off");
    put_str(")\nStartup file: ");
    put_str(c.startup_file);
    put_str("\n");
}

static void cmd_show(void) {
    static char buf[AUDIO_CONF_MAX];
    char path[160];
    int n = -1;
    if (audio_conf_path(path, sizeof(path)))
        n = audio_conf_read_file(path, buf, sizeof(buf));
    if (n <= 0) {
        ac_copy(path, sizeof(path), "/etc/audio.conf");
        n = audio_conf_read_file(path, buf, sizeof(buf));
    }
    if (n <= 0) {
        put_str("audio: no config file\n");
        return;
    }
    put_str("# ");
    put_str(path);
    put_str("\n");
    put_str(buf);
    if (n > 0 && buf[n - 1] != '\n')
        put_str("\n");
}

static void save_and_report(const struct audio_conf *c) {
    if (!audio_conf_save(c)) {
        put_str("audio: cannot save config\n");
        return;
    }
    put_str("saved; sound server reloads volume/mute automatically\n");
}

static void cmd_play(const char *path) {
    static struct wav_stream w;
    static short block[1024 * 2];
    int sid;
    if (!wav_open(path, &w)) {
        put_str("audio: cannot open WAV (need PCM 8/16-bit mono/stereo)\n");
        return;
    }
    sid = abi_audio_stream_open();
    if (sid < 0) {
        wav_close(&w);
        put_str("audio: no audio stream available\n");
        return;
    }
    while (w.out_done < w.total_out) {
        unsigned char *p = (unsigned char *)block;
        int off = 0;
        wav_read_48k(&w, block, 1024);
        while (off < 4096) {
            long wr = abi_audio_stream_write(p + off,
                                             (unsigned long)(4096 - off));
            if (wr > 0) {
                off += (int)wr;
            } else {
                abi_sleep(abi_ticks() + 1);
            }
        }
    }
    /* Даём серверу забрать последние блоки из кольца потока. */
    abi_sleep(abi_ticks() + 350);
    abi_audio_stream_close();
    wav_close(&w);
}

static void cmd_tone(int freq, int ms) {
    struct vu_audio_info info;
    if (abi_audio_info(&info) != 0)
        return;
    if (info.backend == AUDIO_BACKEND_PCSPK) {
        abi_audio_tone((unsigned int)freq);
        abi_sleep(abi_ticks() + (unsigned long long)ms);
        abi_audio_tone(0);
        return;
    }
    if (info.backend == AUDIO_BACKEND_AC97) {
        static short block[1024 * 2];
        int sid = abi_audio_stream_open();
        int total = ms * 48;
        unsigned long long phase = 0;
        if (sid < 0)
            return;
        while (total > 0) {
            int frames = total > 1024 ? 1024 : total;
            int i;
            unsigned char *p = (unsigned char *)block;
            unsigned long long inc =
                ((unsigned long long)freq << 32) / 48000ULL;
            for (i = 0; i < frames; i++) {
                int v = 0;
                if (freq > 0) {
                    unsigned int q;
                    phase += inc;
                    q = (unsigned int)(phase >> 16);
                    v = (q < 32768 ? (int)q : 65535 - (int)q) - 16384;
                }
                block[i * 2] = (short)v;
                block[i * 2 + 1] = (short)v;
            }
            for (i = frames; i < 1024; i++) {
                block[i * 2] = 0;
                block[i * 2 + 1] = 0;
            }
            {
                int off = 0;
                while (off < 4096) {
                    long wr = abi_audio_stream_write(
                        p + off, (unsigned long)(4096 - off));
                    if (wr > 0)
                        off += (int)wr;
                    else
                        abi_sleep(abi_ticks() + 1);
                }
            }
            total -= frames;
        }
        abi_sleep(abi_ticks() + 350);
        abi_audio_stream_close();
    }
}

static void cmd_help(void) {
    put_str("Usage: audio [status|show|vol N|mute on|off|startup on|off|\n"
            "              builtin on|off|file PATH|play PATH|tone FREQ MS]\n");
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    struct audio_conf c;
    vu_init(vga_offset);
    audio_conf_load(&c);
    if (argc < 2 || ac_streq(argv[1], "status")) {
        cmd_status();
        VU_EXIT();
    }
    if (ac_streq(argv[1], "help") || ac_streq(argv[1], "--help") ||
        ac_streq(argv[1], "-h")) {
        cmd_help();
        VU_EXIT();
    }
    if (ac_streq(argv[1], "show")) {
        cmd_show();
        VU_EXIT();
    }
    if (ac_streq(argv[1], "vol")) {
        int v;
        if (argc < 3 || !parse_uint(argv[2], &v) || v > 100) {
            put_str("audio: vol expects 0..100\n");
            VU_EXIT_CODE(1);
        }
        c.volume = v;
        save_and_report(&c);
        VU_EXIT();
    }
    if (ac_streq(argv[1], "mute")) {
        int v;
        if (argc < 3 || !bool_arg(argv[2], &v)) {
            put_str("audio: mute expects on/off\n");
            VU_EXIT_CODE(1);
        }
        c.muted = v;
        save_and_report(&c);
        VU_EXIT();
    }
    if (ac_streq(argv[1], "startup")) {
        int v;
        if (argc < 3 || !bool_arg(argv[2], &v)) {
            put_str("audio: startup expects on/off\n");
            VU_EXIT_CODE(1);
        }
        c.startup_sound = v;
        save_and_report(&c);
        VU_EXIT();
    }
    if (ac_streq(argv[1], "builtin")) {
        int v;
        if (argc < 3 || !bool_arg(argv[2], &v)) {
            put_str("audio: builtin expects on/off\n");
            VU_EXIT_CODE(1);
        }
        c.startup_builtin = v;
        save_and_report(&c);
        VU_EXIT();
    }
    if (ac_streq(argv[1], "file")) {
        if (argc < 3) {
            put_str("audio: file expects PATH\n");
            VU_EXIT_CODE(1);
        }
        ac_copy(c.startup_file, sizeof(c.startup_file), argv[2]);
        save_and_report(&c);
        VU_EXIT();
    }
    if (ac_streq(argv[1], "play")) {
        if (argc < 3) {
            put_str("audio: play expects PATH\n");
            VU_EXIT_CODE(1);
        }
        cmd_play(argv[2]);
        VU_EXIT();
    }
    if (ac_streq(argv[1], "tone")) {
        int freq = 440, ms = 300;
        if (argc >= 3)
            parse_uint(argv[2], &freq);
        if (argc >= 4)
            parse_uint(argv[3], &ms);
        cmd_tone(freq, ms);
        VU_EXIT();
    }
    put_str("audio: unknown command; try `audio help`\n");
    VU_EXIT_CODE(1);
}
