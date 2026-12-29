/* programs/doom/main.c — DOOM (PureDOOM) as a graphical VitaminOS26 app.
 *
 * Обычная пользовательская программа: окно создаёт WM по записи DOOM из
 * programs/common/desk.h, кадр 320x200 масштабируется в поверхность окна,
 * WAD читается с диска через файловый API (open/read/seek/close), память
 * выделяется через mmap. Путь к WAD можно передать аргументом (doom file.wad)
 * либо положить doom1.wad в домашний каталог/текущий каталог. */

#include "../common/gfx.h"
#include "../common/vitauser.h"

#define DOOM_IMPLEMENTATION
#include "PureDOOM.h"

#define VM_FILES      16
#define DOOM_FPS      35

#ifndef MOUSE_MIDDLE
#define MOUSE_MIDDLE 4u
#endif

static struct gfx_surface surf;
static struct gfx_win *win;
static unsigned int slot_id;
static int focused;
static int last_cw = -1, last_ch = -1;

static void vm_print(const char *s);
static void vm_flush_log(void);

/* ─── Память: каждая аллокация — отдельный mmap-диапазон ────────────────── */

struct vm_alloc_hdr {
    unsigned int pages;
    unsigned int pad;
    unsigned long long pad2;
};

static void *vm_malloc(int size) {
    struct vm_alloc_hdr *h;
    void *p;
    unsigned int total, pages;
    if (size <= 0)
        return 0;
    total = (unsigned int)size + (unsigned int)sizeof(struct vm_alloc_hdr);
    if (total < (unsigned int)size)
        return 0;
    pages = (total + 4095u) / 4096u;
    p = abi_mmap((unsigned long)pages);
    if (!p || (long)p == -1) {
        vm_print("HEAP FAIL\n");
        vm_flush_log();
        return 0;
    }
    h = (struct vm_alloc_hdr *)p;
    h->pages = pages;
    h->pad = 0;
    h->pad2 = 0;
    return (void *)((unsigned char *)p + sizeof(struct vm_alloc_hdr));
}

static void vm_free(void *ptr) {
    struct vm_alloc_hdr *h;
    if (!ptr)
        return;
    h = (struct vm_alloc_hdr *)((unsigned char *)ptr - sizeof(struct vm_alloc_hdr));
    abi_munmap((void *)h, (unsigned long)h->pages);
}

/* ─── Лог запуска (для отладки; пишется в /tmp/doom.log) ────────────────── */

static char vm_log[2048];
static int vm_log_len;

static void vm_log_flush_now(void) {
    int fd;
    if (vm_log_len <= 0)
        return;
    fd = (int)abi_open("/tmp/doom.log", O_WRONLY | O_CREAT | O_APPEND);
    if (fd >= 0) {
        abi_write(fd, vm_log, (unsigned long)vm_log_len);
        abi_close(fd);
    }
    vm_log_len = 0;
    vm_log[0] = 0;
}

static void vm_print(const char *s) {
    while (s && *s) {
        if (vm_log_len >= (int)sizeof(vm_log) - 1)
            vm_log_flush_now();
        vm_log[vm_log_len++] = *s++;
        if (vm_log_len > 0 && vm_log[vm_log_len - 1] == '\n')
            vm_log_flush_now();
    }
    if (vm_log_len < (int)sizeof(vm_log))
        vm_log[vm_log_len] = 0;
}

static void vm_flush_log(void) {
    vm_log_flush_now();
}

static void vm_exit(int code) {
    vm_flush_log();
    if (win) {
        win->close_req = 1;
        win->dirty++;
    }
    vita_syscall3(VITA_SYS_EXIT, code, -1, 0);
    for (;;)
        abi_hlt();
}

/* ─── Время / окружение ────────────────────────────────────────────────── */

static void vm_gettime(int *sec, int *usec) {
    unsigned long long t = abi_ticks();
    *sec = (int)(t / 1000ULL);
    *usec = (int)((t % 1000ULL) * 1000ULL);
}

static char vm_home[128];
static char vm_wad_path[256];

