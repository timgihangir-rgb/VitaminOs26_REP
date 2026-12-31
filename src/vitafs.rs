// src/vitafs.rs
//
// VITAFS2 — блочная журналируемая файловая система VitaminOS26.
//
// Формат вдохновлён ext2/ext3: суперблок с контрольной суммой, группы
// блоков со своими битмапами и таблицами inode, inode 256 байт с
// прямыми/одинарными/двойными/тройными косвенными указателями, каталоги
// с записями переменной длины и ссылками "."/"..", а также блочный WAL
// (src/wal.rs), который защищает все изменения метаданных и данных.
//
// Подробная раскладка диска — docs/fs.md.

use alloc::vec;
use crate::blockdev::BLOCK_SIZE;

pub const MAGIC: &[u8; 8] = b"VITAFS2\0";
pub const VERSION: u32 = 2;

// ─── Геометрия и фиксированные области ────────────────────────────────────
pub const JOURNAL_START: u32 = 1;
pub const JOURNAL_BLOCKS: u32 = 64; // блоки 1..=64
pub const GDT_START: u32 = 65;
pub const GDT_BLOCKS: u32 = 8; // 8 * 64 = 512 групп
pub const GROUP0_START: u32 = GDT_START + GDT_BLOCKS; // 73

pub const BLOCKS_PER_GROUP: u32 = 8192; // 32 МиБ
pub const INODES_PER_GROUP: u32 = 512;
pub const INODE_SIZE: usize = 256;
pub const INODES_PER_BLOCK: u32 = (BLOCK_SIZE / INODE_SIZE) as u32; // 16
pub const INODE_TABLE_BLOCKS: u32 = INODES_PER_GROUP / INODES_PER_BLOCK; // 32
pub const GROUP_BLOCK_BITMAP: u32 = 0;
pub const GROUP_INODE_BITMAP: u32 = 1;
pub const GROUP_INODE_TABLE: u32 = 2;
pub const GROUP_META_BLOCKS: u32 = GROUP_INODE_TABLE + INODE_TABLE_BLOCKS; // 34

pub const MAX_GROUPS: u32 = GDT_BLOCKS * (BLOCK_SIZE as u32 / 64); // 512
pub const MAX_TOTAL_BLOCKS: u32 =
    GROUP0_START + MAX_GROUPS * BLOCKS_PER_GROUP;

pub const ROOT_INODE: u32 = 2;

#[allow(dead_code)]
pub const FLAG_DIRTY: u32 = 1 << 0;

pub fn crc32(data: &[u8]) -> u32 {
    let mut crc: u32 = 0xFFFF_FFFF;
    let mut i = 0;
    while i < data.len() {
        crc ^= data[i] as u32;
        let mut bit = 0;
        while bit < 8 {
            if crc & 1 != 0 {
                crc = (crc >> 1) ^ 0xEDB8_8320;
            } else {
                crc >>= 1;
            }
            bit += 1;
        }
        i += 1;
    }
    !crc
}

// ─── Суперблок ────────────────────────────────────────────────────────────
mod off {
    pub const MAGIC: usize = 0;
    pub const VERSION: usize = 8;
    pub const BLOCK_SIZE: usize = 12;
    pub const TOTAL_BLOCKS: usize = 16;
    pub const TOTAL_INODES: usize = 20;
    pub const FREE_BLOCKS: usize = 24;
    pub const FREE_INODES: usize = 28;
    pub const JOURNAL_START: usize = 32;
    pub const JOURNAL_BLOCKS: usize = 36;
    pub const GDT_START: usize = 40;
    pub const GDT_BLOCKS: usize = 44;
    pub const BLOCKS_PER_GROUP: usize = 48;
    pub const INODES_PER_GROUP: usize = 52;
    pub const INODE_SIZE: usize = 56;
    pub const INODE_TABLE_BLOCKS: usize = 60;
    pub const GROUP_COUNT: usize = 64;
    pub const ROOT_INODE: usize = 68;
    pub const FLAGS: usize = 72;
    pub const MKFS_TIME: usize = 76;
    pub const CHECKSUM: usize = 96;
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Superblock {
    pub version: u32,
    pub block_size: u32,
    pub total_blocks: u32,
    pub total_inodes: u32,
    pub free_blocks: u32,
    pub free_inodes: u32,
    pub journal_start: u32,
    pub journal_blocks: u32,
    pub gdt_start: u32,
    pub gdt_blocks: u32,
    pub blocks_per_group: u32,
    pub inodes_per_group: u32,
    pub inode_size: u32,
    pub inode_table_blocks: u32,
    pub group_count: u32,
    pub root_inode: u32,
    pub flags: u32,
    pub mkfs_time: u32,
}

impl Superblock {
    pub fn groups_for_blocks(total_blocks: u32) -> u32 {
        if total_blocks <= GROUP0_START {
            return 0;
        }
        let n = (total_blocks - GROUP0_START).saturating_add(BLOCKS_PER_GROUP - 1)
            / BLOCKS_PER_GROUP;
        core::cmp::min(n, MAX_GROUPS)
    }

    pub fn for_image(bytes: u64) -> Superblock {
        let mut total_blocks = (bytes / BLOCK_SIZE as u64) as u32;
        if total_blocks > MAX_TOTAL_BLOCKS {
            total_blocks = MAX_TOTAL_BLOCKS;
        }
        let group_count = Self::groups_for_blocks(total_blocks);
        let total_inodes = group_count.saturating_mul(INODES_PER_GROUP);
        let mut free_blocks = 0u32;
        let mut free_inodes = 0u32;
        for g in 0..group_count {
            let start = group_start(g);
            let actual = core::cmp::min(BLOCKS_PER_GROUP, total_blocks.saturating_sub(start));
            free_blocks = free_blocks.saturating_add(actual.saturating_sub(GROUP_META_BLOCKS));
            free_inodes = free_inodes.saturating_add(INODES_PER_GROUP);
        }
        if group_count > 0 && free_inodes >= 3 {
            free_inodes -= 3; // 0, 1 зарезервированы, 2 — корень
        }
        if free_blocks > 0 {
            free_blocks -= 1; // блок корневого каталога
        }
        Superblock {
            version: VERSION,
            block_size: BLOCK_SIZE as u32,
            total_blocks,
            total_inodes,
            free_blocks,
            free_inodes,
            journal_start: JOURNAL_START,
            journal_blocks: JOURNAL_BLOCKS,
            gdt_start: GDT_START,
            gdt_blocks: GDT_BLOCKS,
            blocks_per_group: BLOCKS_PER_GROUP,
            inodes_per_group: INODES_PER_GROUP,
            inode_size: INODE_SIZE as u32,
            inode_table_blocks: INODE_TABLE_BLOCKS,
            group_count,
            root_inode: ROOT_INODE,
            flags: 0,
            mkfs_time: 0,
        }
    }

    pub fn decode(buf: &[u8; BLOCK_SIZE]) -> Option<Superblock> {
        if &buf[off::MAGIC..off::MAGIC + 8] != MAGIC {
            return None;
        }
        let g32 = |o: usize| -> u32 {
            let mut b = [0u8; 4];
            b.copy_from_slice(&buf[o..o + 4]);
            u32::from_le_bytes(b)
        };
        let stored = g32(off::CHECKSUM);
        let mut check = [0u8; 128];
        check.copy_from_slice(&buf[..128]);
        check[off::CHECKSUM..off::CHECKSUM + 4].fill(0);
        if crc32(&check) != stored {
            return None;
        }
        let sb = Superblock {
            version: g32(off::VERSION),
            block_size: g32(off::BLOCK_SIZE),
            total_blocks: g32(off::TOTAL_BLOCKS),
            total_inodes: g32(off::TOTAL_INODES),
            free_blocks: g32(off::FREE_BLOCKS),
            free_inodes: g32(off::FREE_INODES),
            journal_start: g32(off::JOURNAL_START),
            journal_blocks: g32(off::JOURNAL_BLOCKS),
            gdt_start: g32(off::GDT_START),
            gdt_blocks: g32(off::GDT_BLOCKS),
            blocks_per_group: g32(off::BLOCKS_PER_GROUP),
            inodes_per_group: g32(off::INODES_PER_GROUP),
            inode_size: g32(off::INODE_SIZE),
            inode_table_blocks: g32(off::INODE_TABLE_BLOCKS),
            group_count: g32(off::GROUP_COUNT),
            root_inode: g32(off::ROOT_INODE),
            flags: g32(off::FLAGS),
            mkfs_time: g32(off::MKFS_TIME),
        };
        if !sb.validate() {
            return None;
        }
        Some(sb)
    }

    pub fn encode(&self, out: &mut [u8; BLOCK_SIZE]) {
        *out = [0u8; BLOCK_SIZE];
        out[off::MAGIC..off::MAGIC + 8].copy_from_slice(MAGIC);
        let mut put = |o: usize, v: u32| out[o..o + 4].copy_from_slice(&v.to_le_bytes());
        put(off::VERSION, self.version);
        put(off::BLOCK_SIZE, self.block_size);
        put(off::TOTAL_BLOCKS, self.total_blocks);
        put(off::TOTAL_INODES, self.total_inodes);
        put(off::FREE_BLOCKS, self.free_blocks);
        put(off::FREE_INODES, self.free_inodes);
        put(off::JOURNAL_START, self.journal_start);
        put(off::JOURNAL_BLOCKS, self.journal_blocks);
        put(off::GDT_START, self.gdt_start);
        put(off::GDT_BLOCKS, self.gdt_blocks);
        put(off::BLOCKS_PER_GROUP, self.blocks_per_group);
        put(off::INODES_PER_GROUP, self.inodes_per_group);
        put(off::INODE_SIZE, self.inode_size);
        put(off::INODE_TABLE_BLOCKS, self.inode_table_blocks);
        put(off::GROUP_COUNT, self.group_count);
        put(off::ROOT_INODE, self.root_inode);
        put(off::FLAGS, self.flags);
        put(off::MKFS_TIME, self.mkfs_time);
        let mut check = [0u8; 128];
        check.copy_from_slice(&out[..128]);
        let c = crc32(&check);
        out[off::CHECKSUM..off::CHECKSUM + 4].copy_from_slice(&c.to_le_bytes());
    }

