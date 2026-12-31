/* programs/player/main.c — графический проигрыватель аудиофайлов.
 *
 * Проигрывает WAV (PCM 8/16-bit mono/stereo) через звуковой сервер
 * sndsrv: programs/common/audio.h ресемплит поток в 48000 Гц stereo s16le,
 * а main.c порциями пишет PCM в клиентский поток ядра, не блокируя окно.
 *
 * Управление:
 *   Space / Enter  play / pause
 *   S              stop
 *   Left / Right   перемотка на 5 секунд
 *   Home / End     в начало / в конец
 *   mouse          кнопки и перетаскивание полосы прогресса
 *   q / F10        закрыть окно
 *
 * Аргументы: argv[1] — слот поверхности, argv[2] — путь к WAV-файлу.
 */

#include "../common/gfx.h"
#include "../common/vitauser.h"
#include "../common/openwith.h"
#include "../common/audio.h"

#define PL_BG      C_BTN_FACE
#define PL_LCD_BG  RGB(0x10, 0x10, 0x10)
#define PL_LCD_FG  RGB(0x00, 0xC8, 0x00)
#define PL_LCD_DIM RGB(0xA0, 0xC0, 0xA0)
#define STATUS_H   22
#define PCM_CHUNK  512
#define SEEK_STEP  (5ULL * 48000ULL)
#define PATH_MAX   256
#define NAME_MAX   96

static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;
static int focused;
static int cw, ch;
static int last_w = -1, last_h = -1;

static int panel_x, panel_y, panel_w, panel_h;
static int prog_x, prog_y, prog_w, prog_h;
static int btn_x[4], btn_y[4], btn_w[4], btn_h[4];
static int status_y;

static struct wav_stream wav;
static int have_track;
static int sid = -1;
static int playing;
static int ended;
static int seeking;
static unsigned long long seek_preview;
static short pcm_block[PCM_CHUNK * 2];
static int pcm_bytes;
static int pcm_off;

static unsigned long long next_ui_tick;
static int ui_dirty;

static char track_path[PATH_MAX];
static char track_name[NAME_MAX];
static char track_fmt[96];
static char status_msg[128];

static unsigned int last_mouse_seq, prev_buttons;
static int e0_state;

