/* disktool — текстовая утилита для файловой системы VITAFS2 (VitaminOS26).
 *
 * Работает через VFS (SYS_FS/SYS_STAT/SYS_DISK_LIST/SYS_SYNC), а геометрию
 * и счётчики групп берёт из смонтированного суперблока через
 * FS_OP_STATFS/FS_OP_GROUPSTAT.
 *
 * ВАЖНО: `_start` обязан быть первой функцией в main.c. */

#include "../common/vitauser.h"

#define FS_OP_STATFS    12
#define FS_OP_GROUPSTAT 13

#define MAX_ENTRIES 128
#define MAX_DEPTH   8

#define FT_FILE 1u
#define FT_DIR  2u
#define FT_DEV  3u
#define FT_LINK 4u

/* Раскладки ответов ядра (см. src/syscall.rs). */
struct fs_statfs {
    unsigned int total_blocks;
    unsigned int free_blocks;
    unsigned int total_inodes;
    unsigned int free_inodes;
    unsigned int block_size;
    unsigned int group_count;
    unsigned int inode_size;
    unsigned int blocks_per_group;
    unsigned int inodes_per_group;
    unsigned int journal_start;
    unsigned int journal_blocks;
    unsigned int gdt_start;
    unsigned int gdt_blocks;
    unsigned int root_inode;
    unsigned int flags;
    unsigned int mkfs_time;
};

struct fs_groupstat {
    unsigned int block_bitmap;
    unsigned int inode_bitmap;
    unsigned int inode_table;
    unsigned int free_blocks;
    unsigned int free_inodes;
    unsigned int used_dirs;
    unsigned int flags;
    unsigned int reserved;
};

struct fs_entry {
    unsigned int type;
    unsigned int size;
    unsigned int name_len;
    unsigned int reserved;
    char name[60];
    char pad[4];
};

struct disk_entry {
    unsigned int index;
    unsigned int mb;
    unsigned int live;
    char name[16];
    char model[40];
};

static int cmd_info(void);
static int cmd_df(void);
static int cmd_groups(void);
static int cmd_disks(void);
static int cmd_ls(int argc, char **argv);
static int cmd_tree(int argc, char **argv);
static int cmd_du(int argc, char **argv);
static int cmd_stat(int argc, char **argv);
static int cmd_find(int argc, char **argv);
static int cmd_cat(int argc, char **argv);
static int cmd_hex(int argc, char **argv);
static int cmd_check(int argc, char **argv);
static int cmd_sync(void);
static void usage(void);
static int s_eq(const char *a, const char *b);
static void out_s(const char *s);
static void out_c(char c);

void _start(unsigned long argc, char **argv, unsigned int vga_offset) {
    vu_init(vga_offset);

    if (argc < 2) {
        usage();
        VU_EXIT_CODE(1);
    }
    const char *cmd = argv[1];
    if (s_eq(cmd, "help") || s_eq(cmd, "--help") || s_eq(cmd, "-h")) {
        usage();
        VU_EXIT_CODE(0);
    }

    int rc = 1;
    if (s_eq(cmd, "info")) rc = cmd_info();
    else if (s_eq(cmd, "df")) rc = cmd_df();
    else if (s_eq(cmd, "groups")) rc = cmd_groups();
    else if (s_eq(cmd, "disks")) rc = cmd_disks();
    else if (s_eq(cmd, "ls")) rc = cmd_ls((int)argc, argv);
    else if (s_eq(cmd, "tree")) rc = cmd_tree((int)argc, argv);
    else if (s_eq(cmd, "du")) rc = cmd_du((int)argc, argv);
    else if (s_eq(cmd, "stat")) rc = cmd_stat((int)argc, argv);
    else if (s_eq(cmd, "find")) rc = cmd_find((int)argc, argv);
    else if (s_eq(cmd, "cat")) rc = cmd_cat((int)argc, argv);
    else if (s_eq(cmd, "hex")) rc = cmd_hex((int)argc, argv);
    else if (s_eq(cmd, "check")) rc = cmd_check((int)argc, argv);
    else if (s_eq(cmd, "sync")) rc = cmd_sync();
    else {
        out_s("disktool: unknown command '");
        out_s(cmd);
        out_s("'\n");
        usage();
    }
    VU_EXIT_CODE(rc);
}