    pub fn validate(&self) -> bool {
        if self.version != VERSION
            || self.block_size != BLOCK_SIZE as u32
            || self.total_blocks > MAX_TOTAL_BLOCKS
            || self.total_blocks <= GROUP0_START + GROUP_META_BLOCKS
            || self.journal_start != JOURNAL_START
            || self.journal_blocks != JOURNAL_BLOCKS
            || self.gdt_start != GDT_START
            || self.gdt_blocks != GDT_BLOCKS
            || self.blocks_per_group != BLOCKS_PER_GROUP
            || self.inodes_per_group != INODES_PER_GROUP
            || self.inode_size != INODE_SIZE as u32
            || self.inode_table_blocks != INODE_TABLE_BLOCKS
            || self.root_inode != ROOT_INODE
        {
            return false;
        }
        let expected_groups = Self::groups_for_blocks(self.total_blocks);
        if self.group_count == 0
            || self.group_count > MAX_GROUPS
            || self.group_count != expected_groups
        {
            return false;
        }
        if self.total_inodes != self.group_count.saturating_mul(INODES_PER_GROUP) {
            return false;
        }
        if self.root_inode >= self.total_inodes {
            return false;
        }
        // Метаданные последней группы обязаны помещаться в диск.
        let last = self.group_count - 1;
        let last_start = group_start(last);
        if self.total_blocks < last_start + GROUP_META_BLOCKS {
            return false;
        }
        if self.free_blocks > self.total_blocks
            || self.free_inodes > self.total_inodes
        {
            return false;
        }
        true
    }
}

pub fn group_start(g: u32) -> u32 {
    GROUP0_START + g * BLOCKS_PER_GROUP
}

pub fn group_blocks(sb: &Superblock, g: u32) -> u32 {
    if g >= sb.group_count {
        return 0;
    }
    let start = group_start(g);
    if start >= sb.total_blocks {
        return 0;
    }
    core::cmp::min(BLOCKS_PER_GROUP, sb.total_blocks - start)
}

pub fn group_block_bitmap_block(g: u32) -> u32 {
    group_start(g) + GROUP_BLOCK_BITMAP
}

pub fn group_inode_bitmap_block(g: u32) -> u32 {
    group_start(g) + GROUP_INODE_BITMAP
}

pub fn group_inode_table_block(g: u32) -> u32 {
    group_start(g) + GROUP_INODE_TABLE
}

pub fn group_data_start(g: u32) -> u32 {
    group_start(g) + GROUP_META_BLOCKS
}

// ─── Групповые дескрипторы ────────────────────────────────────────────────
const GD_SIZE: usize = 64;
const GD_CHECKSUM_OFF: usize = 28;
const GD_PER_BLOCK: usize = BLOCK_SIZE / GD_SIZE;

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct GroupDesc {
    pub block_bitmap: u32,
    pub inode_bitmap: u32,
    pub inode_table: u32,
    pub free_blocks: u32,
    pub free_inodes: u32,
    pub used_dirs: u32,
    pub flags: u32,
}

impl GroupDesc {
    const fn empty() -> GroupDesc {
        GroupDesc {
            block_bitmap: 0,
            inode_bitmap: 0,
            inode_table: 0,
            free_blocks: 0,
            free_inodes: 0,
            used_dirs: 0,
            flags: 0,
        }
    }
}

fn gd_block_of(g: u32) -> u64 {
    (GDT_START + (g / GD_PER_BLOCK as u32)) as u64
}

fn gd_index_in_block(g: u32) -> usize {
    (g as usize % GD_PER_BLOCK) * GD_SIZE
}

fn gd_decode(raw: &[u8]) -> Option<GroupDesc> {
    if raw.len() < GD_SIZE {
        return None;
    }
    let g32 = |o: usize| -> u32 {
        u32::from_le_bytes([raw[o], raw[o + 1], raw[o + 2], raw[o + 3]])
    };
    let stored = g32(GD_CHECKSUM_OFF);
    let mut tmp = [0u8; GD_SIZE];
    tmp.copy_from_slice(&raw[..GD_SIZE]);
    tmp[GD_CHECKSUM_OFF..GD_CHECKSUM_OFF + 4].fill(0);
    if crc32(&tmp) != stored {
        return None;
    }
    Some(GroupDesc {
        block_bitmap: g32(0),
        inode_bitmap: g32(4),
        inode_table: g32(8),
        free_blocks: g32(12),
        free_inodes: g32(16),
        used_dirs: g32(20),
        flags: g32(24),
    })
}

fn gd_encode(desc: &GroupDesc, out: &mut [u8; GD_SIZE]) {
    *out = [0u8; GD_SIZE];
    let mut put = |o: usize, v: u32| out[o..o + 4].copy_from_slice(&v.to_le_bytes());
    put(0, desc.block_bitmap);
    put(4, desc.inode_bitmap);
    put(8, desc.inode_table);
    put(12, desc.free_blocks);
    put(16, desc.free_inodes);
    put(20, desc.used_dirs);
    put(24, desc.flags);
    let c = crc32(out);
    out[GD_CHECKSUM_OFF..GD_CHECKSUM_OFF + 4].copy_from_slice(&c.to_le_bytes());
}

pub fn read_group_desc(sb: &Superblock, g: u32) -> Option<GroupDesc> {
    if g >= sb.group_count {
        return None;
    }
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(gd_block_of(g), &mut buf) {
        return None;
    }
    let o = gd_index_in_block(g);
    gd_decode(&buf[o..o + GD_SIZE])
}

fn write_group_desc(sb: &Superblock, g: u32, desc: &GroupDesc) -> bool {
    if g >= sb.group_count {
        return false;
    }
    let blk = gd_block_of(g);
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(blk, &mut buf) {
        return false;
    }
    let o = gd_index_in_block(g);
    let mut raw = [0u8; GD_SIZE];
    gd_encode(desc, &mut raw);
    buf[o..o + GD_SIZE].copy_from_slice(&raw);
    fs_write_block(blk, &buf)
}

// ─── Битмапы и их кодирование ─────────────────────────────────────────────
pub const fn bitmap_blocks_needed(bits: u32) -> u32 {
    (bits + BLOCK_SIZE as u32 * 8 - 1) / (BLOCK_SIZE as u32 * 8)
}

fn bit_get(data: &[u8], idx: usize) -> bool {
    match data.get(idx >> 3) {
        Some(b) => b & (1 << (idx & 7)) != 0,
        None => false,
    }
}

fn bit_set(data: &mut [u8], idx: usize) {
    if let Some(b) = data.get_mut(idx >> 3) {
        *b |= 1 << (idx & 7);
    }
}

fn bit_clear(data: &mut [u8], idx: usize) {
    if let Some(b) = data.get_mut(idx >> 3) {
        *b &= !(1 << (idx & 7));
    }
}

fn first_zero(data: &[u8], limit_bits: usize) -> Option<usize> {
    let full_bytes = limit_bits / 8;
    let mut i = 0;
    while i < full_bytes && i < data.len() {
        let b = data[i];
        if b != 0xFF {
            let mut bit = 0;
            while bit < 8 {
                if b & (1 << bit) == 0 {
                    return Some(i * 8 + bit);
                }
                bit += 1;
            }
        }
        i += 1;
    }
    let rem = limit_bits % 8;
    if rem > 0 && full_bytes < data.len() {
        let b = data[full_bytes];
        let mut bit = 0;
        while bit < rem {
            if b & (1 << bit) == 0 {
                return Some(full_bytes * 8 + bit);
            }
            bit += 1;
        }
    }
    None
}

fn count_zeros(data: &[u8], limit_bits: usize) -> u32 {
    let mut n = 0u32;
    let mut idx = 0;
    while idx < limit_bits {
        if !bit_get(data, idx) {
            n = n.saturating_add(1);
        }
        idx += 1;
    }
    n
}

// ─── Блочный I/O сквозь WAL ────────────────────────────────────────────────
fn fs_read_block(bno: u64, out: &mut [u8; BLOCK_SIZE]) -> bool {
    if crate::wal::read_through(bno, out) {
        return true;
    }
    crate::bcache::read(bno, out).is_ok()
}

fn fs_write_block(bno: u64, buf: &[u8; BLOCK_SIZE]) -> bool {
    if crate::wal::txn_active() && crate::wal::stage(bno, buf) {
        return true;
    }
    crate::bcache::write(bno, buf).is_ok()
}

pub fn capture_dirty_inodes_into_wal() -> bool {
    static RAW: crate::sync::TaskCell<[u8; INODE_SIZE]> = crate::sync::TaskCell::new([0; INODE_SIZE]);
    static BUF: crate::sync::TaskCell<[u8; BLOCK_SIZE]> = crate::sync::TaskCell::new([0; BLOCK_SIZE]);
    // Вызывается из wal::commit_all под VFS_LOCK; диск/кэш внутри уже умеют
    // ждать с прерываниями, поэтому здесь without_interrupts не нужен.
    crate::sync::vfs_locked(|g| {
        let sb = current_sb();
        let raw = RAW.get(g);
        let buf = BUF.get(g);
        for i in 0..INODE_CACHE_SLOTS {
            let (ino, mut node) = {
                let c = ICACHE.get(g);
                if c.table[i].state != IState::Dirty {
                    continue;
                }
                (c.table[i].ino, c.table[i].node)
            };
            node.encode(raw);
            let grp = ino / INODES_PER_GROUP;
            let local = ino % INODES_PER_GROUP;
            let Some(desc) = read_group_desc(&sb, grp) else {
                return false;
            };
            let blk = (desc.inode_table + local / INODES_PER_BLOCK) as u64;
            let off = (local % INODES_PER_BLOCK) as usize * INODE_SIZE;
            if !fs_read_block(blk, buf) {
                return false;
            }
            buf[off..off + INODE_SIZE].copy_from_slice(raw);
            if !crate::wal::stage(blk, buf) {
                return false;
            }
            ICACHE.get(g).table[i].state = IState::Clean;
        }
        true
    })
}

// ─── Дисковый inode ───────────────────────────────────────────────────────
// Режим mode на диске совмещает POSIX-тип и права (S_IFREG/S_IFDIR/...).
#[allow(dead_code)]
pub const TYPE_FREE: u16 = 0;
pub const TYPE_FILE: u16 = 1;
pub const TYPE_DIR: u16 = 2;
pub const TYPE_SYMLINK: u16 = 3;
#[allow(dead_code)]
pub const TYPE_CHARDEV: u16 = 4;
#[allow(dead_code)]
pub const TYPE_BLKDEV: u16 = 5;

pub const SYMLINK_MAX: usize = 60;
pub const DIRECT_BLOCKS: usize = 12;
pub const PTRS_PER_BLOCK: usize = BLOCK_SIZE / 4;
pub const MAX_FILE_BLOCKS: u64 =
    (DIRECT_BLOCKS + PTRS_PER_BLOCK + PTRS_PER_BLOCK * PTRS_PER_BLOCK
        + PTRS_PER_BLOCK * PTRS_PER_BLOCK * PTRS_PER_BLOCK) as u64;

pub const MODE_REG: u16 = 0o100000;
pub const MODE_DIR: u16 = 0o040000;
pub const MODE_SYMLINK: u16 = 0o120000;
pub const MODE_CHARDEV: u16 = 0o020000;
pub const MODE_BLKDEV: u16 = 0o060000;

fn itype_to_mode(itype: u16) -> u16 {
    match itype {
        TYPE_FILE => MODE_REG,
        TYPE_DIR => MODE_DIR,
        TYPE_SYMLINK => MODE_SYMLINK,
        TYPE_CHARDEV => MODE_CHARDEV,
        TYPE_BLKDEV => MODE_BLKDEV,
        _ => 0,
    }
}

fn mode_to_itype(mode: u16) -> u16 {
    match mode & 0o170000 {
        MODE_REG => TYPE_FILE,
        MODE_DIR => TYPE_DIR,
        MODE_SYMLINK => TYPE_SYMLINK,
        MODE_CHARDEV => TYPE_CHARDEV,
        MODE_BLKDEV => TYPE_BLKDEV,
        _ => TYPE_FREE,
    }
}

const INO_MODE: usize = 0;
const INO_LINKS: usize = 2;
const INO_FLAGS: usize = 4;
const INO_SIZE: usize = 8;
const INO_ATIME: usize = 16;
const INO_CTIME: usize = 20;
const INO_MTIME: usize = 24;
const INO_DTIME: usize = 28;
const INO_UID: usize = 32;
const INO_GID: usize = 36;
const INO_DEV: usize = 40;
const INO_BLOCKS: usize = 44;
const INO_PTRS: usize = 48;
const INO_GEN: usize = 108;
const INO_CHECKSUM: usize = 112;

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct DiskInode {
    pub itype: u16,
    pub perms: u16,
    pub size: u64,
    pub links: u32,
    pub atime: u32,
    pub ctime: u32,
    pub mtime: u32,
    pub dtime: u32,
    pub uid: u32,
    pub gid: u32,
    pub device_id: u32,
    pub blocks: u32,
    pub flags: u32,
    pub generation: u32,
    pub target: [u8; SYMLINK_MAX],
    pub direct: [u32; DIRECT_BLOCKS],
    pub indirect1: u32,
    pub indirect2: u32,
    pub indirect3: u32,
}

impl DiskInode {
    pub const fn zeroed(itype: u16) -> DiskInode {
        DiskInode {
            itype,
            perms: if itype == TYPE_DIR { 0o755 } else { 0o644 },
            size: 0,
            links: 1,
            atime: 0,
            ctime: 0,
            mtime: 0,
            dtime: 0,
            uid: 0,
            gid: 0,
            device_id: 0,
            blocks: 0,
            flags: 0,
            generation: 0,
            target: [0; SYMLINK_MAX],
            direct: [0; DIRECT_BLOCKS],
            indirect1: 0,
            indirect2: 0,
            indirect3: 0,
        }
    }

