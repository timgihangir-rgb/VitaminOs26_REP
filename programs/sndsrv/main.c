/* programs/sndsrv/main.c — звуковой сервер VitaminOS26 (аналог PulseAudio/PipeWire).
 *
 * Запускается после входа пользователя как desktop-служба из /etc/rc.conf.
 * Читает личный ~/audio.conf (fallback /etc/audio.conf), проигрывает
 * стартовый джингл или ~/startup.wav, а затем микширует PCM-потоки клиентов
 * (Doom, `audio play`) и отдаёт результат ядерному драйверу AC'97.
 *
 * Формат микса и клиентских потоков: 48000 Гц, stereo, s16le.
 * На PC speaker (если AC'97 не найден) сервер играет только стартовую
 * мелодию через SYS_AUDIO_TONE. */

#include "../common/vitauser.h"
#include "../common/audio.h"
#include "../common/gfx.h"

#define MIX_FRAMES 1024
#define MIX_BYTES  (MIX_FRAMES * 4)

struct jingle_note {
    unsigned short freq;
    unsigned short ms;
};

static const struct jingle_note jingle[] = {
    {523, 150}, {659, 150}, {784, 150}, {1047, 300},
    {784, 140}, {1047, 140}, {1319, 420}, {0, 70},
    {440, 150}, {523, 150}, {659, 150}, {880, 300},
    {784, 140}, {659, 140}, {523, 420}, {0, 80}
};

static int startup_mode; /* 0 none, 1 wav, 2 builtin */
static struct wav_stream startup_wav;

static int jingle_idx;
static unsigned int jingle_pos;
static unsigned int jingle_len;
static unsigned long long jingle_phase;
static unsigned long long jingle_inc;

static int jingle_active(void) {
    return jingle_idx < (int)(sizeof(jingle) / sizeof(jingle[0]));
}

static void jingle_note_begin(void) {
    jingle_phase = 0;
    jingle_inc = ((unsigned long long)jingle[jingle_idx].freq << 32) / 48000ULL;
    jingle_len = jingle[jingle_idx].ms * 48u;
}

static void jingle_start(void) {
    jingle_idx = 0;
    jingle_pos = 0;
    jingle_note_begin();
}

static int jingle_block(short *out, int frames) {
    int i;
    for (i = 0; i < frames; i++) {
        int v = 0;
        while (jingle_idx < (int)(sizeof(jingle) / sizeof(jingle[0])) &&
               jingle_pos >= jingle_len) {
            jingle_idx++;
            jingle_pos = 0;
            if (jingle_idx < (int)(sizeof(jingle) / sizeof(jingle[0])))
                jingle_note_begin();
        }
        if (!jingle_active())
            break;
        {
            unsigned int freq = jingle[jingle_idx].freq;
            if (freq != 0) {
                unsigned int p;
                int env;
                jingle_phase += jingle_inc;
                p = (unsigned int)(jingle_phase >> 16);
                v = (p < 32768 ? (int)p : 65535 - (int)p) - 16384;
                /* Короткая атака/затухание, чтобы не было щелчков. */
                env = (int)jingle_len / 12;
                if (env < 1)
                    env = 1;
                if ((int)jingle_pos < env)
                    v = v * (int)jingle_pos / env;
                else if ((int)(jingle_len - jingle_pos) < env)
                    v = v * (int)(jingle_len - jingle_pos) / env;
            }
        }
        out[i * 2] = (short)v;
        out[i * 2 + 1] = (short)v;
        jingle_pos++;
    }
    for (; i < frames; i++) {
        out[i * 2] = 0;
        out[i * 2 + 1] = 0;
    }
    return jingle_active();
}

static void pcspk_jingle(const struct audio_conf *c) {
    int i;
    if (!c->enabled || c->muted || !c->startup_sound || !c->startup_builtin)
        return;
    for (i = 0; i < (int)(sizeof(jingle) / sizeof(jingle[0])); i++) {
        abi_audio_tone(jingle[i].freq ? jingle[i].freq : 0u);
        abi_sleep(abi_ticks() + (unsigned long long)jingle[i].ms);
    }
    abi_audio_tone(0);
}