static char *vm_getenv(const char *var) {
    if (doom_strcmp(var, "DOOMWADDIR") == 0)
        return ".";
    if (doom_strcmp(var, "DOOMWAD") == 0)
        return vm_wad_path[0] ? vm_wad_path : 0;
    if (doom_strcmp(var, "HOME") == 0)
        return vm_home;
    return 0;
}

/* ─── Файловый I/O: потоковое чтение через дескрипторы ядра ─────────────── */

struct vm_file {
    int used;
    int fd;
    int write;
    unsigned long size;
};

static struct vm_file vm_files[VM_FILES];

static int vm_path_exists(const char *path) {
    int fd = (int)abi_open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    abi_close(fd);
    return 1;
}

static int vm_pick_wad(int argc, char **argv) {
    vm_wad_path[0] = 0;
    if (argc > 2 && argv[2] && argv[2][0]) {
        if (doom_strlen(argv[2]) >= (int)sizeof(vm_wad_path))
            return 0;
        doom_strcpy(vm_wad_path, argv[2]);
        return vm_path_exists(vm_wad_path);
    }
    if (vm_path_exists("doom1.wad")) {
        doom_strcpy(vm_wad_path, "doom1.wad");
        return 1;
    }
    if (vm_home[0]) {
        doom_strcpy(vm_wad_path, vm_home);
        doom_concat(vm_wad_path, "/doom1.wad");
        if (vm_path_exists(vm_wad_path))
            return 1;
    }
    vm_wad_path[0] = 0;
    return 0;
}