    pub fn decode(buf: &[u8; INODE_SIZE]) -> Option<DiskInode> {
        let g16 = |o: usize| -> u16 { u16::from_le_bytes([buf[o], buf[o + 1]]) };
        let g32 = |o: usize| -> u32 {
            u32::from_le_bytes([buf[o], buf[o + 1], buf[o + 2], buf[o + 3]])
        };
        let g64 = |o: usize| -> u64 {
            let mut b = [0u8; 8];
            b.copy_from_slice(&buf[o..o + 8]);
            u64::from_le_bytes(b)
        };
        let mode = g16(INO_MODE);
        if mode == 0 {
            if buf.iter().all(|&b| b == 0) {
                return Some(DiskInode::zeroed(TYPE_FREE));
            }
            return None;
        }
        let stored = g32(INO_CHECKSUM);
        let mut tmp = [0u8; INODE_SIZE];
        tmp.copy_from_slice(buf);
        tmp[INO_CHECKSUM..INO_CHECKSUM + 4].fill(0);
        if crc32(&tmp) != stored {
            return None;
        }
        let itype = mode_to_itype(mode);
        if itype == TYPE_FREE {
            return None;
        }
        let mut target = [0u8; SYMLINK_MAX];
        let mut direct = [0u32; DIRECT_BLOCKS];
        let mut inode = DiskInode {
            itype,
            perms: mode & 0o7777,
            size: g64(INO_SIZE),
            links: g16(INO_LINKS) as u32,
            atime: g32(INO_ATIME),
            ctime: g32(INO_CTIME),
            mtime: g32(INO_MTIME),
            dtime: g32(INO_DTIME),
            uid: g32(INO_UID),
            gid: g32(INO_GID),
            device_id: g32(INO_DEV),
            blocks: g32(INO_BLOCKS),
            flags: g32(INO_FLAGS),
            generation: g32(INO_GEN),
            target,
            direct,
            indirect1: 0,
            indirect2: 0,
            indirect3: 0,
        };
        if itype == TYPE_SYMLINK && inode.size <= SYMLINK_MAX as u64 {
            let n = inode.size as usize;
            target.copy_from_slice(&buf[INO_PTRS..INO_PTRS + n]);
            inode.target = target;
            return Some(inode);
        }
        for (i, d) in direct.iter_mut().enumerate() {
            *d = g32(INO_PTRS + i * 4);
        }
        inode.direct = direct;
        inode.indirect1 = g32(INO_PTRS + DIRECT_BLOCKS * 4);
        inode.indirect2 = g32(INO_PTRS + DIRECT_BLOCKS * 4 + 4);
        inode.indirect3 = g32(INO_PTRS + DIRECT_BLOCKS * 4 + 8);
        Some(inode)
    }

    pub fn encode(&self, out: &mut [u8; INODE_SIZE]) {
        *out = [0u8; INODE_SIZE];
        if self.itype == TYPE_FREE {
            return;
        }
        fn put16(out: &mut [u8], o: usize, v: u16) {
            out[o..o + 2].copy_from_slice(&v.to_le_bytes());
        }
        fn put32(out: &mut [u8], o: usize, v: u32) {
            out[o..o + 4].copy_from_slice(&v.to_le_bytes());
        }
        fn put64(out: &mut [u8], o: usize, v: u64) {
            out[o..o + 8].copy_from_slice(&v.to_le_bytes());
        }
        put16(out, INO_MODE, itype_to_mode(self.itype) | (self.perms & 0o7777));
        put16(out, INO_LINKS, self.links.min(u16::MAX as u32) as u16);
        put32(out, INO_FLAGS, self.flags);
        put64(out, INO_SIZE, self.size);
        put32(out, INO_ATIME, self.atime);
        put32(out, INO_CTIME, self.ctime);
        put32(out, INO_MTIME, self.mtime);
        put32(out, INO_DTIME, self.dtime);
        put32(out, INO_UID, self.uid);
        put32(out, INO_GID, self.gid);
        put32(out, INO_DEV, self.device_id);
        put32(out, INO_BLOCKS, self.blocks);
        if self.itype == TYPE_SYMLINK && self.size <= SYMLINK_MAX as u64 {
            let n = self.size as usize;
            out[INO_PTRS..INO_PTRS + n].copy_from_slice(&self.target[..n]);
        } else {
            let mut i = 0;
            while i < DIRECT_BLOCKS {
                put32(out, INO_PTRS + i * 4, self.direct[i]);
                i += 1;
            }
            put32(out, INO_PTRS + DIRECT_BLOCKS * 4, self.indirect1);
            put32(out, INO_PTRS + DIRECT_BLOCKS * 4 + 4, self.indirect2);
            put32(out, INO_PTRS + DIRECT_BLOCKS * 4 + 8, self.indirect3);
        }
        put32(out, INO_GEN, self.generation);
        put32(out, INO_CHECKSUM, 0);
        let c = crc32(out);
        out[INO_CHECKSUM..INO_CHECKSUM + 4].copy_from_slice(&c.to_le_bytes());
    }

    pub fn target_str(&self) -> Option<&str> {
        if self.itype != TYPE_SYMLINK || self.size > SYMLINK_MAX as u64 {
            return None;
        }
        let len = self.size as usize;
        core::str::from_utf8(&self.target[..len]).ok()
    }

    pub fn set_target(&mut self, s: &str) -> bool {
        let b = s.as_bytes();
        if b.is_empty() || b.len() > SYMLINK_MAX {
            return false;
        }
        self.target = [0; SYMLINK_MAX];
        self.target[..b.len()].copy_from_slice(b);
        true
    }

    pub fn n_data_blocks(&self) -> u32 {
        if self.itype != TYPE_DIR && self.itype != TYPE_FILE {
            return 0;
        }
        let bs = BLOCK_SIZE as u64;
        let blocks = (self.size.saturating_add(bs - 1)) / bs;
        core::cmp::min(blocks, u32::MAX as u64) as u32
    }

    #[allow(dead_code)]
    pub fn block_list(&self) -> Option<alloc::vec::Vec<u32>> {
        // Совместимость: для больших файлов с двойными/тройными косвенными
        // этот список не строится целиком; используется только в старых
        // самотестах. Возвращаем прямые и первый косвенный.
        let n = self.n_data_blocks() as usize;
        if self.itype == TYPE_SYMLINK {
            return Some(alloc::vec::Vec::new());
        }
        let mut v = alloc::vec::Vec::with_capacity(n);
        for i in 0..core::cmp::min(n, DIRECT_BLOCKS) {
            if self.direct[i] == 0 {
                return None;
            }
            v.push(self.direct[i]);
        }
        if n > DIRECT_BLOCKS {
            if self.indirect1 == 0 {
                return None;
            }
            let mut blk = [0u8; BLOCK_SIZE];
            crate::bcache::read(self.indirect1 as u64, &mut blk).ok()?;
            for i in 0..core::cmp::min(n - DIRECT_BLOCKS, PTRS_PER_BLOCK) {
                let o = i * 4;
                let p = u32::from_le_bytes(blk[o..o + 4].try_into().ok()?);
                if p == 0 {
                    return None;
                }
                v.push(p);
            }
        }
        Some(v)
    }
}

pub fn read_inode(sb: &Superblock, ino: u32) -> Option<DiskInode> {
    if ino >= sb.total_inodes {
        return None;
    }
    let g = ino / INODES_PER_GROUP;
    let local = ino % INODES_PER_GROUP;
    let desc = read_group_desc(sb, g)?;
    let block = (desc.inode_table + local / INODES_PER_BLOCK) as u64;
    let slot = (local % INODES_PER_BLOCK) as usize * INODE_SIZE;
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(block, &mut buf) {
        return None;
    }
    let mut raw = [0u8; INODE_SIZE];
    raw.copy_from_slice(&buf[slot..slot + INODE_SIZE]);
    DiskInode::decode(&raw)
}

pub fn write_inode(sb: &Superblock, ino: u32, node: &DiskInode) -> bool {
    if ino >= sb.total_inodes {
        return false;
    }
    let g = ino / INODES_PER_GROUP;
    let local = ino % INODES_PER_GROUP;
    let Some(desc) = read_group_desc(sb, g) else {
        return false;
    };
    let block = (desc.inode_table + local / INODES_PER_BLOCK) as u64;
    let slot = (local % INODES_PER_BLOCK) as usize * INODE_SIZE;
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(block, &mut buf) {
        return false;
    }
    let mut raw = [0u8; INODE_SIZE];
    node.encode(&mut raw);
    buf[slot..slot + INODE_SIZE].copy_from_slice(&raw);
    fs_write_block(block, &buf)
}

pub fn boot_sb() -> Superblock {
    Superblock::for_image(8 * 1024 * 1024)
}

pub fn current_sb() -> Superblock {
    mounted_sb().copied().unwrap_or_else(boot_sb)
}

// ─── Inode cache (LRU + undo для WAL abort) ───────────────────────────────
pub const INODE_CACHE_SLOTS: usize = 128;

#[derive(Clone, Copy, PartialEq)]
enum IState {
    Free,
    Clean,
    Dirty,
}

#[derive(Clone, Copy)]
struct IEntry {
    ino: u32,
    node: DiskInode,
    state: IState,
    stamp: u64,
    pins: u32,
}

#[derive(Clone, Copy)]
struct IcacheUndo {
    idx: usize,
    ino: u32,
    node: DiskInode,
    state: IState,
    pins: u32,
}

struct InodeCache {
    clock: u64,
    table: [IEntry; INODE_CACHE_SLOTS],
    undo: [IcacheUndo; INODE_CACHE_SLOTS],
    undo_n: usize,
    stats: (u64, u64),
}

impl InodeCache {
    const EMPTY: InodeCache = InodeCache {
        clock: 0,
        table: [IEntry {
            ino: 0,
            node: DiskInode::zeroed(TYPE_FREE),
            state: IState::Free,
            stamp: 0,
            pins: 0,
        }; INODE_CACHE_SLOTS],
        undo: [IcacheUndo {
            idx: 0,
            ino: 0,
            node: DiskInode::zeroed(TYPE_FREE),
            state: IState::Free,
            pins: 0,
        }; INODE_CACHE_SLOTS],
        undo_n: 0,
        stats: (0, 0),
    };

    fn tick(&mut self) -> u64 {
        self.clock = self.clock.wrapping_add(1);
        self.clock
    }

    fn note(&mut self, idx: usize) {
        if !crate::wal::txn_active() {
            return;
        }
        let mut i = 0;
        while i < self.undo_n {
            if self.undo[i].idx == idx {
                return;
            }
            i += 1;
        }
        if self.undo_n >= INODE_CACHE_SLOTS {
            return;
        }
        let e = &self.table[idx];
        self.undo[self.undo_n] = IcacheUndo {
            idx,
            ino: e.ino,
            node: e.node,
            state: e.state,
            pins: e.pins,
        };
        self.undo_n += 1;
    }