/* ─── Вывод и строки ───────────────────────────────────────────────────── */

static int s_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void out_s(const char *s) { vu_puts(s, ATTR_WHITE); }
static void out_c(char c) { vu_put(c, ATTR_WHITE); }

static void out_u(unsigned long long v) {
    char b[24];
    int n = 0;
    if (v == 0) b[n++] = '0';
    while (v > 0) {
        b[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) out_c(b[--n]);
}

static void out_hex_digit(unsigned v) {
    static const char d[] = "0123456789abcdef";
    out_c(d[v & 15]);
}

static void out_hex2(unsigned v) {
    out_hex_digit((v >> 4) & 15);
    out_hex_digit(v & 15);
}

static void out_hex8(unsigned v) {
    for (int i = 7; i >= 0; i--)
        out_hex_digit((v >> (i * 4)) & 15);
}

static void out_octal(unsigned v) {
    char b[16];
    int n = 0;
    if (v == 0) b[n++] = '0';
    while (v > 0) {
        b[n++] = (char)('0' + (v & 7));
        v >>= 3;
    }
    while (n > 0) out_c(b[--n]);
}

static void out_size(unsigned long long bytes) {
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    unsigned long long div = 1;
    int u = 0;
    while (u < 4 && bytes / div >= 1024) {
        div *= 1024;
        u++;
    }
    if (u == 0) {
        out_u(bytes);
        out_s(" B");
        return;
    }
    unsigned long long whole = bytes / div;
    unsigned long long frac = ((bytes % div) * 100) / div;
    out_u(whole);
    out_c('.');
    if (frac < 10) out_c('0');
    out_u(frac);
    out_c(' ');
    out_s(units[u]);
}

static void out_pad2(unsigned v) {
    if (v < 10) out_c('0');
    out_u(v);
}

static void out_time(unsigned long long t) {
    if (t == 0) {
        out_s("-");
        return;
    }
    long long days = (long long)(t / 86400);
    unsigned sec = (unsigned)(t % 86400);
    long long z = days + 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    out_u((unsigned long long)y);
    out_c('-'); out_pad2(m);
    out_c('-'); out_pad2(d);
    out_c(' '); out_pad2(sec / 3600);
    out_c(':'); out_pad2((sec / 60) % 60);
    out_c(':'); out_pad2(sec % 60);
    out_s(" UTC");
}

static int join_path(char *dst, unsigned cap, const char *base, const char *name) {
    unsigned n = 0;
    while (base[n] && n + 1 < cap) {
        dst[n] = base[n];
        n++;
    }
    if (n > 0 && dst[n - 1] == '/') n--;
    if (n > 0) {
        if (n + 1 >= cap) return 0;
        dst[n++] = '/';
    }
    for (unsigned i = 0; name[i]; i++) {
        if (n + 1 >= cap) return 0;
        dst[n++] = name[i];
    }
    dst[n] = '\0';
    return 1;
}

static char type_char(unsigned t) {
    if (t == FT_DIR) return 'd';
    if (t == FT_DEV) return 'c';
    if (t == FT_LINK) return 'l';
    return '-';
}

/* ─── VFS / syscall-обёртки ────────────────────────────────────────────── */

static int fs_statfs(struct fs_statfs *st) {
    return abi_fs(FS_OP_STATFS, st, 0, 0);
}

static int fs_groupstat(unsigned g, struct fs_groupstat *st) {
    return abi_fs(FS_OP_GROUPSTAT, (const void *)(unsigned long)g, st, 0);
}

static int read_dir(const char *path, struct fs_entry *buf, unsigned max) {
    return abi_fs(FS_OP_LS, path, buf,
                  (unsigned long)(max * sizeof(struct fs_entry)));
}

static void error_path(const char *cmd, const char *msg, const char *path) {
    out_s("disktool: ");
    out_s(cmd);
    out_s(": ");
    out_s(msg);
    out_s(": ");
    out_s(path);
    out_c('\n');
}

/* ─── Команды ──────────────────────────────────────────────────────────── */

static int cmd_info(void) {
    struct fs_statfs fs;
    if (fs_statfs(&fs) != 0) {
        out_s("info: filesystem not mounted\n");
        return 1;
    }
    out_s("VITAFS2 filesystem\n");
    out_s("  version:       2\n");
    out_s("  block size:    "); out_u(fs.block_size); out_s(" bytes (");
    out_size(fs.block_size); out_s(")\n");
    out_s("  total blocks:  "); out_u(fs.total_blocks); out_s(" (");
    out_size((unsigned long long)fs.total_blocks * fs.block_size);
    out_s(")\n");
    out_s("  free blocks:   "); out_u(fs.free_blocks); out_s(" (");
    out_size((unsigned long long)fs.free_blocks * fs.block_size);
    out_s(")\n");
    out_s("  total inodes:  "); out_u(fs.total_inodes);
    out_s(" ("); out_u(fs.inode_size); out_s(" bytes each)\n");
    out_s("  free inodes:   "); out_u(fs.free_inodes); out_c('\n');
    out_s("  groups:        "); out_u(fs.group_count);
    out_s(" x "); out_u(fs.blocks_per_group);
    out_s(" blocks, "); out_u(fs.inodes_per_group);
    out_s(" inodes/group\n");
    out_s("  journal:       blocks "); out_u(fs.journal_start);
    out_s(".."); out_u(fs.journal_start + fs.journal_blocks - 1);
    out_s(" ("); out_u(fs.journal_blocks); out_s(" blocks)\n");
    out_s("  group table:   blocks "); out_u(fs.gdt_start);
    out_s(".."); out_u(fs.gdt_start + fs.gdt_blocks - 1);
    out_s(" ("); out_u(fs.gdt_blocks); out_s(" blocks)\n");
    out_s("  root inode:    "); out_u(fs.root_inode); out_c('\n');
    out_s("  flags:         0x"); out_hex8(fs.flags); out_c('\n');
    out_s("  created:       "); out_time(fs.mkfs_time); out_c('\n');
    return 0;
}

static int cmd_df(void) {
    struct fs_statfs fs;
    if (fs_statfs(&fs) != 0) {
        out_s("df: filesystem not mounted\n");
        return 1;
    }
    unsigned long long used_blocks =
        (unsigned long long)fs.total_blocks - fs.free_blocks;
    unsigned long long used_inodes =
        (unsigned long long)fs.total_inodes - fs.free_inodes;
    unsigned pct_b = fs.total_blocks
        ? (unsigned)(used_blocks * 100 / fs.total_blocks) : 0;
    unsigned pct_i = fs.total_inodes
        ? (unsigned)(used_inodes * 100 / fs.total_inodes) : 0;
    out_s("Filesystem     Size      Used     Avail   Use%  Blocks\n");
    out_s("VITAFS2        ");
    out_size((unsigned long long)fs.total_blocks * fs.block_size);
    out_s("  ");
    out_size(used_blocks * fs.block_size);
    out_s("  ");
    out_size((unsigned long long)fs.free_blocks * fs.block_size);
    out_s("  ");
    out_u(pct_b);
    out_s("%  ");
    out_u(used_blocks); out_c('/'); out_u(fs.total_blocks);
    out_c('\n');
    out_s("Inodes         ");
    out_u(fs.total_inodes);
    out_s(" total, "); out_u(used_inodes);
    out_s(" used, "); out_u(fs.free_inodes);
    out_s(" free ("); out_u(pct_i); out_s("% used)\n");
    return 0;
}

static int cmd_groups(void) {
    struct fs_statfs fs;
    if (fs_statfs(&fs) != 0) {
        out_s("groups: filesystem not mounted\n");
        return 1;
    }
    out_s("grp  free_blocks  free_inodes  dirs  block_bitmap  inode_bitmap  inode_table  flags\n");
    int errs = 0;
    for (unsigned g = 0; g < fs.group_count; g++) {
        struct fs_groupstat gs;
        if (fs_groupstat(g, &gs) != 0) {
            out_s("group "); out_u(g); out_s(": cannot read descriptor\n");
            errs++;
            continue;
        }
        out_u(g);
        out_s("    "); out_u(gs.free_blocks);
        out_s("           "); out_u(gs.free_inodes);
        out_s("      "); out_u(gs.used_dirs);
        out_s("     "); out_u(gs.block_bitmap);
        out_s("       "); out_u(gs.inode_bitmap);
        out_s("        "); out_u(gs.inode_table);
        out_s("     0x"); out_hex8(gs.flags);
        out_c('\n');
    }
    return errs ? 1 : 0;
}

static int cmd_disks(void) {
    static struct disk_entry disks[32];
    int n = abi_disk_list(disks, 32);
    if (n < 0) {
        out_s("disks: cannot list block devices\n");
        return 1;
    }
    if (n == 0) {
        out_s("no block devices\n");
        return 0;
    }
    for (int i = 0; i < n; i++) {
        struct disk_entry *d = &disks[i];
        if (d->live) out_s("* ");
        else out_s("  ");
        if (!d->live) {
            out_c('#'); out_u(d->index); out_c(' ');
        }
        out_s(d->name);
        out_s("  "); out_u(d->mb); out_s(" MiB");
        if (d->model[0]) {
            out_s("  ["); out_s(d->model); out_c(']');
        }
        if (d->live) out_s("  (active)");
        out_c('\n');
    }
    return 0;
}

/* Один буфер на уровень рекурсии: 8 * 128 * 80 = 80 КиБ в .bss.
 * shortcut: листинг каталога ограничен 128 записями и глубиной 8;
 * при необходимости поднять MAX_ENTRIES/MAX_DEPTH и вынести обход в
 * итеративный стек. */
static struct fs_entry walk_buf[MAX_DEPTH][MAX_ENTRIES];

static int cmd_ls(int argc, char **argv) {
    const char *path = argc >= 3 ? argv[2] : ".";
    int n = read_dir(path, walk_buf[0], MAX_ENTRIES);
    if (n < 0) {
        error_path("ls", "cannot read directory", path);
        return 1;
    }
    for (int i = 0; i < n; i++) {
        struct fs_entry *e = &walk_buf[0][i];
        out_c(type_char(e->type));
        out_c(' ');
        out_u(e->size);
        out_s("  ");
        out_s(e->name);
        if (e->type == FT_DIR) out_c('/');
        else if (e->type == FT_LINK) out_c('@');
        out_c('\n');
    }
    return 0;
}

static int tree_walk(const char *path, int depth) {
    if (depth >= MAX_DEPTH - 1) {
        for (int d = 0; d < depth + 1; d++) out_s("  ");
        out_s("... (max depth)\n");
        return 1;
    }
    int n = read_dir(path, walk_buf[depth], MAX_ENTRIES);
    if (n < 0) {
        for (int d = 0; d < depth + 1; d++) out_s("  ");
        out_s("? cannot read ");
        out_s(path);
        out_c('\n');
        return 1;
    }
    int errs = 0;
    for (int i = 0; i < n; i++) {
        struct fs_entry *e = &walk_buf[depth][i];
        for (int d = 0; d <= depth; d++) out_s("  ");
        out_s(e->name);
        if (e->type == FT_DIR) {
            out_c('/');
        } else if (e->type == FT_LINK) {
            out_c('@');
        } else if (e->type == FT_DEV) {
            out_c('%');
        } else {
            out_s(" ("); out_size(e->size); out_c(')');
        }
        out_c('\n');
        if (e->type == FT_DIR) {
            char child[512];
            if (!join_path(child, sizeof child, path, e->name)) {
                out_s("  path too long\n");
                errs++;
                continue;
            }
            errs += tree_walk(child, depth + 1) ? 1 : 0;
        }
    }
    return errs ? 1 : 0;
}

static int cmd_tree(int argc, char **argv) {
    const char *root = argc >= 3 ? argv[2] : "/";
    out_s(root);
    out_c('\n');
    return tree_walk(root, 0) ? 1 : 0;
}

static unsigned long long du_walk(const char *path, int depth, int *errs) {
    struct vu_stat st;
    unsigned long long self = 0;
    if (abi_stat(path, &st) == 0)
        self = st.size;
    if (depth >= MAX_DEPTH) {
        (*errs)++;
        return self;
    }
    int n = read_dir(path, walk_buf[depth], MAX_ENTRIES);
    if (n < 0) {
        (*errs)++;
        return self;
    }
    unsigned long long total = self;
    for (int i = 0; i < n; i++) {
        struct fs_entry *e = &walk_buf[depth][i];
        if (e->type == FT_DIR) {
            char child[512];
            if (!join_path(child, sizeof child, path, e->name)) {
                (*errs)++;
                continue;
            }
            total += du_walk(child, depth + 1, errs);
        } else {
            total += e->size;
        }
    }
    out_size(total);
    out_c('\t');
    out_s(path);
    out_c('\n');
    return total;
}

static int cmd_du(int argc, char **argv) {
    const char *path = argc >= 3 ? argv[2] : ".";
    struct vu_stat st;
    if (abi_stat(path, &st) != 0) {
        error_path("du", "cannot stat", path);
        return 1;
    }
    if (st.type != FT_DIR) {
        out_size(st.size);
        out_c('\t');
        out_s(path);
        out_c('\n');
        return 0;
    }
    int errs = 0;
    du_walk(path, 0, &errs);
    return errs ? 1 : 0;
}

static int cmd_stat(int argc, char **argv) {
    if (argc < 3) {
        out_s("usage: disktool stat <path>\n");
        return 1;
    }
    const char *path = argv[2];
    struct vu_stat st;
    if (abi_stat(path, &st) != 0) {
        error_path("stat", "cannot stat", path);
        return 1;
    }
    /* SYS_STAT упаковывает uid в старшие 16 бит поля perms. */
    unsigned perms = st.perms & 0xFFFFu;
    unsigned uid = (st.perms >> 16) & 0xFFFFu;
    const char *tname = "unknown";
    if (st.type == FT_FILE) tname = "file";
    else if (st.type == FT_DIR) tname = "directory";
    else if (st.type == FT_DEV) tname = "chardev";
    else if (st.type == FT_LINK) tname = "symlink";
    out_s("path:   "); out_s(path); out_c('\n');
    out_s("type:   "); out_s(tname); out_c('\n');
    out_s("size:   "); out_u(st.size); out_s(" bytes (");
    out_size(st.size); out_s(")\n");
    out_s("mode:   0"); out_octal(perms); out_c('\n');
    out_s("uid:    "); out_u(uid); out_c('\n');
    out_s("mtime:  "); out_time(st.mtime); out_c('\n');
    return 0;
}

static int cmd_find(int argc, char **argv) {
    if (argc < 3) {
        out_s("usage: disktool find <name>\n");
        return 1;
    }
    static char find_buf[16384];
    int n = abi_fs(FS_OP_FIND, argv[2], find_buf, sizeof find_buf);
    if (n < 0) {
        out_s("find: search failed\n");
        return 1;
    }
    if (n == 0) {
        out_s("(no matches)\n");
        return 0;
    }
    for (int i = 0; i < n; i++)
        vu_put(find_buf[i], ATTR_WHITE);
    return 0;
}

static int cmd_cat(int argc, char **argv) {
    if (argc < 3) {
        out_s("usage: disktool cat <path>\n");
        return 1;
    }
    const char *path = argv[2];
    long fd = abi_open(path, O_RDONLY);
    if (fd < 0) {
        error_path("cat", "cannot open", path);
        return 1;
    }
    static char buf[1024];
    unsigned long long total = 0;
    int truncated = 0;
    for (;;) {
        long n = abi_read((int)fd, buf, sizeof buf);
        if (n <= 0) break;
        for (long i = 0; i < n; i++) {
            if (total >= 8192) {
                truncated = 1;
                break;
            }
            unsigned char c = (unsigned char)buf[i];
            if (c == '\r') continue;
            if (c == '\n') out_c('\n');
            else if (c == '\t') { out_c(' '); out_c(' '); }
            else if (c < 0x20 || c == 0x7F) out_c('.');
            else vu_put((char)c, ATTR_WHITE);
            total++;
        }
        if (truncated) break;
    }
    abi_close((int)fd);
    if (truncated) {
        out_s("\n... (truncated at 8 KiB)\n");
    }
    return 0;
}

static int cmd_hex(int argc, char **argv) {
    if (argc < 3) {
        out_s("usage: disktool hex <path>\n");
        return 1;
    }
    const char *path = argv[2];
    long fd = abi_open(path, O_RDONLY);
    if (fd < 0) {
        error_path("hex", "cannot open", path);
        return 1;
    }
    static unsigned char buf[512];
    long n = abi_read((int)fd, buf, sizeof buf);
    abi_close((int)fd);
    if (n < 0) {
        out_s("hex: read failed\n");
        return 1;
    }
    for (long row = 0; row < n; row += 16) {
        out_hex8((unsigned)row);
        out_s("  ");
        for (int i = 0; i < 16; i++) {
            if (i == 8) out_c(' ');
            if (row + i < n) out_hex2(buf[row + i]);
            else out_s("  ");
            out_c(' ');
        }
        out_c(' ');
        for (int i = 0; i < 16 && row + i < n; i++) {
            unsigned char c = buf[row + i];
            out_c(c >= 0x20 && c < 0x7F ? (char)c : '.');
        }
        out_c('\n');
    }
    if (n == 512) out_s("... (truncated at 512 bytes)\n");
    return 0;
}

struct check_counts {
    unsigned long long dirs;
    unsigned long long files;
    unsigned long long links;
    unsigned long long devs;
    unsigned long long bytes;
};

static void check_walk(const char *path, int depth,
                       struct check_counts *cc, int *errs) {
    if (depth >= MAX_DEPTH) {
        error_path("check", "max depth reached at", path);
        (*errs)++;
        return;
    }
    int n = read_dir(path, walk_buf[depth], MAX_ENTRIES);
    if (n < 0) {
        error_path("check", "cannot read directory", path);
        (*errs)++;
        return;
    }
    for (int i = 0; i < n; i++) {
        struct fs_entry *e = &walk_buf[depth][i];
        if (e->type == FT_DIR) {
            cc->dirs++;
            char child[512];
            if (!join_path(child, sizeof child, path, e->name)) {
                error_path("check", "path too long", path);
                (*errs)++;
                continue;
            }
            check_walk(child, depth + 1, cc, errs);
        } else if (e->type == FT_FILE) {
            cc->files++;
            cc->bytes += e->size;
        } else if (e->type == FT_LINK) {
            cc->links++;
            cc->bytes += e->size;
        } else {
            cc->devs++;
        }
    }
}

static int cmd_check(int argc, char **argv) {
    const char *root = argc >= 3 ? argv[2] : "/";
    struct check_counts cc = {0, 0, 0, 0, 0};
    int errs = 0;
    struct vu_stat st;
    if (abi_stat(root, &st) != 0) {
        error_path("check", "cannot stat", root);
        return 1;
    }
    if (st.type == FT_DIR) {
        cc.dirs = 1;
        check_walk(root, 0, &cc, &errs);
    } else if (st.type == FT_FILE) {
        cc.files = 1;
        cc.bytes = st.size;
    } else if (st.type == FT_LINK) {
        cc.links = 1;
        cc.bytes = st.size;
    } else {
        cc.devs = 1;
    }
    out_s("checked "); out_s(root); out_s(": ");
    out_u(cc.dirs); out_s(" dirs, ");
    out_u(cc.files); out_s(" files, ");
    out_u(cc.links); out_s(" links, ");
    out_u(cc.devs); out_s(" devices, ");
    out_size(cc.bytes); out_s(" logical\n");
    if (errs) {
        out_s("FAILED: "); out_u((unsigned long long)errs);
        out_s(" error(s)\n");
        return 1;
    }
    out_s("OK\n");
    return 0;
}

static int cmd_sync(void) {
    if (abi_sync() != 0) {
        out_s("sync: failed (disabled in config or disk error)\n");
        return 1;
    }
    out_s("filesystem synced\n");
    return 0;
}

static void usage(void) {
    out_s("disktool - VITAFS2 filesystem utility for VitaminOS26\n\n");
    out_s("usage: disktool <command> [args]\n");
    out_s("  info              filesystem geometry and counters\n");
    out_s("  df                block and inode usage\n");
    out_s("  groups            per-group block/inode descriptors\n");
    out_s("  disks             list block devices\n");
    out_s("  ls [path]         list directory entries\n");
    out_s("  tree [path]       recursive directory tree\n");
    out_s("  du [path]         directory sizes (default .)\n");
    out_s("  stat <path>       file metadata\n");
    out_s("  find <name>       search files by name\n");
    out_s("  cat <path>        print text file (first 8 KiB)\n");
    out_s("  hex <path>        hex dump file (first 512 bytes)\n");
    out_s("  check [path]      verify tree is readable (default /)\n");
    out_s("  sync              flush filesystem caches and journal\n");
    out_s("  help              this help\n");
}