static int pl_len(const char *s) {
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static void pl_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static void pl_append(char *dst, int cap, const char *src) {
    int n = pl_len(dst);
    int i = 0;
    if (n >= cap - 1 || !src)
        return;
    while (src[i] && n < cap - 1)
        dst[n++] = src[i++];
    dst[n] = 0;
}

static void pl_append_int(char *dst, int cap, int v) {
    char tmp[16];
    int n = 0, i;
    unsigned int u;
    if (v < 0) {
        pl_append(dst, cap, "-");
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
        pl_append(dst, cap, s);
    }
}

static const char *pl_path_base(const char *path) {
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

static void pl_set_status(const char *msg) {
    pl_copy(status_msg, sizeof(status_msg), msg ? msg : "");
}

static void pl_format_time(char *out, int cap, unsigned long long frames) {
    unsigned long long total = frames / 48000ULL;
    unsigned long long m = total / 60ULL;
    unsigned long long s = total % 60ULL;
    out[0] = 0;
    if (m < 10)
        pl_append(out, cap, "0");
    pl_append_int(out, cap, (int)m);
    pl_append(out, cap, ":");
    if (s < 10)
        pl_append(out, cap, "0");
    pl_append_int(out, cap, (int)s);
}

static int pl_sndsrv_running(void) {
    struct vu_proc procs[64];
    int n = abi_proc_list(procs, 64);
    int i;
    for (i = 0; i < n && i < 64; i++) {
        if (procs[i].state != 3 && ac_streq(procs[i].name, "sndsrv"))
            return 1;
    }
    return 0;
}

static int pl_audio_ready(const char **why) {
    struct vu_audio_info info;
    if (abi_audio_info(&info) != 0) {
        *why = "No audio device";
        return 0;
    }
    if (info.backend != AUDIO_BACKEND_AC97) {
        *why = "No AC'97 PCM audio backend";
        return 0;
    }
    if (!pl_sndsrv_running()) {
        *why = "Sound server (sndsrv) is not running";
        return 0;
    }
    return 1;
}

static void pl_close_stream(void) {
    if (sid >= 0) {
        abi_audio_stream_close();
        sid = -1;
    }
    pcm_bytes = 0;
    pcm_off = 0;
}

static int pl_ensure_stream(void) {
    if (sid >= 0)
        return 1;
    sid = abi_audio_stream_open();
    if (sid < 0) {
        pl_set_status("No audio stream available");
        return 0;
    }
    return 1;
}

static void pl_pump_audio(void) {
    int guard = 0;
    if (!have_track || !playing || wav.fd < 0)
        return;
    if (!pl_ensure_stream()) {
        playing = 0;
        ui_dirty = 1;
        return;
    }
    while (guard++ < 16 && playing) {
        long wr;
        if (pcm_off >= pcm_bytes) {
            int frames;
            if (wav.out_done >= wav.total_out) {
                ended = 1;
                playing = 0;
                pl_set_status("Finished");
                ui_dirty = 1;
                break;
            }
            frames = (int)(wav.total_out - wav.out_done);
            if (frames > PCM_CHUNK)
                frames = PCM_CHUNK;
            wav_read_48k(&wav, pcm_block, frames);
            pcm_bytes = frames * 4;
            pcm_off = 0;
        }
        wr = abi_audio_stream_write((unsigned char *)pcm_block + pcm_off,
                                    (unsigned long)(pcm_bytes - pcm_off));
        if (wr > 0) {
            pcm_off += (int)wr;
            continue;
        }
        if (wr == 0)
            break;
        sid = -1;
        playing = 0;
        pl_set_status("Audio stream error");
        ui_dirty = 1;
        break;
    }
}

static void pl_apply_seek(unsigned long long target) {
    if (!have_track)
        return;
    if (target > wav.total_out)
        target = wav.total_out;
    pl_close_stream();
    wav_seek_48k(&wav, target);
    seeking = 0;
    ended = 0;
    if (target >= wav.total_out) {
        ended = 1;
        playing = 0;
        pl_set_status("Finished");
    } else {
        pl_set_status(playing ? "Playing" : "Paused");
    }
    ui_dirty = 1;
}

static void pl_seek_rel(long long delta) {
    long long target;
    if (!have_track)
        return;
    target = (long long)wav.out_done + delta;
    if (target < 0)
        target = 0;
    if ((unsigned long long)target > wav.total_out)
        target = (long long)wav.total_out;
    pl_apply_seek((unsigned long long)target);
}

static void pl_stop(void) {
    if (!have_track)
        return;
    pl_close_stream();
    wav_seek_48k(&wav, 0);
    ended = 0;
    playing = 0;
    seeking = 0;
    pl_set_status("Stopped");
    ui_dirty = 1;
}

static void pl_toggle_play(void) {
    const char *why = 0;
    if (!have_track) {
        pl_set_status("Open a WAV file from Files");
        ui_dirty = 1;
        return;
    }
    if (playing) {
        playing = 0;
        pl_set_status("Paused");
        ui_dirty = 1;
        return;
    }
    if (!pl_audio_ready(&why)) {
        playing = 0;
        pl_set_status(why);
        ui_dirty = 1;
        return;
    }
    if (ended || wav.out_done >= wav.total_out) {
        pl_close_stream();
        wav_seek_48k(&wav, 0);
        ended = 0;
    }
    if (!pl_ensure_stream()) {
        playing = 0;
        ui_dirty = 1;
        return;
    }
    playing = 1;
    pl_set_status("Playing");
    ui_dirty = 1;
}

static void pl_update_layout(void) {
    const int margin = 8;
    const int gap = 8;
    const int gap_inner = 6;
    int bw;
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

    status_y = ch - STATUS_H;
    if (status_y < 0)
        status_y = 0;

    panel_x = margin;
    panel_w = cw - margin * 2;
    if (panel_w < 40)
        panel_w = 40;

    prog_x = margin;
    prog_w = cw - margin * 2;
    if (prog_w < 40)
        prog_w = 40;
    prog_h = 20;

    btn_h[0] = 28;
    btn_h[1] = 28;
    btn_h[2] = 28;
    btn_h[3] = 28;

    btn_y[0] = status_y - gap - btn_h[0];
    if (btn_y[0] < 30)
        btn_y[0] = 30;
    btn_y[1] = btn_y[2] = btn_y[3] = btn_y[0];

    prog_y = btn_y[0] - gap - prog_h;
    if (prog_y < 20)
        prog_y = 20;

    panel_y = margin;
    panel_h = prog_y - panel_y - gap_inner;
    if (panel_h < 24)
        panel_h = 24;

    bw = (prog_w - gap_inner * 3) / 4;
    if (bw < 40)
        bw = 40;
    btn_x[0] = prog_x;
    btn_x[1] = btn_x[0] + bw + gap_inner;
    btn_x[2] = btn_x[1] + bw + gap_inner;
    btn_x[3] = btn_x[2] + bw + gap_inner;
    btn_w[0] = bw;
    btn_w[1] = bw;
    btn_w[2] = bw;
    btn_w[3] = bw;
}

static void pl_draw_clip(int x, int y, const char *s, int maxc,
                         unsigned int fg, unsigned int bg) {
    if (maxc < 1)
        return;
    s_text_n(&surf, x, y, s, maxc, fg, bg);
}

static void pl_draw_scaled(int x, int y, const char *s, int maxc,
                           unsigned int fg, unsigned int bg, int scale) {
    int i, gx, gy, sx, sy;
    if (!gfx_font_ready)
        gfx_font_load();
    if (maxc < 1)
        return;
    for (i = 0; s[i] && i < maxc; i++) {
        unsigned char ch = (unsigned char)s[i];
        for (gy = 0; gy < 16; gy++) {
            unsigned char bits = gfx_font_ready ?
                gfx_font[(unsigned)ch * 16 + (unsigned)gy] : 0;
            for (gx = 0; gx < 8; gx++) {
                unsigned int c = ((bits >> (7 - gx)) & 1) ? fg : bg;
                for (sy = 0; sy < scale; sy++)
                    for (sx = 0; sx < scale; sx++)
                        s_px(&surf, x + i * 8 * scale + gx * scale + sx,
                             y + gy * scale + sy, c);
            }
        }
    }
}

static void pl_draw_panel(void) {
    int ix = panel_x + 8;
    int iw = panel_w - 16;
    int maxc;
    char pos_buf[24], total_buf[24], time_buf[64], detail[192];
    unsigned long long pos = 0;

    if (iw < 8)
        iw = 8;
    maxc = iw / 8;

    s_fill(&surf, panel_x, panel_y, panel_w, panel_h, PL_LCD_BG);
    s_hline(&surf, panel_x, panel_y, panel_w, C_BTN_SHADOW);
    s_vline(&surf, panel_x, panel_y, panel_h, C_BTN_SHADOW);
    s_hline(&surf, panel_x, panel_y + panel_h - 1, panel_w, C_WHITE);
    s_vline(&surf, panel_x + panel_w - 1, panel_y, panel_h, C_WHITE);

    if (!have_track) {
        const char *title = track_name[0] ? track_name : "Audio Player";
        const char *sub = status_msg[0] ? status_msg : "No audio loaded";
        int ty = panel_y + 4;
        if (panel_h >= 56) {
            ty = panel_y + panel_h / 2 - 18;
            pl_draw_clip(ix, ty, title, maxc, C_WHITE, PL_LCD_BG);
            pl_draw_clip(ix, ty + 18, sub, maxc, PL_LCD_DIM, PL_LCD_BG);
        } else {
            pl_draw_clip(ix, ty, title, maxc, C_WHITE, PL_LCD_BG);
            if (ty + 18 <= panel_y + panel_h - 2)
                pl_draw_clip(ix, ty + 16, sub, maxc, PL_LCD_DIM, PL_LCD_BG);
        }
        return;
    }

    if (seeking)
        pos = seek_preview;
    else if (ended || wav.out_done >= wav.total_out)
        pos = wav.total_out;
    else
        pos = wav.out_done;
    if (pos > wav.total_out)
        pos = wav.total_out;

    pl_format_time(pos_buf, sizeof(pos_buf), pos);
    pl_format_time(total_buf, sizeof(total_buf), wav.total_out);
    time_buf[0] = 0;
    pl_append(time_buf, sizeof(time_buf), pos_buf);
    pl_append(time_buf, sizeof(time_buf), " / ");
    pl_append(time_buf, sizeof(time_buf), total_buf);

    detail[0] = 0;
    if (status_msg[0]) {
        pl_append(detail, sizeof(detail), status_msg);
        pl_append(detail, sizeof(detail), "   ");
    }
    pl_append(detail, sizeof(detail), track_fmt);

    if (panel_h >= 86) {
        int tlen = pl_len(time_buf);
        int scale = 2;
        int top = panel_y + (panel_h - 86) / 2;
        int ty = top + 48;
        if ((panel_w - 16) / (8 * scale) < tlen) {
            scale = 1;
            ty = top + 54;
        }
        pl_draw_clip(ix, top + 6, track_name, maxc, C_WHITE, PL_LCD_BG);
        pl_draw_clip(ix, top + 24, detail, maxc, PL_LCD_DIM, PL_LCD_BG);
        if (ty + 16 * scale > panel_y + panel_h - 4)
            ty = panel_y + panel_h - 4 - 16 * scale;
        if (ty < panel_y + 38)
            ty = panel_y + 38;
        if (scale == 1)
            pl_draw_clip(ix, ty, time_buf, maxc, PL_LCD_FG, PL_LCD_BG);
        else
            pl_draw_scaled(ix, ty, time_buf,
                           (panel_w - 16) / (8 * scale),
                           PL_LCD_FG, PL_LCD_BG, scale);
    } else {
        char line2[192];
        pl_draw_clip(ix, panel_y + 3, track_name, maxc, C_WHITE, PL_LCD_BG);
        line2[0] = 0;
        pl_append(line2, sizeof(line2), status_msg[0] ? status_msg : "Ready");
        pl_append(line2, sizeof(line2), "  ");
        pl_append(line2, sizeof(line2), time_buf);
        if (panel_y + 20 + 16 <= panel_y + panel_h - 2)
            pl_draw_clip(ix, panel_y + 20, line2, maxc, PL_LCD_FG,
                         PL_LCD_BG);
    }
}

static void pl_draw_progress(void) {
    unsigned long long pos = 0, fill_w = 0;
    int span = prog_w - 4;
    int thumb_x;

    s_fill(&surf, prog_x, prog_y, prog_w, prog_h, C_BTN_LIGHT);
    s_hline(&surf, prog_x, prog_y, prog_w, C_BTN_SHADOW);
    s_vline(&surf, prog_x, prog_y, prog_h, C_BTN_SHADOW);
    s_hline(&surf, prog_x, prog_y + prog_h - 1, prog_w, C_WHITE);
    s_vline(&surf, prog_x + prog_w - 1, prog_y, prog_h, C_WHITE);
    if (span < 1)
        return;
    s_fill(&surf, prog_x + 1, prog_y + 1, prog_w - 2, prog_h - 2, C_WHITE);
    if (have_track && wav.total_out > 0) {
        if (seeking)
            pos = seek_preview;
        else if (ended || wav.out_done >= wav.total_out)
            pos = wav.total_out;
        else
            pos = wav.out_done;
        if (pos > wav.total_out)
            pos = wav.total_out;
        fill_w = (pos * (unsigned long long)span) / wav.total_out;
        if (fill_w > (unsigned long long)span)
            fill_w = (unsigned long long)span;
    }
    if (fill_w > 0)
        s_fill(&surf, prog_x + 2, prog_y + 3, (int)fill_w, prog_h - 6,
               C_HILITE);
    if (have_track) {
        thumb_x = prog_x + 2 + (int)fill_w;
        if (thumb_x > prog_x + prog_w - 5)
            thumb_x = prog_x + prog_w - 5;
        s_fill(&surf, thumb_x, prog_y + 2, 2, prog_h - 4, C_HILITE);
    }
}

static void pl_draw_button(int idx, const char *label) {
    int x = btn_x[idx], y = btn_y[idx], w = btn_w[idx], h = btn_h[idx];
    int l = pl_len(label);
    int tx = x + (w - l * 8) / 2;
    int ty = y + (h - 16) / 2;
    unsigned int fg = have_track ? C_BTN_DARK : C_BTN_SHADOW;

    s_fill(&surf, x, y, w, h, C_BTN_FACE);
    s_hline(&surf, x, y, w, C_BTN_LIGHT);
    s_vline(&surf, x, y, h, C_BTN_LIGHT);
    s_hline(&surf, x, y + h - 1, w, C_BTN_DARK);
    s_vline(&surf, x + w - 1, y, h, C_BTN_DARK);
    s_hline(&surf, x + 1, y + 1, w - 2, C_WHITE);
    s_vline(&surf, x + 1, y + 1, h - 2, C_WHITE);
    s_hline(&surf, x + 1, y + h - 2, w - 2, C_BTN_SHADOW);
    s_vline(&surf, x + w - 2, y + 1, h - 2, C_BTN_SHADOW);
    if (tx < x + 2)
        tx = x + 2;
    if (tx + l * 8 > x + w - 2)
        l = (x + w - 2 - tx) / 8;
    if (l > 0)
        pl_draw_clip(tx, ty, label, l, fg, C_BTN_FACE);
}

static void pl_draw_controls(void) {
    pl_draw_button(0, playing ? "Pause" : "Play");
    pl_draw_button(1, "Stop");
    pl_draw_button(2, "-5s");
    pl_draw_button(3, "+5s");
}

static void pl_draw_statusbar(void) {
    const char *hint = "Space: Play/Pause  Left/Right: Seek  S: Stop  Q: Close";
    int maxc;
    if (status_y >= ch)
        return;
    s_hline(&surf, 0, status_y, cw, C_WHITE);
    if (status_y + 1 < ch)
        s_hline(&surf, 0, status_y + 1, cw, C_BTN_SHADOW);
    s_fill(&surf, 0, status_y + 2, cw, ch - status_y - 2, C_BTN_FACE);
    maxc = (cw - 16) / 8;
    if (maxc < 1)
        maxc = 1;
    pl_draw_clip(8, status_y + 3,
                 status_msg[0] ? status_msg : hint, maxc,
                 C_BLACK, C_BTN_FACE);
}

static void pl_render(void) {
    if (!surf.px || !win)
        return;
    pl_update_layout();
    s_fill(&surf, 0, 0, cw, ch, PL_BG);
    pl_draw_panel();
    pl_draw_progress();
    pl_draw_controls();
    pl_draw_statusbar();
    win->dmg_x = 0;
    win->dmg_y = 0;
    win->dmg_w = (unsigned int)cw;
    win->dmg_h = (unsigned int)ch;
    win->dirty++;
}

static void pl_load(const char *path) {
    if (have_track) {
        pl_close_stream();
        wav_close(&wav);
    }
    have_track = 0;
    playing = 0;
    ended = 0;
    seeking = 0;
    pcm_bytes = 0;
    pcm_off = 0;
    seek_preview = 0;
    track_path[0] = 0;
    track_name[0] = 0;
    track_fmt[0] = 0;
    status_msg[0] = 0;

    if (!path || !path[0]) {
        pl_copy(status_msg, sizeof(status_msg),
                "Open a WAV file from Files");
        ui_dirty = 1;
        return;
    }
    pl_copy(track_path, sizeof(track_path), path);
    pl_copy(track_name, sizeof(track_name), pl_path_base(path));
    if (!track_name[0])
        pl_copy(track_name, sizeof(track_name), "audio.wav");

    if (!wav_open(track_path, &wav)) {
        pl_set_status("Cannot open WAV (need PCM 8/16-bit mono/stereo)");
        ui_dirty = 1;
        return;
    }
    have_track = 1;
    pl_append_int(track_fmt, sizeof(track_fmt), (int)wav.rate);
    pl_append(track_fmt, sizeof(track_fmt), " Hz  ");
    pl_append_int(track_fmt, sizeof(track_fmt), wav.bits);
    pl_append(track_fmt, sizeof(track_fmt), "-bit  ");
    pl_append(track_fmt, sizeof(track_fmt),
              wav.channels == 2 ? "stereo" : "mono");
    pl_append(track_fmt, sizeof(track_fmt), "  PCM");
    pl_toggle_play();
    ui_dirty = 1;
}

static int pl_in_rect(int x, int y, int rx, int ry, int rw, int rh) {
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static unsigned long long pl_frame_at_x(int lx) {
    int span = prog_w - 4;
    int rel;
    if (!have_track || wav.total_out == 0 || span < 1)
        return 0;
    rel = lx - (prog_x + 2);
    if (rel < 0)
        rel = 0;
    if (rel > span)
        rel = span;
    return (wav.total_out * (unsigned long long)rel) /
           (unsigned long long)span;
}

static void pl_poll_keyboard(void) {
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
        if (base == 0x1D || base == 0x38 || base == 0x2A || base == 0x36) {
            e0_state = 0;
            continue;
        }
        if (e0_state) {
            e0_state = 0;
            if (base == 0x4B)
                pl_seek_rel(-(long long)SEEK_STEP);
            else if (base == 0x4D)
                pl_seek_rel((long long)SEEK_STEP);
            else if (base == 0x47)
                pl_apply_seek(0);
            else if (base == 0x4F)
                pl_apply_seek(wav.total_out);
            continue;
        }
        if (base == 0x44 || base == 0x10) {
            win->close_req = 1;
            win->dirty++;
            return;
        }
        if (base == 0x39 || base == 0x1C) {
            pl_toggle_play();
            continue;
        }
        if (base == 0x1F) {
            pl_stop();
            continue;
        }
        if (base == 0x4B)
            pl_seek_rel(-(long long)SEEK_STEP);
        else if (base == 0x4D)
            pl_seek_rel((long long)SEEK_STEP);
        else if (base == 0x47)
            pl_apply_seek(0);
        else if (base == 0x4F)
            pl_apply_seek(wav.total_out);
    }
}

static void pl_poll_mouse(void) {
    struct gfx_mouse *m = MOUSE;
    unsigned int b;
    int lx, ly;
    if (m->magic != MOUSE_MAGIC)
        return;
    if (m->seq == last_mouse_seq)
        return;
    last_mouse_seq = m->seq;
    b = m->buttons;
    lx = m->x - win->x;
    ly = m->y - (win->y + WIN_TITLE_H);
    if ((b & MOUSE_LEFT) && !(prev_buttons & MOUSE_LEFT)) {
        if (lx >= 0 && ly >= 0 && lx < cw && ly < ch) {
            if (pl_in_rect(lx, ly, prog_x, prog_y, prog_w, prog_h)) {
                if (have_track) {
                    seeking = 1;
                    seek_preview = pl_frame_at_x(lx);
                    ui_dirty = 1;
                }
            } else {
                int i;
                for (i = 0; i < 4; i++) {
                    if (pl_in_rect(lx, ly, btn_x[i], btn_y[i],
                                   btn_w[i], btn_h[i])) {
                        if (i == 0)
                            pl_toggle_play();
                        else if (i == 1)
                            pl_stop();
                        else if (i == 2)
                            pl_seek_rel(-(long long)SEEK_STEP);
                        else
                            pl_seek_rel((long long)SEEK_STEP);
                        break;
                    }
                }
            }
        }
    } else if ((b & MOUSE_LEFT) && seeking) {
        seek_preview = pl_frame_at_x(lx);
        ui_dirty = 1;
    } else if (!(b & MOUSE_LEFT) && seeking) {
        seeking = 0;
        pl_apply_seek(seek_preview);
    }
    prev_buttons = b;
}

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int i;
    (void)vga_offset;

    if (argc > 2 && argv[1] && vu_streq(argv[1], "--can-open")) {
        VU_EXIT_CODE((argv[2] && ow_is_audio_path(argv[2])) ? 0 : 1);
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
    wav.fd = -1;
    pl_update_layout();

    if (argc > 2 && argv[2] && argv[2][0])
        pl_load(argv[2]);
    else
        pl_load(0);

    focused = (win->flags & WIN_FOCUSED) != 0;
    last_mouse_seq = MOUSE->seq;
    prev_buttons = MOUSE->buttons;
    last_w = (int)win->w;
    last_h = (int)win->h;
    e0_state = 0;
    next_ui_tick = abi_ticks() + 200;

    for (;;) {
        unsigned long long now;
        int now_focused;
        if (win->close_req || win->magic != WIN_MAGIC)
            break;
        if ((int)win->w != last_w || (int)win->h != last_h) {
            last_w = (int)win->w;
            last_h = (int)win->h;
            pl_update_layout();
            ui_dirty = 1;
        }
        now_focused = (win->flags & WIN_FOCUSED) != 0;
        if (now_focused != focused) {
            focused = now_focused;
            e0_state = 0;
            if (!focused)
                seeking = 0;
            ui_dirty = 1;
        }
        if (focused) {
            pl_poll_keyboard();
            if (win->close_req || win->magic != WIN_MAGIC)
                break;
            pl_poll_mouse();
        }
        if (have_track && playing)
            pl_pump_audio();
        now = abi_ticks();
        if (ui_dirty || ((playing || seeking) && now >= next_ui_tick)) {
            pl_render();
            ui_dirty = 0;
            next_ui_tick = now + 200;
        }
        now = abi_ticks();
        if (win->close_req || win->magic != WIN_MAGIC)
            break;
        if (playing || focused)
            abi_sleep(now + 5);
        else
            abi_sleep(now + 20);
    }
    pl_close_stream();
    if (have_track)
        wav_close(&wav);
    win->close_req = 1;
    win->dirty++;
}