    fn pick_victim(&mut self, ino: u32) -> Option<usize> {
        let mut free_idx = None;
        let mut lru_idx = None;
        let mut lru_stamp = u64::MAX;
        let mut i = 0;
        while i < INODE_CACHE_SLOTS {
            let e = &self.table[i];
            match e.state {
                IState::Free => {
                    if free_idx.is_none() {
                        free_idx = Some(i);
                    }
                }
                _ => {
                    if e.ino == ino {
                        self.note(i);
                        return Some(i);
                    }
                    if e.pins == 0 && e.stamp < lru_stamp {
                        lru_stamp = e.stamp;
                        lru_idx = Some(i);
                    }
                }
            }
            i += 1;
        }
        let idx = free_idx.or(lru_idx)?;
        self.note(idx);
        if self.table[idx].state == IState::Dirty {
            let e = self.table[idx];
            if !write_inode(&current_sb(), e.ino, &e.node) {
                return None;
            }
        }
        Some(idx)
    }
}

static ICACHE: crate::sync::TaskCell<InodeCache> = crate::sync::TaskCell::new(InodeCache::EMPTY);

pub fn icache_rollback() {
    crate::sync::vfs_locked(|g| {
        let c = ICACHE.get(g);
        while c.undo_n > 0 {
            c.undo_n -= 1;
            let u = c.undo[c.undo_n];
            let e = &mut c.table[u.idx];
            e.ino = u.ino;
            e.node = u.node;
            e.state = u.state;
            e.pins = u.pins;
        }
    });
}

pub fn icache_undo_clear() {
    crate::sync::vfs_locked(|g| {
        ICACHE.get(g).undo_n = 0;
    });
}

pub fn iget(sb: &Superblock, ino: u32) -> Option<DiskInode> {
    // Доступ к inode-кэшу сериализован VFS_LOCK; вытеснение внутри чтения
    // блока безопасно (прерывания не гасим, UI/таймер продолжают работать).
    crate::sync::vfs_locked(|g| {
        let c = ICACHE.get(g);
        let mut i = 0;
        while i < INODE_CACHE_SLOTS {
            if c.table[i].state != IState::Free && c.table[i].ino == ino {
                let stamp = c.tick();
                c.table[i].stamp = stamp;
                c.stats.0 = c.stats.0.wrapping_add(1);
                return Some(c.table[i].node);
            }
            i += 1;
        }
        c.stats.1 = c.stats.1.wrapping_add(1);
        let node = read_inode(sb, ino)?;
        let idx = c.pick_victim(ino)?;
        let stamp = c.tick();
        let e = &mut c.table[idx];
        e.ino = ino;
        e.node = node;
        e.state = IState::Clean;
        e.stamp = stamp;
        e.pins = 0;
        Some(node)
    })
}

pub fn iput(_sb: &Superblock, ino: u32, node: &DiskInode) -> bool {
    crate::sync::vfs_locked(|g| {
        let c = ICACHE.get(g);
        let idx = match c.pick_victim(ino) {
            Some(i) => i,
            None => return false,
        };
        let stamp = c.tick();
        let e = &mut c.table[idx];
        e.ino = ino;
        e.node = *node;
        e.state = IState::Dirty;
        e.stamp = stamp;
        true
    })
}

pub fn set_owner(sb: &Superblock, ino: u32, uid: u16) -> bool {
    let mut node = match iget(sb, ino) {
        Some(n) => n,
        None => return false,
    };
    node.uid = uid as u32;
    iput(sb, ino, &node)
}

pub fn set_perms(sb: &Superblock, ino: u32, perms: u16) -> bool {
    let mut node = match iget(sb, ino) {
        Some(n) => n,
        None => return false,
    };
    node.perms = perms & 0o7777;
    iput(sb, ino, &node)
}

fn refresh_superblock_counts() {
    let Some(cur) = mounted_sb().copied() else {
        return;
    };
    if crate::wal::txn_active() {
        return;
    }
    let mut free_blocks = 0u32;
    let mut free_inodes = 0u32;
    let mut g = 0u32;
    while g < cur.group_count {
        let Some(d) = read_group_desc(&cur, g) else {
            return;
        };
        free_blocks = free_blocks.saturating_add(d.free_blocks);
        free_inodes = free_inodes.saturating_add(d.free_inodes);
        g += 1;
    }
    if free_blocks == cur.free_blocks && free_inodes == cur.free_inodes {
        return;
    }
    let mut fixed = cur;
    fixed.free_blocks = free_blocks;
    fixed.free_inodes = free_inodes;
    let mut buf = [0u8; BLOCK_SIZE];
    fixed.encode(&mut buf);
    if fs_write_block(0, &buf) {
        set_mount_sb(Some(fixed));
    }
}

pub fn sync_all() -> bool {
    if !iflush_all() {
        return false;
    }
    refresh_superblock_counts();
    if !crate::bcache::flush_all() {
        return false;
    }
    crate::blockdev::flush_disk()
}

pub fn iflush_all() -> bool {
    crate::sync::vfs_locked(|g| {
        let sb = current_sb();
        let c = ICACHE.get(g);
        let mut ok = true;
        let mut i = 0;
        while i < INODE_CACHE_SLOTS {
            if c.table[i].state == IState::Dirty {
                if write_inode(&sb, c.table[i].ino, &c.table[i].node) {
                    c.table[i].state = IState::Clean;
                } else {
                    ok = false;
                }
            }
            i += 1;
        }
        ok
    })
}

#[allow(dead_code)]
pub fn idrop_all() {
    crate::sync::vfs_locked(|g| {
        let c = ICACHE.get(g);
        let mut i = 0;
        while i < INODE_CACHE_SLOTS {
            c.table[i].state = IState::Free;
            c.table[i].pins = 0;
            i += 1;
        }
    });
}

#[allow(dead_code)]
pub fn pin(ino: u32) -> bool {
    crate::sync::vfs_locked(|g| {
        let c = ICACHE.get(g);
        let mut i = 0;
        while i < INODE_CACHE_SLOTS {
            if c.table[i].state != IState::Free && c.table[i].ino == ino {
                c.table[i].pins += 1;
                return true;
            }
            i += 1;
        }
        false
    })
}

#[allow(dead_code)]
pub fn unpin(ino: u32) {
    crate::sync::vfs_locked(|g| {
        let c = ICACHE.get(g);
        let mut i = 0;
        while i < INODE_CACHE_SLOTS {
            if c.table[i].state != IState::Free && c.table[i].ino == ino
                && c.table[i].pins > 0
            {
                c.table[i].pins -= 1;
                return;
            }
            i += 1;
        }
    });
}

// ─── Выделение блоков и inode ─────────────────────────────────────────────
fn data_block_ok(sb: &Superblock, bno: u32) -> bool {
    if bno < GROUP0_START {
        return false;
    }
    let rel = bno - GROUP0_START;
    let g = rel / BLOCKS_PER_GROUP;
    let off = rel % BLOCKS_PER_GROUP;
    if g >= sb.group_count {
        return false;
    }
    let actual = group_blocks(sb, g);
    off >= GROUP_META_BLOCKS && off < actual
}

fn block_group_and_off(sb: &Superblock, bno: u32) -> Option<(u32, u32)> {
    if bno < GROUP0_START {
        return None;
    }
    let rel = bno - GROUP0_START;
    let g = rel / BLOCKS_PER_GROUP;
    if g >= sb.group_count {
        return None;
    }
    Some((g, rel % BLOCKS_PER_GROUP))
}

pub fn alloc_data_block(sb: &Superblock) -> Option<u64> {
    let mut g = 0;
    while g < sb.group_count {
        let desc = read_group_desc(sb, g)?;
        if desc.free_blocks == 0 {
            g += 1;
            continue;
        }
        let mut bm = [0u8; BLOCK_SIZE];
        if !fs_read_block(desc.block_bitmap as u64, &mut bm) {
            return None;
        }
        let actual = group_blocks(sb, g) as usize;
        if let Some(bit) = first_zero(&bm, actual) {
            if bit as u32 >= GROUP_META_BLOCKS {
                bit_set(&mut bm, bit);
                if !fs_write_block(desc.block_bitmap as u64, &bm) {
                    return None;
                }
                let mut nd = desc;
                nd.free_blocks = nd.free_blocks.saturating_sub(1);
                if !write_group_desc(sb, g, &nd) {
                    return None;
                }
                let bno = group_start(g) + bit as u32;
                if data_block_ok(sb, bno) {
                    return Some(bno as u64);
                }
                bit_clear(&mut bm, bit);
                let _ = fs_write_block(desc.block_bitmap as u64, &bm);
                nd.free_blocks = nd.free_blocks.saturating_add(1);
                let _ = write_group_desc(sb, g, &nd);
                return None;
            }
        }
        g += 1;
    }
    None
}

pub fn free_data_block(sb: &Superblock, bno: u64) -> bool {
    if bno > u32::MAX as u64 {
        return false;
    }
    let bno = bno as u32;
    let Some((g, off)) = block_group_and_off(sb, bno) else {
        return false;
    };
    if off < GROUP_META_BLOCKS || off >= group_blocks(sb, g) {
        return false;
    }
    let Some(desc) = read_group_desc(sb, g) else {
        return false;
    };
    let mut bm = [0u8; BLOCK_SIZE];
    if !fs_read_block(desc.block_bitmap as u64, &mut bm) {
        return false;
    }
    if !bit_get(&bm, off as usize) {
        return false;
    }
    bit_clear(&mut bm, off as usize);
    if !fs_write_block(desc.block_bitmap as u64, &bm) {
        return false;
    }
    let mut nd = desc;
    nd.free_blocks = nd.free_blocks.saturating_add(1);
    write_group_desc(sb, g, &nd)
}

pub fn alloc_inode(sb: &Superblock) -> Option<u32> {
    let mut g = 0;
    while g < sb.group_count {
        let desc = read_group_desc(sb, g)?;
        if desc.free_inodes == 0 {
            g += 1;
            continue;
        }
        let mut bm = [0u8; BLOCK_SIZE];
        if !fs_read_block(desc.inode_bitmap as u64, &mut bm) {
            return None;
        }
        let actual = core::cmp::min(INODES_PER_GROUP as usize, sb.total_inodes as usize);
        if let Some(bit) = first_zero(&bm, actual) {
            let ino = g * INODES_PER_GROUP + bit as u32;
            if ino < 3 {
                bit_set(&mut bm, bit);
                let _ = fs_write_block(desc.inode_bitmap as u64, &bm);
                continue;
            }
            bit_set(&mut bm, bit);
            if !fs_write_block(desc.inode_bitmap as u64, &bm) {
                return None;
            }
            let mut nd = desc;
            nd.free_inodes = nd.free_inodes.saturating_sub(1);
            if !write_group_desc(sb, g, &nd) {
                return None;
            }
            return Some(ino);
        }
        g += 1;
    }
    None
}

pub fn free_inode(sb: &Superblock, ino: u32) -> bool {
    if ino < 3 || ino >= sb.total_inodes {
        return false;
    }
    let g = ino / INODES_PER_GROUP;
    let local = ino % INODES_PER_GROUP;
    let Some(desc) = read_group_desc(sb, g) else {
        return false;
    };
    let mut bm = [0u8; BLOCK_SIZE];
    if !fs_read_block(desc.inode_bitmap as u64, &mut bm) {
        return false;
    }
    if !bit_get(&bm, local as usize) {
        return false;
    }
    bit_clear(&mut bm, local as usize);
    if !fs_write_block(desc.inode_bitmap as u64, &bm) {
        return false;
    }
    let mut nd = desc;
    nd.free_inodes = nd.free_inodes.saturating_add(1);
    write_group_desc(sb, g, &nd)
}

pub fn count_free_data_blocks(sb: &Superblock) -> u32 {
    let mut total = 0u32;
    let mut g = 0;
    while g < sb.group_count {
        if let Some(d) = read_group_desc(sb, g) {
            total = total.saturating_add(d.free_blocks);
        }
        g += 1;
    }
    total
}

// ─── Блоки файлов (прямые + 1/2/3-косвенные) ──────────────────────────────
fn read_ptr(sb: &Superblock, tbl: u32, slot: usize) -> Option<u32> {
    if !data_block_ok(sb, tbl) || slot >= PTRS_PER_BLOCK {
        return None;
    }
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(tbl as u64, &mut buf) {
        return None;
    }
    let o = slot * 4;
    Some(u32::from_le_bytes(buf[o..o + 4].try_into().ok()?))
}

fn write_ptr(sb: &Superblock, tbl: u32, slot: usize, val: u32) -> bool {
    if !data_block_ok(sb, tbl) || slot >= PTRS_PER_BLOCK {
        return false;
    }
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(tbl as u64, &mut buf) {
        return false;
    }
    let o = slot * 4;
    buf[o..o + 4].copy_from_slice(&val.to_le_bytes());
    fs_write_block(tbl as u64, &buf)
}

fn alloc_empty_block(sb: &Superblock) -> Option<u32> {
    let b = alloc_data_block(sb)? as u32;
    let zeros = [0u8; BLOCK_SIZE];
    if !fs_write_block(b as u64, &zeros) {
        free_data_block(sb, b as u64);
        return None;
    }
    Some(b)
}

fn lookup_block(sb: &Superblock, node: &DiskInode, idx: u64) -> Result<Option<u32>, ()> {
    if idx >= MAX_FILE_BLOCKS {
        return Err(());
    }
    if idx < DIRECT_BLOCKS as u64 {
        let b = node.direct[idx as usize];
        if b == 0 {
            return Ok(None);
        }
        return if data_block_ok(sb, b) { Ok(Some(b)) } else { Err(()) };
    }
    let i1 = idx - DIRECT_BLOCKS as u64;
    if i1 < PTRS_PER_BLOCK as u64 {
        if node.indirect1 == 0 {
            return Ok(None);
        }
        if !data_block_ok(sb, node.indirect1) {
            return Err(());
        }
        let p = read_ptr(sb, node.indirect1, i1 as usize).ok_or(())?;
        if p == 0 {
            return Ok(None);
        }
        return if data_block_ok(sb, p) { Ok(Some(p)) } else { Err(()) };
    }
    let i2 = i1 - PTRS_PER_BLOCK as u64;
    let p2cap = (PTRS_PER_BLOCK * PTRS_PER_BLOCK) as u64;
    if i2 < p2cap {
        if node.indirect2 == 0 {
            return Ok(None);
        }
        if !data_block_ok(sb, node.indirect2) {
            return Err(());
        }
        let p1 = read_ptr(sb, node.indirect2, (i2 / PTRS_PER_BLOCK as u64) as usize)
            .ok_or(())?;
        if p1 == 0 {
            return Ok(None);
        }
        if !data_block_ok(sb, p1) {
            return Err(());
        }
        let p = read_ptr(sb, p1, (i2 % PTRS_PER_BLOCK as u64) as usize).ok_or(())?;
        if p == 0 {
            return Ok(None);
        }
        return if data_block_ok(sb, p) { Ok(Some(p)) } else { Err(()) };
    }
    let i3 = i2 - p2cap;
    if i3 >= p2cap * PTRS_PER_BLOCK as u64 {
        return Err(());
    }
    if node.indirect3 == 0 {
        return Ok(None);
    }
    if !data_block_ok(sb, node.indirect3) {
        return Err(());
    }
    let p2 = read_ptr(
        sb,
        node.indirect3,
        (i3 / (PTRS_PER_BLOCK * PTRS_PER_BLOCK) as u64) as usize,
    )
    .ok_or(())?;
    if p2 == 0 {
        return Ok(None);
    }
    if !data_block_ok(sb, p2) {
        return Err(());
    }
    let p1 = read_ptr(
        sb,
        p2,
        ((i3 / PTRS_PER_BLOCK as u64) % PTRS_PER_BLOCK as u64) as usize,
    )
    .ok_or(())?;
    if p1 == 0 {
        return Ok(None);
    }
    if !data_block_ok(sb, p1) {
        return Err(());
    }
    let p = read_ptr(sb, p1, (i3 % PTRS_PER_BLOCK as u64) as usize).ok_or(())?;
    if p == 0 {
        return Ok(None);
    }
    if data_block_ok(sb, p) {
        Ok(Some(p))
    } else {
        Err(())
    }
}

fn get_or_alloc_table(
    sb: &Superblock,
    node: &mut DiskInode,
    which: u8,
) -> Option<u32> {
    let cur = match which {
        1 => node.indirect1,
        2 => node.indirect2,
        _ => node.indirect3,
    };
    if cur != 0 {
        if !data_block_ok(sb, cur) {
            return None;
        }
        return Some(cur);
    }
    let b = alloc_empty_block(sb)?;
    match which {
        1 => node.indirect1 = b,
        2 => node.indirect2 = b,
        _ => node.indirect3 = b,
    }
    node.blocks = node.blocks.saturating_add(1);
    Some(b)
}

fn write_block_at(
    sb: &Superblock,
    node: &mut DiskInode,
    idx: u64,
    buf: &[u8; BLOCK_SIZE],
) -> Option<u64> {
    if idx >= MAX_FILE_BLOCKS {
        return None;
    }
    let data_bno: u32;
    if idx < DIRECT_BLOCKS as u64 {
        let i = idx as usize;
        if node.direct[i] == 0 {
            let b = alloc_data_block(sb)? as u32;
            node.direct[i] = b;
            node.blocks = node.blocks.saturating_add(1);
        }
        if !data_block_ok(sb, node.direct[i]) {
            return None;
        }
        data_bno = node.direct[i];
    } else {
        let i1 = idx - DIRECT_BLOCKS as u64;
        if i1 < PTRS_PER_BLOCK as u64 {
            let tbl = get_or_alloc_table(sb, node, 1)?;
            let slot = i1 as usize;
            let existing = read_ptr(sb, tbl, slot)?;
            if existing == 0 {
                let fresh = alloc_data_block(sb)? as u32;
                if !data_block_ok(sb, fresh) || !write_ptr(sb, tbl, slot, fresh) {
                    free_data_block(sb, fresh as u64);
                    return None;
                }
                node.blocks = node.blocks.saturating_add(1);
                data_bno = fresh;
            } else {
                if !data_block_ok(sb, existing) {
                    return None;
                }
                data_bno = existing;
            }
        } else {
            let i2 = i1 - PTRS_PER_BLOCK as u64;
            let p2cap = (PTRS_PER_BLOCK * PTRS_PER_BLOCK) as u64;
            if i2 < p2cap {
                let top = get_or_alloc_table(sb, node, 2)?;
                let s1 = (i2 / PTRS_PER_BLOCK as u64) as usize;
                let s2 = (i2 % PTRS_PER_BLOCK as u64) as usize;
                let mut mid = read_ptr(sb, top, s1)?;
                if mid == 0 {
                    let fresh = alloc_empty_block(sb)?;
                    if !write_ptr(sb, top, s1, fresh) {
                        free_data_block(sb, fresh as u64);
                        return None;
                    }
                    node.blocks = node.blocks.saturating_add(1);
                    mid = fresh;
                }
                if !data_block_ok(sb, mid) {
                    return None;
                }
                let existing = read_ptr(sb, mid, s2)?;
                if existing == 0 {
                    let fresh = alloc_data_block(sb)? as u32;
                    if !data_block_ok(sb, fresh) || !write_ptr(sb, mid, s2, fresh) {
                        free_data_block(sb, fresh as u64);
                        return None;
                    }
                    node.blocks = node.blocks.saturating_add(1);
                    data_bno = fresh;
                } else {
                    if !data_block_ok(sb, existing) {
                        return None;
                    }
                    data_bno = existing;
                }
            } else {
                let i3 = i2 - p2cap;
                let s0 = (i3 / (PTRS_PER_BLOCK * PTRS_PER_BLOCK) as u64) as usize;
                let s1 = ((i3 / PTRS_PER_BLOCK as u64) % PTRS_PER_BLOCK as u64) as usize;
                let s2 = (i3 % PTRS_PER_BLOCK as u64) as usize;
                let top = get_or_alloc_table(sb, node, 3)?;
                let mut l1 = read_ptr(sb, top, s0)?;
                if l1 == 0 {
                    let fresh = alloc_empty_block(sb)?;
                    if !write_ptr(sb, top, s0, fresh) {
                        free_data_block(sb, fresh as u64);
                        return None;
                    }
                    node.blocks = node.blocks.saturating_add(1);
                    l1 = fresh;
                }
                if !data_block_ok(sb, l1) {
                    return None;
                }
                let mut l2 = read_ptr(sb, l1, s1)?;
                if l2 == 0 {
                    let fresh = alloc_empty_block(sb)?;
                    if !write_ptr(sb, l1, s1, fresh) {
                        free_data_block(sb, fresh as u64);
                        return None;
                    }
                    node.blocks = node.blocks.saturating_add(1);
                    l2 = fresh;
                }
                if !data_block_ok(sb, l2) {
                    return None;
                }
                let existing = read_ptr(sb, l2, s2)?;
                if existing == 0 {
                    let fresh = alloc_data_block(sb)? as u32;
                    if !data_block_ok(sb, fresh) || !write_ptr(sb, l2, s2, fresh) {
                        free_data_block(sb, fresh as u64);
                        return None;
                    }
                    node.blocks = node.blocks.saturating_add(1);
                    data_bno = fresh;
                } else {
                    if !data_block_ok(sb, existing) {
                        return None;
                    }
                    data_bno = existing;
                }
            }
        }
    }
    if !fs_write_block(data_bno as u64, buf) {
        return None;
    }
    Some(data_bno as u64)
}

pub fn file_read_block(
    sb: &Superblock,
    ino: u32,
    idx: u32,
    buf: &mut [u8; BLOCK_SIZE],
) -> Option<()> {
    let node = iget(sb, ino)?;
    let bno = lookup_block(sb, &node, idx as u64).ok()??;
    if !data_block_ok(sb, bno) || !fs_read_block(bno as u64, buf) {
        return None;
    }
    Some(())
}

pub fn file_write_block(
    sb: &Superblock,
    node: &mut DiskInode,
    idx: u32,
    buf: &[u8; BLOCK_SIZE],
) -> Option<u64> {
    write_block_at(sb, node, idx as u64, buf)
}

// ─── Файловые операции ────────────────────────────────────────────────────
pub fn file_read_range(
    sb: &Superblock,
    ino: u32,
    offset: u64,
    buf: &mut [u8],
) -> Option<usize> {
    let node = iget(sb, ino)?;
    if node.itype != TYPE_FILE && node.itype != TYPE_DIR {
        return None;
    }
    if offset >= node.size {
        return Some(0);
    }
    let to_read = core::cmp::min(buf.len() as u64, node.size - offset) as usize;
    if to_read == 0 {
        return Some(0);
    }
    let first = offset / BLOCK_SIZE as u64;
    let last = (offset + to_read as u64 - 1) / BLOCK_SIZE as u64;
    let mut done = 0usize;
    let mut bi = first;
    let mut blk = [0u8; BLOCK_SIZE];
    while bi <= last {
        let from = offset.saturating_sub(bi * BLOCK_SIZE as u64) as usize;
        let to = core::cmp::min(
            BLOCK_SIZE,
            (offset + to_read as u64 - bi * BLOCK_SIZE as u64) as usize,
        );
        let n = to - from;
        let bno = lookup_block(sb, &node, bi).ok()?;
        if let Some(b) = bno {
            if !data_block_ok(sb, b) || !fs_read_block(b as u64, &mut blk) {
                return None;
            }
            buf[done..done + n].copy_from_slice(&blk[from..to]);
        } else {
            for x in &mut buf[done..done + n] {
                *x = 0;
            }
        }
        done += n;
        if done >= to_read {
            break;
        }
        bi += 1;
    }
    Some(done)
}

pub fn file_write_range(
    sb: &Superblock,
    ino: u32,
    offset: u64,
    data: &[u8],
) -> Option<usize> {
    let mut node = iget(sb, ino)?;
    if node.itype != TYPE_FILE {
        return None;
    }
    let end = offset.checked_add(data.len() as u64)?;
    if end / BLOCK_SIZE as u64 >= MAX_FILE_BLOCKS {
        return None;
    }
    if data.is_empty() {
        let now = crate::rtc::now_unix() as u32;
        node.mtime = now;
        node.ctime = now;
        if node.size < offset {
            node.size = offset;
        }
        return if iput(sb, ino, &node) { Some(0) } else { None };
    }
    let first = offset / BLOCK_SIZE as u64;
    let last = (end - 1) / BLOCK_SIZE as u64;
    let mut done = 0usize;
    let mut bi = first;
    while bi <= last {
        let block_start = bi * BLOCK_SIZE as u64;
        let from = offset.max(block_start).saturating_sub(block_start) as usize;
        let to = (core::cmp::min(end, block_start + BLOCK_SIZE as u64) - block_start) as usize;
        let mut blk = [0u8; BLOCK_SIZE];
        if from > 0 || to < BLOCK_SIZE {
            if let Ok(Some(b)) = lookup_block(sb, &node, bi) {
                if data_block_ok(sb, b) && !fs_read_block(b as u64, &mut blk) {
                    return None;
                }
            }
        }
        blk[from..to].copy_from_slice(&data[done..done + (to - from)]);
        write_block_at(sb, &mut node, bi, &blk)?;
        done += to - from;
        if done >= data.len() {
            break;
        }
        bi += 1;
    }
    if end > node.size {
        node.size = end;
    }
    let now = crate::rtc::now_unix() as u32;
    node.mtime = now;
    node.ctime = now;
    if !iput(sb, ino, &node) {
        return None;
    }
    Some(done)
}

pub fn file_read_all(sb: &Superblock, ino: u32) -> Option<alloc::vec::Vec<u8>> {
    let node = iget(sb, ino)?;
    if node.itype != TYPE_FILE && node.itype != TYPE_DIR {
        return None;
    }
    let len = usize::try_from(node.size).ok()?;
    if len > 64 * 1024 * 1024 {
        return None;
    }
    let mut out = alloc::vec![0u8; len];
    let n = file_read_range(sb, ino, 0, &mut out)?;
    if n != len {
        return None;
    }
    Some(out)
}

fn free_indirect(sb: &Superblock, blk: u32, level: u8) -> bool {
    if blk == 0 {
        return true;
    }
    if !data_block_ok(sb, blk) {
        return false;
    }
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(blk as u64, &mut buf) {
        return false;
    }
    let mut i = 0;
    let mut ok = true;
    while i < PTRS_PER_BLOCK {
        let o = i * 4;
        let p = u32::from_le_bytes(buf[o..o + 4].try_into().unwrap_or([0; 4]));
        if p != 0 {
            if level <= 1 {
                if !free_data_block(sb, p as u64) {
                    ok = false;
                }
            } else if !free_indirect(sb, p, level - 1) {
                ok = false;
            }
        }
        i += 1;
    }
    if !free_data_block(sb, blk as u64) {
        ok = false;
    }
    ok
}

fn free_inode_blocks(sb: &Superblock, node: &mut DiskInode) -> bool {
    let mut ok = true;
    let mut i = 0;
    while i < DIRECT_BLOCKS {
        if node.direct[i] != 0 {
            if !free_data_block(sb, node.direct[i] as u64) {
                ok = false;
            }
            node.direct[i] = 0;
        }
        i += 1;
    }
    if node.indirect1 != 0 {
        if !free_indirect(sb, node.indirect1, 1) {
            ok = false;
        }
        node.indirect1 = 0;
    }
    if node.indirect2 != 0 {
        if !free_indirect(sb, node.indirect2, 2) {
            ok = false;
        }
        node.indirect2 = 0;
    }
    if node.indirect3 != 0 {
        if !free_indirect(sb, node.indirect3, 3) {
            ok = false;
        }
        node.indirect3 = 0;
    }
    node.blocks = 0;
    ok
}

pub fn file_write_all(sb: &Superblock, ino: u32, data: &[u8]) -> bool {
    let mut node = match iget(sb, ino) {
        Some(n) if n.itype == TYPE_FILE || n.itype == TYPE_DIR => n,
        _ => return false,
    };
    if node.itype == TYPE_DIR {
        return false;
    }
    let nblocks = (data.len() + BLOCK_SIZE - 1) / BLOCK_SIZE;
    let has_indirect = node.indirect1 != 0 || node.indirect2 != 0 || node.indirect3 != 0;
    if has_indirect {
        // Большие файлы с косвенными таблицами переписываем с нуля.
        if !free_inode_blocks(sb, &mut node) {
            return false;
        }
    } else {
        // Файл в пределах прямых ссылок: переиспользуем уже выделенные
        // блоки. Иначе каждая перезапись крошечного лог-файла (ticker,
        // clock.log) освобождала и заново выделяла блок, трогая битмапы,
        // GDT и заставляя WAL писать их на диск.
        let mut i = nblocks;
        while i < DIRECT_BLOCKS {
            if node.direct[i] != 0 {
                if !free_data_block(sb, node.direct[i] as u64) {
                    return false;
                }
                node.direct[i] = 0;
                node.blocks = node.blocks.saturating_sub(1);
            }
            i += 1;
        }
    }
    node.size = 0;
    let mut chunk = [0u8; BLOCK_SIZE];
    let mut i = 0;
    while i < nblocks {
        let start = i * BLOCK_SIZE;
        let end = core::cmp::min(start + BLOCK_SIZE, data.len());
        chunk.fill(0);
        chunk[..end - start].copy_from_slice(&data[start..end]);
        if write_block_at(sb, &mut node, i as u64, &chunk).is_none() {
            return false;
        }
        i += 1;
    }
    node.size = data.len() as u64;
    let now = crate::rtc::now_unix() as u32;
    node.mtime = now;
    node.ctime = now;
    iput(sb, ino, &node)
}

// ─── Каталоги (ext2-подобные записи переменной длины) ──────────────────────
pub const DIRENT_NAME_MAX: usize = 255;
const DIRENT_HEADER: usize = 8;
const DIRENT_TYPE_REG: u8 = 1;
const DIRENT_TYPE_DIR: u8 = 2;
const DIRENT_TYPE_CHR: u8 = 3;
const DIRENT_TYPE_BLK: u8 = 4;
const DIRENT_TYPE_SYM: u8 = 7;

#[derive(Debug, Clone, PartialEq)]
pub struct Dirent {
    pub ino: u32,
    pub name: alloc::string::String,
}

fn dir_type_of(itype: u16) -> u8 {
    match itype {
        TYPE_DIR => DIRENT_TYPE_DIR,
        TYPE_CHARDEV => DIRENT_TYPE_CHR,
        TYPE_BLKDEV => DIRENT_TYPE_BLK,
        TYPE_SYMLINK => DIRENT_TYPE_SYM,
        _ => DIRENT_TYPE_REG,
    }
}

fn rec_len_for(name_len: usize) -> usize {
    let n = DIRENT_HEADER + name_len;
    (n + 3) & !3
}

fn dirent_parse(buf: &[u8], off: usize) -> Option<(u32, usize, &[u8], usize)> {
    if off + DIRENT_HEADER > buf.len() {
        return None;
    }
    let ino = u32::from_le_bytes(buf[off..off + 4].try_into().ok()?);
    let rec_len = u16::from_le_bytes(buf[off + 4..off + 6].try_into().ok()?) as usize;
    let name_len = buf[off + 6] as usize;
    if rec_len < DIRENT_HEADER || rec_len % 4 != 0 || off + rec_len > buf.len() {
        return None;
    }
    if name_len > rec_len - DIRENT_HEADER || name_len == 0 || name_len > DIRENT_NAME_MAX {
        return None;
    }
    let name = &buf[off + DIRENT_HEADER..off + DIRENT_HEADER + name_len];
    Some((ino, rec_len, name, off))
}

fn dirent_write(buf: &mut [u8], off: usize, rec_len: usize, ino: u32, name: &[u8], ftype: u8) -> bool {
    if off + rec_len > buf.len() || rec_len < rec_len_for(name.len()) {
        return false;
    }
    buf[off..off + rec_len].fill(0);
    buf[off..off + 4].copy_from_slice(&ino.to_le_bytes());
    buf[off + 4..off + 6].copy_from_slice(&(rec_len as u16).to_le_bytes());
    buf[off + 6] = name.len() as u8;
    buf[off + 7] = ftype;
    buf[off + DIRENT_HEADER..off + DIRENT_HEADER + name.len()].copy_from_slice(name);
    true
}

fn dir_iter_block<F: FnMut(u32, usize, &[u8], usize) -> bool>(
    buf: &[u8],
    mut f: F,
) -> bool {
    let mut off = 0usize;
    while off < buf.len() {
        let Some((ino, rec_len, name, _)) = dirent_parse(buf, off) else {
            return false;
        };
        if !f(ino, rec_len, name, off) {
            return true;
        }
        if rec_len == 0 {
            return false;
        }
        off += rec_len;
    }
    true
}

pub fn dir_lookup(sb: &Superblock, dir_ino: u32, name: &str) -> Option<u32> {
    let node = iget(sb, dir_ino)?;
    if node.itype != TYPE_DIR {
        return None;
    }
    let nblocks = node.n_data_blocks();
    let mut buf = [0u8; BLOCK_SIZE];
    let mut bi = 0;
    while bi < nblocks {
        file_read_block(sb, dir_ino, bi, &mut buf)?;
        let mut found = None;
        let ok = dir_iter_block(&buf, |ino, _, ename, _| {
            if ino != 0 && ename == name.as_bytes() {
                found = Some(ino);
                return false;
            }
            true
        });
        if !ok && found.is_none() {
            return None;
        }
        if let Some(ino) = found {
            return Some(ino);
        }
        bi += 1;
    }
    None
}

pub fn dir_readdir(sb: &Superblock, dir_ino: u32) -> Option<alloc::vec::Vec<Dirent>> {
    let node = iget(sb, dir_ino)?;
    if node.itype != TYPE_DIR {
        return None;
    }
    let mut out = alloc::vec::Vec::new();
    let nblocks = node.n_data_blocks();
    let mut buf = [0u8; BLOCK_SIZE];
    let mut bi = 0;
    while bi < nblocks {
        file_read_block(sb, dir_ino, bi, &mut buf)?;
        let ok = dir_iter_block(&buf, |ino, _, ename, _| {
            if ino != 0 && ename != b"." && ename != b".." {
                if let Ok(n) = core::str::from_utf8(ename) {
                    out.push(Dirent {
                        ino,
                        name: alloc::string::String::from(n),
                    });
                }
            }
            true
        });
        if !ok {
            return None;
        }
        bi += 1;
    }
    Some(out)
}

fn dir_init_block(sb: &Superblock, dir_ino: u32, parent_ino: u32) -> Option<u32> {
    let blk = alloc_data_block(sb)? as u32;
    let mut buf = [0u8; BLOCK_SIZE];
    let first_len = rec_len_for(1);
    if !dirent_write(&mut buf, 0, first_len, dir_ino, b".", DIRENT_TYPE_DIR) {
        free_data_block(sb, blk as u64);
        return None;
    }
    if !dirent_write(&mut buf, first_len, BLOCK_SIZE - first_len, parent_ino, b"..", DIRENT_TYPE_DIR) {
        free_data_block(sb, blk as u64);
        return None;
    }
    if !fs_write_block(blk as u64, &buf) {
        free_data_block(sb, blk as u64);
        return None;
    }
    Some(blk)
}

pub fn dir_add(sb: &Superblock, dir_ino: u32, name: &str, child_ino: u32) -> bool {
    if child_ino == 0 || dir_ino == 0 {
        return false;
    }
    let nb = name.as_bytes();
    if nb.is_empty() || nb.len() > DIRENT_NAME_MAX || nb.contains(&b'/') || nb.contains(&0) {
        return false;
    }
    let need = rec_len_for(nb.len());
    let mut node = match iget(sb, dir_ino) {
        Some(n) if n.itype == TYPE_DIR => n,
        _ => return false,
    };
    let ftype = match iget(sb, child_ino) {
        Some(c) => dir_type_of(c.itype),
        None => return false,
    };
    let nblocks = node.n_data_blocks();
    let mut buf = [0u8; BLOCK_SIZE];
    let mut bi = 0;
    while bi < nblocks {
        if file_read_block(sb, dir_ino, bi, &mut buf).is_none() {
            return false;
        }
        let mut off = 0usize;
        let mut changed = false;
        while off < BLOCK_SIZE {
            let Some((ino, rec_len, ename, _)) = dirent_parse(&buf, off) else {
                break;
            };
            if ino == 0 && rec_len >= need {
                if dirent_write(&mut buf, off, rec_len, child_ino, nb, ftype) {
                    changed = true;
                }
                break;
            }
            if ino != 0 {
                let elen = ename.len();
                let actual = rec_len_for(elen);
                if rec_len >= actual + need {
                    let old_type = buf[off + 7];
                    let mut copy = [0u8; DIRENT_NAME_MAX];
                    copy[..elen].copy_from_slice(ename);
                    if dirent_write(&mut buf, off, actual, ino, &copy[..elen], old_type) {
                        if dirent_write(&mut buf, off + actual, rec_len - actual,
                                        child_ino, nb, ftype) {
                            changed = true;
                        }
                    }
                    break;
                }
            }
            off += rec_len;
        }
        if changed {
            if file_write_block(sb, &mut node, bi, &buf).is_none() {
                return false;
            }
            let now = crate::rtc::now_unix() as u32;
            node.mtime = now;
            node.ctime = now;
            return iput(sb, dir_ino, &node);
        }
        bi += 1;
    }
    // Новый блок каталога.
    let mut buf2 = [0u8; BLOCK_SIZE];
    if !dirent_write(&mut buf2, 0, BLOCK_SIZE, child_ino, nb, ftype) {
        return false;
    }
    let new_bi = nblocks;
    if file_write_block(sb, &mut node, new_bi, &buf2).is_none() {
        return false;
    }
    let end = (new_bi as u64 + 1) * BLOCK_SIZE as u64;
    if end > node.size {
        node.size = end;
    }
    let now = crate::rtc::now_unix() as u32;
    node.mtime = now;
    node.ctime = now;
    iput(sb, dir_ino, &node)
}

pub fn dir_remove(sb: &Superblock, dir_ino: u32, name: &str) -> bool {
    let mut node = match iget(sb, dir_ino) {
        Some(n) if n.itype == TYPE_DIR => n,
        _ => return false,
    };
    let nb = name.as_bytes();
    let nblocks = node.n_data_blocks();
    let mut buf = [0u8; BLOCK_SIZE];
    let mut bi = 0;
    while bi < nblocks {
        if file_read_block(sb, dir_ino, bi, &mut buf).is_none() {
            return false;
        }
        let mut off = 0usize;
        let mut prev_off: Option<usize> = None;
        let mut found = None;
        while off < BLOCK_SIZE {
            let Some((ino, rec_len, ename, _)) = dirent_parse(&buf, off) else {
                return false;
            };
            if ino != 0 && ename == nb {
                found = Some((off, rec_len));
                break;
            }
            prev_off = Some(off);
            off += rec_len;
        }
        if let Some((off, rec_len)) = found {
            if let Some(prev) = prev_off {
                let prev_rec = dirent_parse(&buf, prev).map(|x| x.1).unwrap_or(0);
                let combined = prev_rec + rec_len;
                if combined <= BLOCK_SIZE {
                    buf[prev + 4..prev + 6].copy_from_slice(&(combined as u16).to_le_bytes());
                    buf[off..off + rec_len].fill(0);
                } else {
                    buf[off..off + 4].fill(0);
                }
            } else {
                buf[off..off + 4].fill(0);
            }
            if file_write_block(sb, &mut node, bi, &buf).is_none() {
                return false;
            }
            let now = crate::rtc::now_unix() as u32;
            node.mtime = now;
            node.ctime = now;
            return iput(sb, dir_ino, &node);
        }
        bi += 1;
    }
    false
}

fn dir_set_parent(sb: &Superblock, dir_ino: u32, new_parent: u32) -> bool {
    let mut node = match iget(sb, dir_ino) {
        Some(n) if n.itype == TYPE_DIR => n,
        _ => return false,
    };
    let mut buf = [0u8; BLOCK_SIZE];
    if file_read_block(sb, dir_ino, 0, &mut buf).is_none() {
        return false;
    }
    let mut off = 0usize;
    let mut changed = false;
    while off < BLOCK_SIZE {
        let Some((ino, rec_len, ename, _)) = dirent_parse(&buf, off) else {
            break;
        };
        if ino != 0 && ename == b".." {
            let ftype = buf[off + 7];
            changed = dirent_write(&mut buf, off, rec_len, new_parent, b"..", ftype);
            break;
        }
        off += rec_len;
    }
    if !changed {
        return false;
    }
    if file_write_block(sb, &mut node, 0, &buf).is_none() {
        return false;
    }
    let now = crate::rtc::now_unix() as u32;
    node.mtime = now;
    node.ctime = now;
    iput(sb, dir_ino, &node)
}

pub fn dir_move(
    sb: &Superblock,
    src_parent: u32,
    src_name: &str,
    dst_parent: u32,
    dst_name: &str,
    child_ino: u32,
) -> bool {
    let child = match iget(sb, child_ino) {
        Some(n) => n,
        None => return false,
    };
    if !dir_remove(sb, src_parent, src_name) {
        return false;
    }
    if !dir_add(sb, dst_parent, dst_name, child_ino) {
        let _ = dir_add(sb, src_parent, src_name, child_ino);
        return false;
    }
    if child.itype == TYPE_DIR {
        if !dir_set_parent(sb, child_ino, dst_parent) {
            return false;
        }
        if src_parent != dst_parent {
            if let Some(mut sp) = iget(sb, src_parent) {
                sp.links = sp.links.saturating_sub(1);
                let now = crate::rtc::now_unix() as u32;
                sp.mtime = now;
                sp.ctime = now;
                let _ = iput(sb, src_parent, &sp);
            }
            if let Some(mut dp) = iget(sb, dst_parent) {
                dp.links = dp.links.saturating_add(1);
                let now = crate::rtc::now_unix() as u32;
                dp.mtime = now;
                dp.ctime = now;
                let _ = iput(sb, dst_parent, &dp);
            }
        }
    }
    true
}

// ─── Форматирование, монтирование, fsck ───────────────────────────────────
static MOUNT_SB: crate::sync::TaskCell<Option<&'static Superblock>> = crate::sync::TaskCell::new(None);

pub fn mounted_sb() -> Option<&'static Superblock> {
    crate::sync::vfs_locked(|g| *MOUNT_SB.get(g))
}