static int startup_open(const struct audio_conf *c) {
    char home[128], path[256];
    if (!c->enabled || !c->startup_sound)
        return 0;
    if (c->startup_file[0] == '/') {
        ac_copy(path, sizeof(path), c->startup_file);
    } else if (audio_home_dir(home, sizeof(home))) {
        ac_copy(path, sizeof(path), home);
        {
            int l = 0;
            while (path[l])
                l++;
            if (l + 1 < (int)sizeof(path) - 1) {
                path[l++] = '/';
                path[l] = 0;
                ac_copy(path + l, sizeof(path) - l, c->startup_file);
            }
        }
    } else {
        return 0;
    }
    if (wav_open(path, &startup_wav)) {
        startup_mode = 1;
        return 1;
    }
    if (c->startup_file[0] != '/') {
        /* Если личного ~/startup.wav нет — берём системный /etc/startup.wav. */
        ac_copy(path, sizeof(path), "/etc/");
        {
            int l = 0;
            while (path[l])
                l++;
            ac_copy(path + l, sizeof(path) - l, c->startup_file);
        }
        if (wav_open(path, &startup_wav)) {
            startup_mode = 1;
            return 1;
        }
    }
    if (c->startup_builtin) {
        jingle_start();
        startup_mode = 2;
        return 1;
    }
    return 0;
}

static int parse_config_block(const struct audio_conf *c, int *left,
                              int *right) {
    int vol = c->enabled && !c->muted ? c->volume : 0;
    if (vol < 0)
        vol = 0;
    if (vol > 100)
        vol = 100;
    *left = vol;
    *right = vol;
    return vol;
}

static short clamp16(int v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (short)v;
}

/* ─── Иконка аудио в трее и меню с ползунком громкости ───────────────── */
static volatile struct gfx_tray_icon *audio_tray;
static unsigned int tray_click_last;
static unsigned int tray_value_last;
static int tray_dirty;
static unsigned long long tray_dirty_at;

static int tray_effective_volume(const struct audio_conf *c) {
    if (!c->enabled || c->muted)
        return 0;
    return c->volume;
}

static void tray_sync_visual(const struct audio_conf *c) {
    int want;
    if (!audio_tray)
        return;
    want = tray_effective_volume(c);
    if (audio_tray->value != want) {
        audio_tray->value = want;
        UI->tray_seq = UI->tray_seq + 1;
    }
}

static void tray_register(const struct audio_conf *c) {
    if (audio_tray || UI->magic != UI_MAGIC)
        return;
    audio_tray = gfx_tray_register(WIN_ICON_AUDIO, "Volume",
                                   TRAY_MENU_SLIDER,
                                   tray_effective_volume(c), 0, 100);
    if (audio_tray) {
        tray_click_last = audio_tray->click_seq;
        tray_value_last = audio_tray->value_seq;
        UI->tray_seq = UI->tray_seq + 1;
    }
}

static void tray_poll(struct audio_conf *c, int *cfg_changed) {
    unsigned long long now = abi_ticks();
    if (!audio_tray) {
        if (UI->magic == UI_MAGIC)
            tray_register(c);
        return;
    }
    if (!audio_tray->used) {
        audio_tray = 0;
        return;
    }
    if (audio_tray->click_seq != tray_click_last) {
        tray_click_last = audio_tray->click_seq;
        audio_tray->menu_open = audio_tray->menu_open ? 0 : 1;
        UI->tray_seq = UI->tray_seq + 1;
        tray_sync_visual(c);
    }
    if (audio_tray->value_seq != tray_value_last) {
        int v = audio_tray->value;
        tray_value_last = audio_tray->value_seq;
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        if (c->volume != v || c->muted || !c->enabled) {
            c->volume = v;
            c->muted = 0;
            c->enabled = 1;
            *cfg_changed = 1;
            tray_dirty = 1;
            tray_dirty_at = now;
        }
    }
    if (tray_dirty && now >= tray_dirty_at + 120) {
        if (audio_conf_save(c))
            tray_dirty = 0;
        else
            tray_dirty_at = now;
    }
}