static void *vm_open(const char *filename, const char *mode) {
    int i, idx = -1, fd;
    int is_write = (mode && (mode[0] == 'w' || mode[0] == 'a'));
    for (i = 0; i < VM_FILES; i++) {
        if (!vm_files[i].used) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return 0;
    if (is_write) {
        int flags = O_WRONLY | O_CREAT |
                    (mode[0] == 'a' ? O_APPEND : O_TRUNC);
        fd = (int)abi_open(filename, flags);
        if (fd < 0)
            return 0;
        vm_files[idx].used = 1;
        vm_files[idx].fd = fd;
        vm_files[idx].write = 1;
        vm_files[idx].size = 0;
        return &vm_files[idx];
    }
    fd = (int)abi_open(filename, O_RDONLY);
    if (fd < 0)
        return 0;
    {
        long size = abi_seek(fd, 0, SEEK_END);
        if (size < 0)
            size = 0;
        abi_seek(fd, 0, SEEK_SET);
        vm_files[idx].used = 1;
        vm_files[idx].fd = fd;
        vm_files[idx].write = 0;
        vm_files[idx].size = (unsigned long)size;
    }
    return &vm_files[idx];
}

static void vm_close(void *handle) {
    struct vm_file *f = (struct vm_file *)handle;
    if (!f || !f->used)
        return;
    if (f->fd >= 0)
        abi_close(f->fd);
    f->used = 0;
    f->fd = -1;
}

static int vm_read(void *handle, void *buf, int count) {
    struct vm_file *f = (struct vm_file *)handle;
    long n;
    if (!f || !f->used || f->write || count <= 0)
        return -1;
    n = abi_read(f->fd, buf, (unsigned long)count);
    return (int)n;
}

static int vm_write(void *handle, const void *buf, int count) {
    struct vm_file *f = (struct vm_file *)handle;
    long n;
    if (!f || !f->used || !f->write || count <= 0)
        return -1;
    n = abi_write(f->fd, buf, (unsigned long)count);
    if (n > 0)
        f->size += (unsigned long)n;
    return (int)n;
}

static int vm_seek(void *handle, int offset, doom_seek_t origin) {
    struct vm_file *f = (struct vm_file *)handle;
    int whence;
    long r;
    if (!f || !f->used)
        return -1;
    if (origin == DOOM_SEEK_SET)
        whence = SEEK_SET;
    else if (origin == DOOM_SEEK_CUR)
        whence = SEEK_CUR;
    else
        whence = SEEK_END;
    r = abi_seek(f->fd, (long)offset, whence);
    return r < 0 ? -1 : 0;
}

static int vm_tell(void *handle) {
    struct vm_file *f = (struct vm_file *)handle;
    long r;
    if (!f || !f->used)
        return -1;
    r = abi_seek(f->fd, 0, SEEK_CUR);
    return (int)r;
}

static int vm_eof(void *handle) {
    struct vm_file *f = (struct vm_file *)handle;
    long pos;
    if (!f || !f->used || f->write)
        return 1;
    pos = abi_seek(f->fd, 0, SEEK_CUR);
    if (pos < 0)
        return 1;
    return (unsigned long)pos >= f->size;
}

/* ─── Экран ошибки при отсутствии WAD ──────────────────────────────────── */

static void vm_show_error(const char *line1, const char *line2) {
    if (!win || !surf.px || win->magic != WIN_MAGIC)
        return;
    s_fill(&surf, 0, 0, surf.w, surf.h, 0x000000);
    s_text(&surf, 16, 24, line1, 0xFFFFFF, 0x000000);
    if (line2)
        s_text(&surf, 16, 48, line2, 0xC0C0C0, 0x000000);
    win->dmg_x = 0;
    win->dmg_y = 0;
    win->dmg_w = 0;
    win->dmg_h = 0;
    win->dirty++;
    while (win && win->magic == WIN_MAGIC && !win->close_req)
        abi_sleep(abi_ticks() + 10);
    if (win && win->magic == WIN_MAGIC) {
        win->close_req = 1;
        win->dirty++;
    }
}

/* ─── Ввод ─────────────────────────────────────────────────────────────── */

static int vm_e0;
static unsigned char vm_keys_down[256];
static int vm_prev_mx, vm_prev_my;
static unsigned int vm_prev_buttons;

static int vm_map_key(unsigned int base, int e0) {
    (void)e0;
    if (base >= 0x3B && base <= 0x44)
        return (int)(0x80 + base); /* F1..F10 */
    if (base == 0x57)
        return DOOM_KEY_F11;
    if (base == 0x58)
        return DOOM_KEY_F12;
    switch (base) {
    case 0x01: return DOOM_KEY_ESCAPE;
    case 0x0E: return DOOM_KEY_BACKSPACE;
    case 0x0F: return DOOM_KEY_TAB;
    case 0x1C: return DOOM_KEY_ENTER;
    case 0x1D: return DOOM_KEY_CTRL;
    case 0x2A: case 0x36: return DOOM_KEY_SHIFT;
    case 0x38: return DOOM_KEY_ALT;
    case 0x39: return DOOM_KEY_SPACE;
    case 0x48: return DOOM_KEY_UP_ARROW;
    case 0x50: return DOOM_KEY_DOWN_ARROW;
    case 0x4B: return DOOM_KEY_LEFT_ARROW;
    case 0x4D: return DOOM_KEY_RIGHT_ARROW;
    default: break;
    }
    {
        char l = gfx_scancode_letter(base);
        if (l)
            return (int)l;
    }
    {
        unsigned int c = abi_kbtranslate_shift(base, 0);
        if (c >= 0x20 && c < 0x7F)
            return (int)c;
    }
    return -1;
}

static void vm_send_key(int key, int down) {
    if (key < 0)
        return;
    if (down) {
        if (key < 256 && vm_keys_down[key])
            return;
        if (key < 256)
            vm_keys_down[key] = 1;
        doom_key_down((doom_key_t)key);
    } else {
        if (key < 256 && !vm_keys_down[key])
            return;
        if (key < 256)
            vm_keys_down[key] = 0;
        doom_key_up((doom_key_t)key);
    }
}

static void vm_poll_keys(void) {
    while (abi_kbhit()) {
        unsigned int sc = (unsigned int)abi_kbread();
        unsigned int base = sc & 0x7Fu;
        int release = (sc & 0x80u) != 0;
        int key;
        if (sc == 0xE0) {
            vm_e0 = 1;
            continue;
        }
        key = vm_map_key(base, vm_e0);
        if (release)
            vm_send_key(key, 0);
        else
            vm_send_key(key, 1);
        vm_e0 = 0;
    }
}

static void vm_release_all(void) {
    int i;
    for (i = 0; i < 256; i++) {
        if (vm_keys_down[i]) {
            vm_keys_down[i] = 0;
            doom_key_up((doom_key_t)i);
        }
    }
    doom_button_up(DOOM_LEFT_BUTTON);
    doom_button_up(DOOM_RIGHT_BUTTON);
    doom_button_up(DOOM_MIDDLE_BUTTON);
    vm_e0 = 0;
}

static void vm_poll_mouse(int active) {
    struct gfx_mouse *m = MOUSE;
    int x, y;
    unsigned int b;
    if (m->magic != MOUSE_MAGIC)
        return;
    x = m->x;
    y = m->y;
    b = m->buttons;
    if (active) {
        int dx = x - vm_prev_mx;
        int dy = y - vm_prev_my;
        unsigned int diff = b ^ vm_prev_buttons;
        if (dx || dy)
            doom_mouse_move(dx, dy);
        if (diff & MOUSE_LEFT) {
            if (b & MOUSE_LEFT)
                doom_button_down(DOOM_LEFT_BUTTON);
            else
                doom_button_up(DOOM_LEFT_BUTTON);
        }
        if (diff & MOUSE_RIGHT) {
            if (b & MOUSE_RIGHT)
                doom_button_down(DOOM_RIGHT_BUTTON);
            else
                doom_button_up(DOOM_RIGHT_BUTTON);
        }
        if (diff & MOUSE_MIDDLE) {
            if (b & MOUSE_MIDDLE)
                doom_button_down(DOOM_MIDDLE_BUTTON);
            else
                doom_button_up(DOOM_MIDDLE_BUTTON);
        }
    }
    vm_prev_mx = x;
    vm_prev_my = y;
    vm_prev_buttons = b;
}

/* ─── Отрисовка 320x200 -> поверхность окна ─────────────────────────────── */

static unsigned short vm_xmap[2048];
static unsigned int vm_pal[256];

static void vm_render(void) {
    const unsigned char *src;
    int cw, ch, vw, vh, ox, oy, x, y;
    int i;

    if (!win || !surf.px || win->magic != WIN_MAGIC)
        return;
    cw = (int)win->w;
    ch = (int)win->h - WIN_TITLE_H;
    if (cw > surf.w) cw = surf.w;
    if (ch > surf.h) ch = surf.h;
    if (cw <= 0 || ch <= 0)
        return;
    if (cw > 2048)
        cw = 2048;

    src = doom_get_framebuffer(1);
    if (!src)
        return;
    for (i = 0; i < 256; i++) {
        unsigned int r = screen_palette[i * 3];
        unsigned int g = screen_palette[i * 3 + 1];
        unsigned int b = screen_palette[i * 3 + 2];
        vm_pal[i] = (r << 16) | (g << 8) | b;
    }

    vw = cw;
    vh = ch;
    if ((long long)vw * 3 > (long long)vh * 4)
        vw = vh * 4 / 3;
    else
        vh = vw * 3 / 4;
    if (vw < 4) vw = 4;
    if (vh < 4) vh = 4;
    ox = (cw - vw) / 2;
    oy = (ch - vh) / 2;

    if (cw != last_cw || ch != last_ch) {
        s_fill(&surf, 0, 0, cw, ch, 0x000000);
        last_cw = cw;
        last_ch = ch;
    }
    for (x = 0; x < vw; x++)
        vm_xmap[x] = (unsigned short)((x * 320) / vw);

    for (y = 0; y < vh; y++) {
        const unsigned char *row = src + ((y * 200) / vh) * 320;
        unsigned int *dst = surf.px + (unsigned)(oy + y) * surf.stride + ox;
        for (x = 0; x < vw; x++)
            dst[x] = vm_pal[row[vm_xmap[x]]];
    }
    win->dmg_x = 0;
    win->dmg_y = 0;
    win->dmg_w = 0;
    win->dmg_h = 0;
    win->dirty++;
}

/* ─── Звук: микшированный PCM Doom (11025 stereo) -> сервер (48000 stereo) ── */

static int vm_snd_open;
static unsigned long long vm_snd_debt;
static unsigned long long vm_snd_last_tick;
static unsigned char vm_snd_buf[32768];
static int vm_snd_buf_len;
static int vm_snd_buf_pos;
static int vm_snd_prev_valid;
static short vm_snd_prev_l, vm_snd_prev_r;
static unsigned long long vm_snd_phase;
static const unsigned long long vm_snd_step =
    ((unsigned long long)11025 << 32) / 48000ULL;

static void vm_snd_flush(void) {
    if (!vm_snd_open)
        return;
    while (vm_snd_buf_pos < vm_snd_buf_len) {
        long w = abi_audio_stream_write(vm_snd_buf + vm_snd_buf_pos,
                                        (unsigned long)(vm_snd_buf_len - vm_snd_buf_pos));
        if (w <= 0)
            break;
        vm_snd_buf_pos += (int)w;
    }
    if (vm_snd_buf_pos >= vm_snd_buf_len) {
        vm_snd_buf_pos = 0;
        vm_snd_buf_len = 0;
    } else if (vm_snd_buf_pos > 0) {
        int i, rest = vm_snd_buf_len - vm_snd_buf_pos;
        for (i = 0; i < rest; i++)
            vm_snd_buf[i] = vm_snd_buf[vm_snd_buf_pos + i];
        vm_snd_buf_len = rest;
        vm_snd_buf_pos = 0;
    }
}

static void vm_snd_emit(int l, int r) {
    int at;
    if (l > 32767) l = 32767;
    if (l < -32768) l = -32768;
    if (r > 32767) r = 32767;
    if (r < -32768) r = -32768;
    if (vm_snd_buf_len + 4 > (int)sizeof(vm_snd_buf)) {
        vm_snd_flush();
        if (vm_snd_buf_len + 4 > (int)sizeof(vm_snd_buf))
            return;
    }
    at = vm_snd_buf_len;
    vm_snd_buf[at] = (unsigned char)(l & 0xFF);
    vm_snd_buf[at + 1] = (unsigned char)((l >> 8) & 0xFF);
    vm_snd_buf[at + 2] = (unsigned char)(r & 0xFF);
    vm_snd_buf[at + 3] = (unsigned char)((r >> 8) & 0xFF);
    vm_snd_buf_len += 4;
}

static void vm_snd_generate(void) {
    const short *mix = doom_get_sound_buffer();
    int i, start;
    if (!mix)
        return;
    if (!vm_snd_prev_valid) {
        vm_snd_prev_l = mix[0];
        vm_snd_prev_r = mix[1];
        vm_snd_prev_valid = 1;
        start = 1;
    } else {
        start = 0;
    }
    for (i = start; i < 512; i++) {
        int cl = mix[i * 2];
        int cr = mix[i * 2 + 1];
        while (vm_snd_phase < (1ULL << 32)) {
            long long frac = (long long)(vm_snd_phase >> 16);
            int l = (int)((long long)vm_snd_prev_l +
                          ((long long)cl - vm_snd_prev_l) * frac / 65536);
            int r = (int)((long long)vm_snd_prev_r +
                          ((long long)cr - vm_snd_prev_r) * frac / 65536);
            vm_snd_emit(l, r);
            vm_snd_phase += vm_snd_step;
        }
        vm_snd_phase -= (1ULL << 32);
        vm_snd_prev_l = (short)cl;
        vm_snd_prev_r = (short)cr;
    }
    vm_snd_flush();
}

static void vm_snd_poll(void) {
    unsigned long long now, delta;
    int guard = 0;
    if (!vm_snd_open)
        return;
    now = abi_ticks();
    if (now < vm_snd_last_tick)
        vm_snd_last_tick = now;
    delta = now - vm_snd_last_tick;
    if (delta > 100)
        delta = 100;
    vm_snd_last_tick = now;
    vm_snd_debt += delta * 11025ULL;
    while (vm_snd_debt >= 512ULL * 1000ULL && guard < 4) {
        vm_snd_debt -= 512ULL * 1000ULL;
        vm_snd_generate();
        guard++;
    }
    vm_snd_flush();
}

static void vm_snd_reset_clock(void) {
    vm_snd_last_tick = abi_ticks();
    vm_snd_debt = 0;
}

/* ─── Точка входа ──────────────────────────────────────────────────────── */

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    unsigned int i;
    int launched_by_wm;
    static char arg0[] = "doom";
    static char *doom_argv[2];
    (void)vga_offset;

    launched_by_wm = (argc > 1 && argv[1] && argv[1][0] >= '0' &&
                      argv[1][0] <= '9' && argv[1][1] == 0);
    if (!launched_by_wm)
        return;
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

    {
        char user[64];
        if (abi_whoami(user, sizeof(user)) > 0 && user[0] &&
            !(user[0] == 'r' && user[1] == 'o' && user[2] == 'o' &&
              user[3] == 't' && user[4] == 0)) {
            doom_strcpy(vm_home, "/home/");
            doom_concat(vm_home, user);
        } else {
            doom_strcpy(vm_home, "/tmp");
        }
    }

    if (!vm_pick_wad((int)argc, argv)) {
        vm_print("WAD not found\n");
        vm_flush_log();
        vm_show_error("DOOM: WAD not found",
                      "Place doom1.wad in your home directory or run: doom /path/doom1.wad");
        return;
    }

    doom_set_print(vm_print);
    doom_set_malloc(vm_malloc, vm_free);
    doom_set_file_io(vm_open, vm_close, vm_read, vm_write,
                     vm_seek, vm_tell, vm_eof);
    doom_set_gettime(vm_gettime);
    doom_set_exit(vm_exit);
    doom_set_getenv(vm_getenv);

    mb_used = 8; /* 8 МиБ zone: достаточно для shareware и экономит RAM */

    doom_argv[0] = arg0;
    doom_argv[1] = 0;
    doom_init(1, doom_argv, DOOM_FLAG_HIDE_MUSIC_OPTIONS);

    {
        struct vu_audio_info ainfo;
        if (abi_audio_info(&ainfo) == 0 &&
            ainfo.backend == AUDIO_BACKEND_AC97 &&
            abi_audio_stream_open() >= 0) {
            vm_snd_open = 1;
            vm_snd_reset_clock();
        }
    }

    last_update_time = I_GetTime();
    focused = (win->flags & WIN_FOCUSED) != 0;
    vm_prev_mx = MOUSE->magic == MOUSE_MAGIC ? MOUSE->x : 0;
    vm_prev_my = MOUSE->magic == MOUSE_MAGIC ? MOUSE->y : 0;
    vm_prev_buttons = MOUSE->magic == MOUSE_MAGIC ? MOUSE->buttons : 0;

    {
        unsigned long long next_frame = abi_ticks();
        for (;;) {
            int now_focused;
            unsigned long long now;
            if (win->close_req || win->magic != WIN_MAGIC)
                break;
            now_focused = (win->flags & WIN_FOCUSED) != 0;
            if (now_focused != focused) {
                focused = now_focused;
                if (!focused) {
                    vm_release_all();
                } else {
                    last_update_time = I_GetTime();
                    vm_snd_reset_clock();
                }
                vm_prev_mx = MOUSE->magic == MOUSE_MAGIC ? MOUSE->x : 0;
                vm_prev_my = MOUSE->magic == MOUSE_MAGIC ? MOUSE->y : 0;
                vm_prev_buttons = MOUSE->magic == MOUSE_MAGIC ? MOUSE->buttons : 0;
            }
            if (!focused || (win->flags & WIN_MINIMIZED) ||
                !(win->flags & WIN_VISIBLE)) {
                vm_snd_reset_clock();
                abi_sleep(abi_ticks() + 1);
                continue;
            }
            vm_poll_keys();
            vm_poll_mouse(1);
            vm_snd_poll();
            if (win->close_req || win->magic != WIN_MAGIC)
                break;
            now = abi_ticks();
            if (now >= next_frame) {
                doom_update();
                vm_render();
                next_frame = now + (1000ULL / DOOM_FPS);
            }
            abi_sleep(abi_ticks() + 1);
        }
    }

    if (vm_snd_open) {
        vm_snd_flush();
        abi_audio_stream_close();
        vm_snd_open = 0;
    }
    vm_flush_log();
    win->close_req = 1;
    win->dirty++;
}