fn set_mount_sb(sb: Option<Superblock>) {
    // shortcut: каждый remount/format оставляет один Superblock в куче
    // (нужен стабильный &'static для существующих вызывающих); обновить на
    // владение под локом, когда remount станет частым.
    crate::sync::vfs_locked(|g| {
        *MOUNT_SB.get(g) = sb.map(|s| &*alloc::boxed::Box::leak(alloc::boxed::Box::new(s)));
    });
}

pub fn format_image() -> bool {
    if !crate::blockdev::present() {
        return false;
    }
    idrop_all();
    crate::bcache::drop_all();
    let total_blocks = match crate::blockdev::capacity_blocks() {
        Some(blocks) => core::cmp::min(blocks, MAX_TOTAL_BLOCKS),
        None => 2048,
    };
    let mut sb = Superblock::for_image(total_blocks as u64 * BLOCK_SIZE as u64);
    if sb.group_count == 0 {
        return false;
    }
    let now = crate::rtc::now_unix() as u32;
    sb.mkfs_time = now;

    let zeros = [0u8; BLOCK_SIZE];
    let mut ok = true;
    // GDT и метаданные каждой группы.
    let mut g = 0u32;
    while g < sb.group_count {
        let start = group_start(g);
        let actual = group_blocks(&sb, g);
        if actual < GROUP_META_BLOCKS {
            return false;
        }
        let mut bbm = [0u8; BLOCK_SIZE];
        let mut ibm = [0u8; BLOCK_SIZE];
        let mut i = 0u32;
        while i < GROUP_META_BLOCKS {
            bit_set(&mut bbm, i as usize);
            i += 1;
        }
        let mut i = actual as usize;
        while i < BLOCKS_PER_GROUP as usize {
            bit_set(&mut bbm, i);
            i += 1;
        }
        if g == 0 {
            // inode 0,1 зарезервированы, 2 — корень.
            bit_set(&mut ibm, 0);
            bit_set(&mut ibm, 1);
            bit_set(&mut ibm, 2);
        }
        ok &= fs_write_block(start as u64, &bbm);
        ok &= fs_write_block((start + 1) as u64, &ibm);
        let mut t = 0u32;
        while t < INODE_TABLE_BLOCKS {
            ok &= fs_write_block((start + 2 + t) as u64, &zeros);
            t += 1;
        }
        let desc = GroupDesc {
            block_bitmap: start,
            inode_bitmap: start + 1,
            inode_table: start + 2,
            free_blocks: actual - GROUP_META_BLOCKS,
            free_inodes: if g == 0 { INODES_PER_GROUP - 3 } else { INODES_PER_GROUP },
            used_dirs: if g == 0 { 1 } else { 0 },
            flags: 0,
        };
        ok &= write_group_desc(&sb, g, &desc);
        g += 1;
    }
    if !ok {
        return false;
    }

    // Корневой каталог: блок с "." и "..".
    let root_blk = match dir_init_block(&sb, ROOT_INODE, ROOT_INODE) {
        Some(b) => b,
        None => return false,
    };
    let mut root = DiskInode::zeroed(TYPE_DIR);
    root.perms = 0o755;
    root.uid = 0;
    root.gid = 0;
    root.links = 2;
    root.size = BLOCK_SIZE as u64;
    root.blocks = 1;
    root.direct[0] = root_blk;
    root.atime = now;
    root.ctime = now;
    root.mtime = now;
    sb.free_inodes = sb.total_inodes.saturating_sub(3);
    {
        let mut total_free = 0u32;
        let mut gg = 0u32;
        while gg < sb.group_count {
            if let Some(d) = read_group_desc(&sb, gg) {
                total_free = total_free.saturating_add(d.free_blocks);
            } else {
                return false;
            }
            gg += 1;
        }
        sb.free_blocks = total_free;
    }
    set_mount_sb(Some(sb));
    if !write_inode(&sb, ROOT_INODE, &root) {
        set_mount_sb(None);
        return false;
    }
    sync_all();

    let mut buf = [0u8; BLOCK_SIZE];
    sb.encode(&mut buf);
    if !fs_write_block(0, &buf) {
        set_mount_sb(None);
        return false;
    }
    let mut check = [0u8; BLOCK_SIZE];
    if !fs_read_block(0, &mut check) {
        return false;
    }
    match Superblock::decode(&check) {
        Some(decoded) if decoded.validate() => {}
        _ => {
            set_mount_sb(None);
            return false;
        }
    }
    crate::wal::reset();
    sync_all()
}