static void run_ac97(void) {
    static int acc_l[MIX_FRAMES];
    static int acc_r[MIX_FRAMES];
    static short block[MIX_FRAMES * 2];
    static unsigned char stream_buf[8][MIX_BYTES];
    static int stream_len[8];
    static unsigned char out[MIX_BYTES];
    static int out_pos, out_len;
    struct audio_conf conf;
    unsigned long long last_cfg = 0;
    int s;
    for (s = 0; s < 8; s++)
        stream_len[s] = 0;

    audio_conf_load(&conf);
    tray_register(&conf);
    startup_mode = 0;
    startup_open(&conf);
    last_cfg = abi_ticks();
    out_pos = out_len = 0;

    for (;;) {
        unsigned long long now = abi_ticks();
        int cfg_changed = 0;
        tray_poll(&conf, &cfg_changed);
        if (cfg_changed)
            last_cfg = now;
        if (!tray_dirty && now - last_cfg >= 250) {
            struct audio_conf nc;
            audio_conf_load(&nc);
            conf.volume = nc.volume;
            conf.muted = nc.muted;
            conf.enabled = nc.enabled;
            last_cfg = now;
            if (audio_tray && audio_tray->value_seq == tray_value_last)
                tray_sync_visual(&conf);
        }
        if (out_pos < out_len) {
            long w = abi_audio_write(out + out_pos,
                                     (unsigned long)(out_len - out_pos));
            if (w > 0) {
                out_pos += (int)w;
                if (out_pos >= out_len)
                    out_pos = out_len = 0;
                continue;
            }
            abi_sleep(abi_ticks() + 1);
            continue;
        }
        {
            int i, any = 0;
            for (i = 0; i < MIX_FRAMES; i++) {
                acc_l[i] = 0;
                acc_r[i] = 0;
            }
            if (startup_mode == 1) {
                wav_read_48k(&startup_wav, block, MIX_FRAMES);
                for (i = 0; i < MIX_FRAMES; i++) {
                    acc_l[i] += block[i * 2];
                    acc_r[i] += block[i * 2 + 1];
                }
                any = 1;
                if (startup_wav.out_done >= startup_wav.total_out) {
                    wav_close(&startup_wav);
                    startup_mode = 0;
                }
            } else if (startup_mode == 2) {
                if (!jingle_block(block, MIX_FRAMES))
                    startup_mode = 0;
                for (i = 0; i < MIX_FRAMES; i++) {
                    acc_l[i] += block[i * 2];
                    acc_r[i] += block[i * 2 + 1];
                }
                any = 1;
            }
            for (s = 0; s < 8; s++) {
                while (stream_len[s] < MIX_BYTES) {
                    long n = abi_audio_stream_read(
                        s, stream_buf[s] + stream_len[s],
                        (unsigned long)(MIX_BYTES - stream_len[s]));
                    if (n > 0) {
                        stream_len[s] += (int)n;
                    } else {
                        if (n < 0)
                            stream_len[s] = 0;
                        break;
                    }
                }
                if (stream_len[s] >= MIX_BYTES) {
                    int k;
                    const short *sp = (const short *)stream_buf[s];
                    for (k = 0; k < MIX_FRAMES; k++) {
                        acc_l[k] += sp[k * 2];
                        acc_r[k] += sp[k * 2 + 1];
                    }
                    stream_len[s] = 0;
                    any = 1;
                }
            }
            if (!any) {
                abi_audio_write(0, 0);
                abi_sleep(abi_ticks() + 1);
                continue;
            }
            {
                int vol_l, vol_r;
                short *dst = (short *)out;
                parse_config_block(&conf, &vol_l, &vol_r);
                for (i = 0; i < MIX_FRAMES; i++) {
                    int l = acc_l[i] * vol_l / 100;
                    int r = acc_r[i] * vol_r / 100;
                    /* Маленький dither не нужен: применяем только gain. */
                    dst[i * 2] = clamp16(l);
                    dst[i * 2 + 1] = clamp16(r);
                }
            }
            out_pos = 0;
            out_len = MIX_BYTES;
        }
    }
}

static void run_pcspk(void) {
    struct audio_conf conf;
    int cfg_changed;
    audio_conf_load(&conf);
    tray_register(&conf);
    pcspk_jingle(&conf);
    for (;;) {
        cfg_changed = 0;
        tray_poll(&conf, &cfg_changed);
        abi_sleep(abi_ticks() + 50);
        if (!tray_dirty) {
            audio_conf_load(&conf);
            if (audio_tray && audio_tray->value_seq == tray_value_last)
                tray_sync_visual(&conf);
        }
    }
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    struct vu_audio_info info;
    (void)argc;
    (void)argv;
    (void)vga_offset;
    if (abi_audio_info(&info) != 0)
        return;
    if (info.backend == AUDIO_BACKEND_AC97)
        run_ac97();
    else if (info.backend == AUDIO_BACKEND_PCSPK)
        run_pcspk();
}