fn try_mount_at_current() -> bool {
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(0, &mut buf) {
        return false;
    }
    let sb = match Superblock::decode(&buf) {
        Some(sb) if sb.validate() => sb,
        _ => return false,
    };
    crate::wal::init();
    if !crate::wal::recover() {
        return false;
    }
    set_mount_sb(Some(sb));
    if !fsck_lite(&sb) || !sync_all() {
        set_mount_sb(None);
        return false;
    }
    true
}

fn try_mount_current_disk() -> bool {
    crate::blockdev::set_block_offset(0);
    idrop_all();
    crate::bcache::drop_all();
    if try_mount_at_current() {
        return true;
    }
    if let Some(base) = crate::part::vitafs_base_blocks() {
        if base != 0 {
            crate::blockdev::set_block_offset(base);
            idrop_all();
            crate::bcache::drop_all();
            if try_mount_at_current() {
                return true;
            }
            crate::blockdev::set_block_offset(0);
            idrop_all();
            crate::bcache::drop_all();
        }
    }
    false
}

pub fn try_mount() -> bool {
    if !crate::blockdev::present() {
        return false;
    }
    if try_mount_current_disk() {
        return true;
    }
    // Загрузились с USB, а внутри ноутбука есть свой SATA-диск с другой ФС:
    // по умолчанию активен AHCI, поэтому ищем VITAFS среди всех дисков.
    let original = crate::blockdev::active();
    for d in crate::blockdev::scan() {
        if d.id == original {
            continue;
        }
        if crate::blockdev::select(d.id) && try_mount_current_disk() {
            return true;
        }
    }
    let _ = crate::blockdev::select(original);
    false
}

pub fn mount_or_format() -> bool {
    if try_mount() {
        return true;
    }
    if crate::part::mbr_present() {
        return false;
    }
    let mut buf = [0u8; BLOCK_SIZE];
    if crate::blockdev::read_block(0, &mut buf).is_ok() {
        if let Some(sb) = Superblock::decode(&buf) {
            if sb.validate() {
                return false;
            }
        }
    }
    format_image()
}

// ─── fsck-lite: проверка/починка битмапов и счётчиков ─────────────────────
fn fsck_mark_block(used: &mut [u8], sb: &Superblock, bno: u32) -> bool {
    if !data_block_ok(sb, bno) {
        return false;
    }
    let bit = bno as usize;
    if bit < used.len() * 8 {
        bit_set(used, bit);
        true
    } else {
        false
    }
}

fn fsck_mark_indirect(
    used: &mut [u8],
    sb: &Superblock,
    blk: u32,
    level: u8,
    bad: &mut u32,
) {
    if blk == 0 {
        return;
    }
    if !fsck_mark_block(used, sb, blk) {
        *bad = bad.saturating_add(1);
        return;
    }
    let mut buf = [0u8; BLOCK_SIZE];
    if !fs_read_block(blk as u64, &mut buf) {
        *bad = bad.saturating_add(1);
        return;
    }
    let mut i = 0;
    while i < PTRS_PER_BLOCK {
        let o = i * 4;
        let p = u32::from_le_bytes(buf[o..o + 4].try_into().unwrap_or([0; 4]));
        if p != 0 {
            if level <= 1 {
                if !fsck_mark_block(used, sb, p) {
                    *bad = bad.saturating_add(1);
                }
            } else {
                fsck_mark_indirect(used, sb, p, level - 1, bad);
            }
        }
        i += 1;
    }
}

pub fn fsck_lite(sb: &Superblock) -> bool {
    let total_blocks = sb.total_blocks as usize;
    let total_inodes = sb.total_inodes as usize;
    let mut used_blocks = vec![0u8; (total_blocks + 7) / 8];
    let mut used_inodes = vec![0u8; (total_inodes + 7) / 8];
    // 0/1 зарезервированы, 2 — корень.
    let mut r = 0usize;
    while r <= ROOT_INODE as usize && r < total_inodes {
        bit_set(&mut used_inodes, r);
        r += 1;
    }
    let mut bad_ptrs = 0u32;
    let mut g = 0u32;
    while g < sb.group_count {
        let Some(desc) = read_group_desc(sb, g) else {
            return false;
        };
        let gstart = group_start(g);
        let actual = group_blocks(sb, g);
        if actual < GROUP_META_BLOCKS {
            return false;
        }
        // Метаданные группы и несуществующие хвостовые блоки заняты.
        let mut i = 0u32;
        while i < GROUP_META_BLOCKS {
            let b = gstart + i;
            if (b as usize) < used_blocks.len() * 8 {
                bit_set(&mut used_blocks, b as usize);
            }
            i += 1;
        }
        let mut i = actual;
        while i < BLOCKS_PER_GROUP {
            let b = gstart + i;
            if (b as usize) < used_blocks.len() * 8 {
                bit_set(&mut used_blocks, b as usize);
            }
            i += 1;
        }
        // Сканируем inode-таблицу группы.
        let mut t = 0u32;
        while t < INODE_TABLE_BLOCKS {
            let mut blk = [0u8; BLOCK_SIZE];
            if !fs_read_block((desc.inode_table + t) as u64, &mut blk) {
                return false;
            }
            let mut s = 0usize;
            while s < INODES_PER_BLOCK as usize {
                let o = s * INODE_SIZE;
                let mut raw = [0u8; INODE_SIZE];
                raw.copy_from_slice(&blk[o..o + INODE_SIZE]);
                let local = t * INODES_PER_BLOCK + s as u32;
                let ino = g * INODES_PER_GROUP + local;
                if let Some(node) = DiskInode::decode(&raw) {
                    if node.itype != TYPE_FREE && ino < sb.total_inodes {
                        bit_set(&mut used_inodes, ino as usize);
                        if !(node.itype == TYPE_SYMLINK
                            && node.size <= SYMLINK_MAX as u64)
                        {
                            let mut d = 0usize;
                            while d < DIRECT_BLOCKS {
                                let p = node.direct[d];
                                if p != 0 && !fsck_mark_block(&mut used_blocks, sb, p) {
                                    bad_ptrs = bad_ptrs.saturating_add(1);
                                }
                                d += 1;
                            }
                            if node.indirect1 != 0 {
                                fsck_mark_indirect(
                                    &mut used_blocks, sb, node.indirect1, 1, &mut bad_ptrs,
                                );
                            }
                            if node.indirect2 != 0 {
                                fsck_mark_indirect(
                                    &mut used_blocks, sb, node.indirect2, 2, &mut bad_ptrs,
                                );
                            }
                            if node.indirect3 != 0 {
                                fsck_mark_indirect(
                                    &mut used_blocks, sb, node.indirect3, 3, &mut bad_ptrs,
                                );
                            }
                        }
                    }
                }
                s += 1;
            }
            t += 1;
        }
        g += 1;
    }

    let mut need_fix = bad_ptrs > 0;
    let mut expected_free_blocks = 0u32;
    let mut expected_free_inodes = 0u32;
    let mut group_dirty: alloc::vec::Vec<bool> = alloc::vec![false; sb.group_count as usize];
    let mut g = 0u32;
    while g < sb.group_count {
        let Some(desc) = read_group_desc(sb, g) else {
            return false;
        };
        let gstart = group_start(g);
        let actual = group_blocks(sb, g);
        let mut bbm = [0u8; BLOCK_SIZE];
        let mut ibm = [0u8; BLOCK_SIZE];
        if !fs_read_block(desc.block_bitmap as u64, &mut bbm)
            || !fs_read_block(desc.inode_bitmap as u64, &mut ibm)
        {
            return false;
        }
        let mut block_diff = 0u32;
        let mut i = 0u32;
        while i < actual {
            let want = if i < GROUP_META_BLOCKS {
                true
            } else {
                bit_get(&used_blocks, (gstart + i) as usize)
            };
            if bit_get(&bbm, i as usize) != want {
                block_diff = block_diff.saturating_add(1);
            }
            i += 1;
        }
        let mut i = actual;
        while i < BLOCKS_PER_GROUP {
            let want = true;
            if bit_get(&bbm, i as usize) != want {
                block_diff = block_diff.saturating_add(1);
            }
            i += 1;
        }
        let mut inode_diff = 0u32;
        let mut i = 0u32;
        while i < INODES_PER_GROUP {
            let ino = g * INODES_PER_GROUP + i;
            let want = if ino < sb.total_inodes {
                bit_get(&used_inodes, ino as usize)
            } else {
                true
            };
            if bit_get(&ibm, i as usize) != want {
                inode_diff = inode_diff.saturating_add(1);
            }
            i += 1;
        }
        let mut free_b = 0u32;
        let mut i = 0u32;
        while i < actual {
            let used = if i < GROUP_META_BLOCKS {
                true
            } else {
                bit_get(&used_blocks, (gstart + i) as usize)
            };
            if !used {
                free_b = free_b.saturating_add(1);
            }
            i += 1;
        }
        let mut free_i = 0u32;
        let mut used_dirs = 0u32;
        let mut i = 0u32;
        while i < INODES_PER_GROUP {
            let ino = g * INODES_PER_GROUP + i;
            let mut used = false;
            if ino < sb.total_inodes {
                used = bit_get(&used_inodes, ino as usize);
            }
            if !used {
                free_i = free_i.saturating_add(1);
            } else if ino >= 2 {
                // посчитаем каталоги отдельно ниже
                let _ = i;
            }
            i += 1;
        }
        // used_dirs и тип для free_inodes: читаем inode-таблицу группы ещё раз
        // (только для подсчёта каталогов; таблица маленькая).
        let mut t = 0u32;
        while t < INODE_TABLE_BLOCKS {
            let mut blk = [0u8; BLOCK_SIZE];
            if !fs_read_block((desc.inode_table + t) as u64, &mut blk) {
                return false;
            }
            let mut s = 0usize;
            while s < INODES_PER_BLOCK as usize {
                let o = s * INODE_SIZE;
                let mut raw = [0u8; INODE_SIZE];
                raw.copy_from_slice(&blk[o..o + INODE_SIZE]);
                if let Some(node) = DiskInode::decode(&raw) {
                    if node.itype == TYPE_DIR {
                        used_dirs = used_dirs.saturating_add(1);
                    }
                }
                s += 1;
            }
            t += 1;
        }
        if block_diff > 0 || inode_diff > 0 {
            need_fix = true;
            group_dirty[g as usize] = true;
        }
        if desc.free_blocks != free_b
            || desc.free_inodes != free_i
            || desc.used_dirs != used_dirs
        {
            need_fix = true;
            group_dirty[g as usize] = true;
        }
        expected_free_blocks = expected_free_blocks.saturating_add(free_b);
        expected_free_inodes = expected_free_inodes.saturating_add(free_i);
        g += 1;
    }
    if sb.free_blocks != expected_free_blocks || sb.free_inodes != expected_free_inodes {
        need_fix = true;
    }
    if !need_fix {
        return true;
    }

    crate::wal::begin();
    let mut ok = true;
    let mut g = 0u32;
    while g < sb.group_count {
        let Some(desc) = read_group_desc(sb, g) else {
            ok = false;
            break;
        };
        let gstart = group_start(g);
        let actual = group_blocks(sb, g);
        let mut bbm = [0u8; BLOCK_SIZE];
        let mut ibm = [0u8; BLOCK_SIZE];
        let mut i = 0u32;
        while i < actual {
            let want = if i < GROUP_META_BLOCKS {
                true
            } else {
                bit_get(&used_blocks, (gstart + i) as usize)
            };
            if want {
                bit_set(&mut bbm, i as usize);
            } else {
                bit_clear(&mut bbm, i as usize);
            }
            i += 1;
        }
        while i < BLOCKS_PER_GROUP {
            bit_set(&mut bbm, i as usize);
            i += 1;
        }
        let mut i = 0u32;
        while i < INODES_PER_GROUP {
            let ino = g * INODES_PER_GROUP + i;
            let want = if ino < sb.total_inodes {
                bit_get(&used_inodes, ino as usize)
            } else {
                true
            };
            if want {
                bit_set(&mut ibm, i as usize);
            } else {
                bit_clear(&mut ibm, i as usize);
            }
            i += 1;
        }
        let mut free_b = 0u32;
        let mut i = 0u32;
        while i < actual {
            if !bit_get(&bbm, i as usize) {
                free_b = free_b.saturating_add(1);
            }
            i += 1;
        }
        let mut free_i = 0u32;
        let mut i = 0u32;
        while i < INODES_PER_GROUP {
            if !bit_get(&ibm, i as usize) {
                free_i = free_i.saturating_add(1);
            }
            i += 1;
        }
        let mut used_dirs = 0u32;
        let mut t = 0u32;
        while t < INODE_TABLE_BLOCKS {
            let mut blk = [0u8; BLOCK_SIZE];
            if !fs_read_block((desc.inode_table + t) as u64, &mut blk) {
                ok = false;
                break;
            }
            let mut s = 0usize;
            while s < INODES_PER_BLOCK as usize {
                let o = s * INODE_SIZE;
                let mut raw = [0u8; INODE_SIZE];
                raw.copy_from_slice(&blk[o..o + INODE_SIZE]);
                if let Some(node) = DiskInode::decode(&raw) {
                    if node.itype == TYPE_DIR {
                        used_dirs = used_dirs.saturating_add(1);
                    }
                }
                s += 1;
            }
            t += 1;
        }
        if ok {
            ok &= fs_write_block(desc.block_bitmap as u64, &bbm);
            ok &= fs_write_block(desc.inode_bitmap as u64, &ibm);
            let nd = GroupDesc {
                block_bitmap: desc.block_bitmap,
                inode_bitmap: desc.inode_bitmap,
                inode_table: desc.inode_table,
                free_blocks: free_b,
                free_inodes: free_i,
                used_dirs,
                flags: desc.flags,
            };
            ok &= write_group_desc(sb, g, &nd);
        }
        g += 1;
    }
    if ok {
        let mut fixed = *sb;
        fixed.free_blocks = expected_free_blocks;
        fixed.free_inodes = expected_free_inodes;
        let mut sbuf = [0u8; BLOCK_SIZE];
        fixed.encode(&mut sbuf);
        ok &= fs_write_block(0, &sbuf);
        if ok && crate::wal::commit() {
            set_mount_sb(Some(fixed));
            crate::vga::serial_write_atomic("[fsck] fixed bitmaps/counters\n");
            return true;
        }
    }
    crate::wal::abort();
    false
}

// ─── Создание и удаление узлов ─────────────────────────────────────────────
pub fn create_node(sb: &Superblock, parent_dir: u32, name: &str, itype: u16) -> Option<u32> {
    create_node_as(sb, parent_dir, name, itype, crate::user::current_uid())
}

pub fn create_node_as(
    sb: &Superblock,
    parent_dir: u32,
    name: &str,
    itype: u16,
    uid: u16,
) -> Option<u32> {
    if dir_lookup(sb, parent_dir, name).is_some() {
        return None;
    }
    let ino = alloc_inode(sb)?;
    let now = crate::rtc::now_unix() as u32;
    let mut node = DiskInode::zeroed(itype);
    node.perms = if itype == TYPE_DIR { 0o755 } else { 0o644 };
    node.uid = uid as u32;
    node.gid = 0;
    node.links = if itype == TYPE_DIR { 2 } else { 1 };
    node.atime = now;
    node.ctime = now;
    node.mtime = now;
    if itype == TYPE_DIR {
        let Some(blk) = dir_init_block(sb, ino, parent_dir) else {
            free_inode(sb, ino);
            return None;
        };
        node.direct[0] = blk;
        node.size = BLOCK_SIZE as u64;
        node.blocks = 1;
    }
    if !iput(sb, ino, &node) {
        free_inode(sb, ino);
        return None;
    }
    if !dir_add(sb, parent_dir, name, ino) {
        let mut dead = DiskInode::zeroed(TYPE_FREE);
        let _ = free_inode_blocks(sb, &mut node);
        let _ = iput(sb, ino, &dead);
        free_inode(sb, ino);
        return None;
    }
    if itype == TYPE_DIR {
        if let Some(mut parent) = iget(sb, parent_dir) {
            parent.links = parent.links.saturating_add(1);
            parent.mtime = now;
            parent.ctime = now;
            let _ = iput(sb, parent_dir, &parent);
        }
        let g = ino / INODES_PER_GROUP;
        if let Some(mut desc) = read_group_desc(sb, g) {
            desc.used_dirs = desc.used_dirs.saturating_add(1);
            let _ = write_group_desc(sb, g, &desc);
        }
    }
    Some(ino)
}

pub fn destroy_node(
    sb: &Superblock,
    parent_dir: u32,
    name: &str,
    expect_type: u16,
) -> bool {
    let child = match dir_lookup(sb, parent_dir, name) {
        Some(c) => c,
        None => return false,
    };
    let mut node = match iget(sb, child) {
        Some(n) => n,
        None => return false,
    };
    if node.itype != expect_type {
        return false;
    }
    if expect_type == TYPE_DIR {
        match dir_readdir(sb, child) {
            Some(list) if list.is_empty() => {}
            _ => return false,
        }
    }
    if !dir_remove(sb, parent_dir, name) {
        return false;
    }
    if expect_type == TYPE_DIR {
        let now = crate::rtc::now_unix() as u32;
        if let Some(mut parent) = iget(sb, parent_dir) {
            parent.links = parent.links.saturating_sub(1);
            parent.mtime = now;
            parent.ctime = now;
            let _ = iput(sb, parent_dir, &parent);
        }
        let g = child / INODES_PER_GROUP;
        if let Some(mut desc) = read_group_desc(sb, g) {
            desc.used_dirs = desc.used_dirs.saturating_sub(1);
            let _ = write_group_desc(sb, g, &desc);
        }
    } else if node.links > 1 {
        node.links -= 1;
        node.ctime = crate::rtc::now_unix() as u32;
        return iput(sb, child, &node);
    }
    if !free_inode_blocks(sb, &mut node) {
        return false;
    }
    let zeroed = DiskInode::zeroed(TYPE_FREE);
    if !iput(sb, child, &zeroed) {
        return false;
    }
    free_inode(sb, child)
}

pub fn selftest() -> bool {
    let mut buf = [0u8; BLOCK_SIZE];
    let sb = Superblock::for_image(8 * 1024 * 1024);
    if sb.total_blocks != 2048 || sb.group_count != 1 || sb.total_inodes != INODES_PER_GROUP {
        return false;
    }
    sb.encode(&mut buf);
    match Superblock::decode(&buf) {
        Some(back) if back == sb => {}
        _ => return false,
    }
    buf[0] = b'X';
    if Superblock::decode(&buf).is_some() {
        return false;
    }
    let mut bad = sb;
    bad.group_count = 0;
    if bad.validate() {
        return false;
    }
    // inode encode/decode + checksum
    let mut inode = DiskInode::zeroed(TYPE_FILE);
    inode.size = 12345;
    inode.uid = 1000;
    inode.direct[0] = 200;
    let mut raw = [0u8; INODE_SIZE];
    inode.encode(&mut raw);
    match DiskInode::decode(&raw) {
        Some(back) if back == inode => {}
        _ => return false,
    }
    raw[20] ^= 0x55;
    if DiskInode::decode(&raw).is_some() {
        return false;
    }
    true
}
