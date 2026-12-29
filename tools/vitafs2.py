#!/usr/bin/env python3
"""VITAFS2 image tooling shared by mkfs.py, vfs_add.py and dumpfs.py.

Layout mirrors src/vitafs.rs / docs/fs.md.  All integers are little-endian.
"""
import os
import struct
import time
import zlib

BLOCK = 4096
MAGIC = b"VITAFS2\x00"
VERSION = 2

JOURNAL_START = 1
JOURNAL_BLOCKS = 64
WAL_MAGIC = b"VITAWL1\x00"
WAL_JSUPER_A = 1
WAL_JSUPER_B = 2
WAL_SLOT_START = 3
WAL_SLOTS = 62
WAL_DESC_OFF = 24
WAL_DESC_END = WAL_DESC_OFF + WAL_SLOTS * 8
GDT_START = 65
GDT_BLOCKS = 8
GROUP0_START = GDT_START + GDT_BLOCKS  # 73

BLOCKS_PER_GROUP = 8192
INODES_PER_GROUP = 512
INODE_SIZE = 256
INODES_PER_BLOCK = BLOCK // INODE_SIZE  # 16
INODE_TABLE_BLOCKS = INODES_PER_GROUP // INODES_PER_BLOCK  # 32
GROUP_BLOCK_BITMAP = 0
GROUP_INODE_BITMAP = 1
GROUP_INODE_TABLE = 2
GROUP_META_BLOCKS = GROUP_INODE_TABLE + INODE_TABLE_BLOCKS  # 34

MAX_GROUPS = GDT_BLOCKS * (BLOCK // 64)
ROOT_INODE = 2

TYPE_FREE = 0
TYPE_FILE = 1
TYPE_DIR = 2
TYPE_SYMLINK = 3
TYPE_CHARDEV = 4
TYPE_BLKDEV = 5

MODE_REG = 0o100000
MODE_DIR = 0o040000
MODE_SYMLINK = 0o120000
MODE_CHARDEV = 0o020000
MODE_BLKDEV = 0o060000

DIRECT_BLOCKS = 12
PTRS_PER_BLOCK = BLOCK // 4
SYMLINK_MAX = 60
DIRENT_NAME_MAX = 255

DIRENT_TYPE_REG = 1
DIRENT_TYPE_DIR = 2
DIRENT_TYPE_CHR = 3
DIRENT_TYPE_BLK = 4
DIRENT_TYPE_SYM = 7


def crc32(data):
    return zlib.crc32(bytes(data)) & 0xFFFFFFFF


def itype_to_mode(itype):
    return {
        TYPE_FILE: MODE_REG,
        TYPE_DIR: MODE_DIR,
        TYPE_SYMLINK: MODE_SYMLINK,
        TYPE_CHARDEV: MODE_CHARDEV,
        TYPE_BLKDEV: MODE_BLKDEV,
    }.get(itype, 0)


def mode_to_itype(mode):
    return {
        MODE_REG: TYPE_FILE,
        MODE_DIR: TYPE_DIR,
        MODE_SYMLINK: TYPE_SYMLINK,
        MODE_CHARDEV: TYPE_CHARDEV,
        MODE_BLKDEV: TYPE_BLKDEV,
    }.get(mode & 0o170000, TYPE_FREE)


def dir_type_of(itype):
    return {
        TYPE_DIR: DIRENT_TYPE_DIR,
        TYPE_CHARDEV: DIRENT_TYPE_CHR,
        TYPE_BLKDEV: DIRENT_TYPE_BLK,
        TYPE_SYMLINK: DIRENT_TYPE_SYM,
    }.get(itype, DIRENT_TYPE_REG)


def _wal_checksum(raw):
    total = 0
    for off in range(0, WAL_DESC_END, 4):
        if off == 20:
            continue
        total = (total + struct.unpack_from("<I", raw, off)[0]) & 0xFFFFFFFF
    return total


def decode_jsuper(raw):
    if bytes(raw[:8]) != WAL_MAGIC:
        return None
    if struct.unpack_from("<I", raw, 16)[0] != WAL_SLOTS:
        return None
    if struct.unpack_from("<I", raw, 20)[0] != _wal_checksum(raw):
        return None
    next_seq, applied_seq = struct.unpack_from("<II", raw, 8)
    descs = [struct.unpack_from("<II", raw, WAL_DESC_OFF + i * 8)
             for i in range(WAL_SLOTS)]
    return next_seq, applied_seq, descs


def encode_jsuper(next_seq, applied_seq, descs):
    out = bytearray(BLOCK)
    out[0:8] = WAL_MAGIC
    struct.pack_into("<IIII", out, 8, next_seq & 0xFFFFFFFF,
                     applied_seq & 0xFFFFFFFF, WAL_SLOTS, 0)
    for i, bno, seq in descs:
        if i < WAL_SLOTS:
            struct.pack_into("<II", out, WAL_DESC_OFF + i * 8,
                             bno & 0xFFFFFFFF, seq & 0xFFFFFFFF)
    struct.pack_into("<I", out, 20, _wal_checksum(out))
    return out


def groups_for_blocks(total_blocks):
    if total_blocks <= GROUP0_START:
        return 0
    return min(MAX_GROUPS, (total_blocks - GROUP0_START + BLOCKS_PER_GROUP - 1) // BLOCKS_PER_GROUP)


def group_start(g):
    return GROUP0_START + g * BLOCKS_PER_GROUP


def group_blocks(total_blocks, g):
    start = group_start(g)
    if start >= total_blocks:
        return 0
    return min(BLOCKS_PER_GROUP, total_blocks - start)


def rec_len_for(name_len):
    return (8 + name_len + 3) & ~3


def encode_superblock(sb):
    out = bytearray(BLOCK)
    out[0:8] = MAGIC
    fields = {
        8: sb["version"],
        12: sb["block_size"],
        16: sb["total_blocks"],
        20: sb["total_inodes"],
        24: sb["free_blocks"],
        28: sb["free_inodes"],
        32: sb["journal_start"],
        36: sb["journal_blocks"],
        40: sb["gdt_start"],
        44: sb["gdt_blocks"],
        48: sb["blocks_per_group"],
        52: sb["inodes_per_group"],
        56: sb["inode_size"],
        60: sb["inode_table_blocks"],
        64: sb["group_count"],
        68: sb["root_inode"],
        72: sb["flags"],
        76: sb["mkfs_time"],
    }
    for off, val in fields.items():
        struct.pack_into("<I", out, off, val & 0xFFFFFFFF)
    struct.pack_into("<I", out, 96, 0)
    c = crc32(out[:128])
    struct.pack_into("<I", out, 96, c)
    return out


def decode_superblock(raw):
    if bytes(raw[:8]) != MAGIC:
        return None
    stored = struct.unpack_from("<I", raw, 96)[0]
    check = bytearray(raw[:128])
    struct.pack_into("<I", check, 96, 0)
    if crc32(check) != stored:
        return None
    keys = {
        "version": 8, "block_size": 12, "total_blocks": 16,
        "total_inodes": 20, "free_blocks": 24, "free_inodes": 28,
        "journal_start": 32, "journal_blocks": 36, "gdt_start": 40,
        "gdt_blocks": 44, "blocks_per_group": 48,
        "inodes_per_group": 52, "inode_size": 56,
        "inode_table_blocks": 60, "group_count": 64,
        "root_inode": 68, "flags": 72, "mkfs_time": 76,
    }
    sb = {k: struct.unpack_from("<I", raw, o)[0] for k, o in keys.items()}
    if sb["version"] != VERSION or sb["block_size"] != BLOCK:
        return None
    if sb["group_count"] != groups_for_blocks(sb["total_blocks"]):
        return None
    if sb["total_inodes"] != sb["group_count"] * INODES_PER_GROUP:
        return None
    return sb


def encode_group_desc(gd):
    raw = bytearray(64)
    struct.pack_into("<7I", raw, 0,
                     gd["block_bitmap"], gd["inode_bitmap"], gd["inode_table"],
                     gd["free_blocks"], gd["free_inodes"], gd["used_dirs"],
                     gd["flags"])
    c = crc32(raw)
    struct.pack_into("<I", raw, 28, c)
    return raw


def decode_group_desc(raw, off):
    raw = bytes(raw[off:off + 64])
    if len(raw) != 64:
        return None
    stored = struct.unpack_from("<I", raw, 28)[0]
    check = bytearray(raw)
    struct.pack_into("<I", check, 28, 0)
    if crc32(check) != stored:
        return None
    vals = struct.unpack_from("<7I", raw, 0)
    return {
        "block_bitmap": vals[0], "inode_bitmap": vals[1],
        "inode_table": vals[2], "free_blocks": vals[3],
        "free_inodes": vals[4], "used_dirs": vals[5], "flags": vals[6],
    }


def empty_inode(itype, perms=None, uid=0, gid=0, links=None, now=None):
    if now is None:
        now = int(time.time()) & 0xFFFFFFFF
    if perms is None:
        perms = 0o755 if itype == TYPE_DIR else 0o644
    if links is None:
        links = 2 if itype == TYPE_DIR else 1
    return {
        "itype": itype, "perms": perms, "size": 0, "links": links,
        "atime": now, "ctime": now, "mtime": now, "dtime": 0,
        "uid": uid, "gid": gid, "device_id": 0, "blocks": 0,
        "flags": 0, "generation": 0,
        "direct": [0] * DIRECT_BLOCKS, "indirect1": 0,
        "indirect2": 0, "indirect3": 0,
        "target": b"",
    }


def encode_inode(node):
    raw = bytearray(INODE_SIZE)
    if node["itype"] == TYPE_FREE:
        return raw
    struct.pack_into("<HHIQIIIIIII", raw, 0,
                     itype_to_mode(node["itype"]) | (node["perms"] & 0o7777),
                     min(node["links"], 0xFFFF), node["flags"],
                     node["size"], node["atime"], node["ctime"],
                     node["mtime"], node["dtime"], node["uid"], node["gid"],
                     node["device_id"])
    struct.pack_into("<I", raw, 44, node["blocks"])
    if node["itype"] == TYPE_SYMLINK and node["size"] <= SYMLINK_MAX:
        t = bytes(node["target"])[:node["size"]]
        raw[48:48 + len(t)] = t
    else:
        for i, b in enumerate(node["direct"][:DIRECT_BLOCKS]):
            struct.pack_into("<I", raw, 48 + i * 4, b)
        struct.pack_into("<III", raw, 48 + DIRECT_BLOCKS * 4,
                         node["indirect1"], node["indirect2"], node["indirect3"])
    struct.pack_into("<I", raw, 108, node["generation"])
    struct.pack_into("<I", raw, 112, 0)
    c = crc32(raw)
    struct.pack_into("<I", raw, 112, c)
    return raw


def decode_inode(raw):
    raw = bytes(raw)
    if raw[:2] == b"\x00\x00":
        if all(b == 0 for b in raw):
            return empty_inode(TYPE_FREE)
        return None
    stored = struct.unpack_from("<I", raw, 112)[0]
    check = bytearray(raw)
    struct.pack_into("<I", check, 112, 0)
    if crc32(check) != stored:
        return None
    (mode, links, flags, size, atime, ctime, mtime, dtime, uid, gid,
     device_id) = struct.unpack_from("<HHIQIIIIIII", raw, 0)
    itype = mode_to_itype(mode)
    if itype == TYPE_FREE:
        return None
    blocks = struct.unpack_from("<I", raw, 44)[0]
    node = {
        "itype": itype, "perms": mode & 0o7777, "size": size,
        "links": links, "atime": atime, "ctime": ctime, "mtime": mtime,
        "dtime": dtime, "uid": uid, "gid": gid, "device_id": device_id,
        "blocks": blocks, "flags": flags,
        "generation": struct.unpack_from("<I", raw, 108)[0],
        "direct": [0] * DIRECT_BLOCKS, "indirect1": 0,
        "indirect2": 0, "indirect3": 0, "target": b"",
    }
    if itype == TYPE_SYMLINK and size <= SYMLINK_MAX:
        node["target"] = raw[48:48 + size]
    else:
        node["direct"] = list(struct.unpack_from("<12I", raw, 48))
        node["indirect1"], node["indirect2"], node["indirect3"] = \
            struct.unpack_from("<III", raw, 48 + 48)
    return node


def find_partition(raw):
    if bytes(raw[:8]) == MAGIC:
        return 0, len(raw)
    if bytes(raw[510:512]) == b"\x55\xaa":
        for i in range(4):
            e = raw[0x1BE + i * 16:0x1BE + (i + 1) * 16]
            ptype = e[4]
            lba = struct.unpack_from("<I", e, 8)[0]
            count = struct.unpack_from("<I", e, 12)[0]
            off = lba * 512
            if ptype == 0x83 and count and off + 8 <= len(raw) and \
                    bytes(raw[off:off + 8]) == MAGIC:
                return off, count * 512
    raise SystemExit("not a VITAFS2 image or MBR partition with VITAFS2")


class Image:
    def __init__(self, raw, base=0):
        self.raw = bytearray(raw)
        self.base = base
        self._wal_recover()
        sb = decode_superblock(self.read_block(0))
        if sb is None:
            raise SystemExit("invalid VITAFS2 superblock")
        self.sb = sb
        self.bbms = []
        self.ibms = []
        self._next_block = GROUP0_START + GROUP_META_BLOCKS
        self._next_inode = 3
        for g in range(sb["group_count"]):
            gd = self.read_gd(g)
            if gd is None:
                raise SystemExit(f"invalid group descriptor {g}")
            self.bbms.append(bytearray(self.read_block(gd["block_bitmap"])))
            self.ibms.append(bytearray(self.read_block(gd["inode_bitmap"])))

    @classmethod
    def open(cls, path):
        with open(path, "rb") as f:
            raw = f.read()
        base, _ = find_partition(raw)
        return cls(raw, base)

    @classmethod
    def new(cls, total_blocks, now=None):
        if now is None:
            now = int(time.time()) & 0xFFFFFFFF
        group_count = groups_for_blocks(total_blocks)
        if group_count <= 0:
            raise SystemExit("image is too small for VITAFS2")
        raw = bytearray(total_blocks * BLOCK)
        sb = {
            "version": VERSION, "block_size": BLOCK,
            "total_blocks": total_blocks,
            "total_inodes": group_count * INODES_PER_GROUP,
            "free_blocks": 0, "free_inodes": 0,
            "journal_start": JOURNAL_START, "journal_blocks": JOURNAL_BLOCKS,
            "gdt_start": GDT_START, "gdt_blocks": GDT_BLOCKS,
            "blocks_per_group": BLOCKS_PER_GROUP,
            "inodes_per_group": INODES_PER_GROUP,
            "inode_size": INODE_SIZE,
            "inode_table_blocks": INODE_TABLE_BLOCKS,
            "group_count": group_count, "root_inode": ROOT_INODE,
            "flags": 0, "mkfs_time": now,
        }
        obj = cls.__new__(cls)
        obj.raw = raw
        obj.base = 0
        obj.sb = sb
        obj.bbms = []
        obj.ibms = []
        for g in range(group_count):
            actual = group_blocks(total_blocks, g)
            if actual < GROUP_META_BLOCKS:
                raise SystemExit("last block group is too small")
            bbm = bytearray(BLOCK)
            ibm = bytearray(BLOCK)
            for bit in range(GROUP_META_BLOCKS):
                bbm[bit // 8] |= 1 << (bit % 8)
            for bit in range(actual, BLOCKS_PER_GROUP):
                bbm[bit // 8] |= 1 << (bit % 8)
            if g == 0:
                for bit in (0, 1, ROOT_INODE):
                    ibm[bit // 8] |= 1 << (bit % 8)
            obj.bbms.append(bbm)
            obj.ibms.append(ibm)
        obj._next_block = GROUP0_START + GROUP_META_BLOCKS
        obj._next_inode = 3
        # Корневой каталог с "." и "..".
        root_blk = obj.alloc_block(b"")
        blk = bytearray(BLOCK)
        first = rec_len_for(1)
        obj._pack_entry(blk, 0, first, ROOT_INODE, ".", DIRENT_TYPE_DIR)
        obj._pack_entry(blk, first, BLOCK - first, ROOT_INODE, "..", DIRENT_TYPE_DIR)
        obj.write_block(root_blk, blk)
        root = empty_inode(TYPE_DIR, perms=0o755, uid=0, links=2, now=now)
        root["size"] = BLOCK
        root["blocks"] = 1
        root["direct"][0] = root_blk
        obj.write_inode(ROOT_INODE, root)
        obj.finalize()
        return obj

    def _wal_recover(self):
        chosen = None
        for block_no in (WAL_JSUPER_A, WAL_JSUPER_B):
            js = decode_jsuper(self.read_block(block_no))
            if js is None:
                continue
            if chosen is None or js[0] > chosen[0] or (
                    js[0] == chosen[0] and js[1] > chosen[1]):
                chosen = js
        if chosen is None:
            return
        next_seq, applied_seq, descs = chosen
        replay = []
        for slot, (bno, seq) in enumerate(descs):
            if bno != 0 and applied_seq < seq < next_seq:
                replay.append((seq, slot, bno))
        replay.sort()
        for _, slot, bno in replay:
            self.write_block(bno, self.read_block(WAL_SLOT_START + slot))
        closed = encode_jsuper(next_seq, (next_seq - 1) & 0xFFFFFFFF, [])
        self.write_block(WAL_JSUPER_A, closed)
        self.write_block(WAL_JSUPER_B, closed)

    def save(self, path=None):
        if path is None:
            path = getattr(self, "path", None)
        if path is None:
            raise SystemExit("no output path")
        tmp = f"{path}.tmp.{os.getpid()}"
        with open(tmp, "wb") as f:
            f.write(self.raw)
        os.replace(tmp, path)

    def read_block(self, bno):
        off = self.base + bno * BLOCK
        return bytes(self.raw[off:off + BLOCK])

    def write_block(self, bno, data):
        if len(data) > BLOCK:
            raise SystemExit("block overflow")
        off = self.base + bno * BLOCK
        self.raw[off:off + BLOCK] = bytes(data) + b"\x00" * (BLOCK - len(data))

    def read_gd(self, g):
        block = GDT_START + g // (BLOCK // 64)
        raw = self.read_block(block)
        return decode_group_desc(raw, (g % (BLOCK // 64)) * 64)

    def write_gd(self, g, gd):
        block = GDT_START + g // (BLOCK // 64)
        raw = bytearray(self.read_block(block))
        off = (g % (BLOCK // 64)) * 64
        raw[off:off + 64] = encode_group_desc(gd)
        self.write_block(block, raw)

    def _bit_get(self, bm, idx):
        return bool(bm[idx // 8] & (1 << (idx % 8)))

    def _bit_set(self, bm, idx, val):
        if val:
            bm[idx // 8] |= 1 << (idx % 8)
        else:
            bm[idx // 8] &= ~(1 << (idx % 8)) & 0xFF

    def data_block_ok(self, bno):
        if bno < GROUP0_START:
            return False
        rel = bno - GROUP0_START
        g = rel // BLOCKS_PER_GROUP
        off = rel % BLOCKS_PER_GROUP
        if g >= self.sb["group_count"]:
            return False
        return GROUP_META_BLOCKS <= off < group_blocks(self.sb["total_blocks"], g)

    def alloc_block(self, data=b""):
        total = self.sb["total_blocks"]
        bno = max(self._next_block, GROUP0_START + GROUP_META_BLOCKS)
        while bno < total:
            if self.data_block_ok(bno):
                g = (bno - GROUP0_START) // BLOCKS_PER_GROUP
                off = (bno - GROUP0_START) % BLOCKS_PER_GROUP
                if not self._bit_get(self.bbms[g], off):
                    self._bit_set(self.bbms[g], off, True)
                    self.write_block(bno, data)
                    self._next_block = bno + 1
                    return bno
            bno += 1
        raise SystemExit("image has no free data blocks")

    def free_block(self, bno):
        if not self.data_block_ok(bno):
            return
        g = (bno - GROUP0_START) // BLOCKS_PER_GROUP
        off = (bno - GROUP0_START) % BLOCKS_PER_GROUP
        self._bit_set(self.bbms[g], off, False)

    def alloc_inode(self, itype, perms=None, uid=0, ino=None, now=None):
        total = self.sb["total_inodes"]
        if ino is None:
            ino = max(self._next_inode, 3)
            while ino < total:
                g = ino // INODES_PER_GROUP
                local = ino % INODES_PER_GROUP
                if not self._bit_get(self.ibms[g], local):
                    break
                ino += 1
            if ino >= total:
                raise SystemExit("image has no free inodes")
        if ino >= total or ino < 3:
            raise SystemExit("bad inode number")
        g = ino // INODES_PER_GROUP
        local = ino % INODES_PER_GROUP
        self._bit_set(self.ibms[g], local, True)
        self._next_inode = max(self._next_inode, ino + 1)
        node = empty_inode(itype, perms=perms, uid=uid, now=now)
        return ino, node

    def inode_offset(self, ino):
        g = ino // INODES_PER_GROUP
        local = ino % INODES_PER_GROUP
        table = group_start(g) + GROUP_INODE_TABLE
        blk = table + local // INODES_PER_BLOCK
        return self.base + blk * BLOCK + (local % INODES_PER_BLOCK) * INODE_SIZE

    def read_inode(self, ino):
        o = self.inode_offset(ino)
        raw = bytes(self.raw[o:o + INODE_SIZE])
        return decode_inode(raw)

    def write_inode(self, ino, node):
        o = self.inode_offset(ino)
        self.raw[o:o + INODE_SIZE] = encode_inode(node)

    def _table_block(self, entries):
        if len(entries) > PTRS_PER_BLOCK:
            raise SystemExit("indirect table is too large")
        blk = bytearray(BLOCK)
        for i, b in enumerate(entries):
            struct.pack_into("<I", blk, i * 4, b)
        return self.alloc_block(blk)

    def _build_indirect(self, blocks, level):
        if not blocks:
            return 0
        if level == 1:
            return self._table_block(blocks)
        step = PTRS_PER_BLOCK ** (level - 1)
        entries = []
        for i in range(0, len(blocks), step):
            chunk = blocks[i:i + step]
            entries.append(self._build_indirect(chunk, level - 1))
        return self._table_block(entries)

    def _map_data_blocks(self, data_blocks):
        direct = data_blocks[:DIRECT_BLOCKS] + [0] * max(0, DIRECT_BLOCKS - len(data_blocks[:DIRECT_BLOCKS]))
        rest = data_blocks[DIRECT_BLOCKS:]
        ind1 = ind2 = ind3 = 0
        if rest:
            chunk1 = rest[:PTRS_PER_BLOCK]
            if chunk1:
                ind1 = self._build_indirect(chunk1, 1)
            rest2 = rest[PTRS_PER_BLOCK:]
            if rest2:
                chunk2 = rest2[:PTRS_PER_BLOCK * PTRS_PER_BLOCK]
                if chunk2:
                    ind2 = self._build_indirect(chunk2, 2)
                rest3 = rest2[PTRS_PER_BLOCK * PTRS_PER_BLOCK:]
                if rest3:
                    ind3 = self._build_indirect(rest3, 3)
        return direct, ind1, ind2, ind3

    def set_inode_data(self, ino, data, itype=None):
        node = self.read_inode(ino)
        if itype is not None:
            node["itype"] = itype
        self.free_inode_blocks(node)
        chunks = [data[i:i + BLOCK] for i in range(0, len(data), BLOCK)]
        data_blocks = [self.alloc_block(chunk) for chunk in chunks]
        before = len(data_blocks)
        direct, ind1, ind2, ind3 = self._map_data_blocks(data_blocks)
        aux = self._allocated_since(data_blocks, direct, ind1, ind2, ind3)
        node["direct"] = direct
        node["indirect1"] = ind1
        node["indirect2"] = ind2
        node["indirect3"] = ind3
        node["size"] = len(data)
        node["blocks"] = before + aux
        now = int(time.time()) & 0xFFFFFFFF
        node["mtime"] = now
        node["ctime"] = now
        self.write_inode(ino, node)

    def _allocated_since(self, data_blocks, direct, ind1, ind2, ind3):
        # Count auxiliary blocks by walking the chains; much simpler than
        # tracking a second counter inside _build_indirect.
        n = 0
        def count_ind(blk, level):
            nonlocal n
            if not blk:
                return
            n += 1
            if level > 1:
                raw = self.read_block(blk)
                for i in range(PTRS_PER_BLOCK):
                    p = struct.unpack_from("<I", raw, i * 4)[0]
                    if p:
                        count_ind(p, level - 1)
        count_ind(ind1, 1)
        count_ind(ind2, 2)
        count_ind(ind3, 3)
        return n

    def _read_ptr(self, blk, slot):
        raw = self.read_block(blk)
        return struct.unpack_from("<I", raw, slot * 4)[0]

    def _walk_pointers(self, node, data_only=True, bad_cb=None):
        """Yield all block numbers referenced by an inode (data and/or tables)."""
        if node["itype"] == TYPE_SYMLINK and node["size"] <= SYMLINK_MAX:
            return
        def walk_ind(blk, level, include_self):
            if not blk:
                return
            if include_self or level == 1:
                if include_self:
                    yield blk
            if level <= 1:
                raw = self.read_block(blk)
                for i in range(PTRS_PER_BLOCK):
                    p = struct.unpack_from("<I", raw, i * 4)[0]
                    if p:
                        yield p if data_only else p
            else:
                raw = self.read_block(blk)
                for i in range(PTRS_PER_BLOCK):
                    p = struct.unpack_from("<I", raw, i * 4)[0]
                    if p:
                        yield from walk_ind(p, level - 1, True)
        if data_only:
            for b in node["direct"]:
                if b:
                    yield b
            yield from walk_ind(node["indirect1"], 1, False)
            yield from walk_ind(node["indirect2"], 2, False)
            yield from walk_ind(node["indirect3"], 3, False)
        else:
            for b in node["direct"]:
                if b:
                    yield b
            if node["indirect1"]:
                yield node["indirect1"]
                yield from walk_ind(node["indirect1"], 1, False)
            if node["indirect2"]:
                yield node["indirect2"]
                yield from walk_ind(node["indirect2"], 2, False)
            if node["indirect3"]:
                yield node["indirect3"]
                yield from walk_ind(node["indirect3"], 3, False)

    def free_inode_blocks(self, node):
        for b in list(self._walk_pointers(node, data_only=False)):
            if b:
                self.free_block(b)
        node["direct"] = [0] * DIRECT_BLOCKS
        node["indirect1"] = node["indirect2"] = node["indirect3"] = 0
        node["blocks"] = 0

    def read_inode_blocks(self, node):
        """Return logical data blocks (0 for holes) up to node['size']."""
        n = (node["size"] + BLOCK - 1) // BLOCK
        out = []
        for bi in range(n):
            out.append(self._block_at(node, bi))
        return out

    def _block_at(self, node, idx):
        if idx < DIRECT_BLOCKS:
            return node["direct"][idx]
        i1 = idx - DIRECT_BLOCKS
        if i1 < PTRS_PER_BLOCK:
            if not node["indirect1"]:
                return 0
            return self._read_ptr(node["indirect1"], i1)
        i2 = i1 - PTRS_PER_BLOCK
        if i2 < PTRS_PER_BLOCK * PTRS_PER_BLOCK:
            if not node["indirect2"]:
                return 0
            p1 = self._read_ptr(node["indirect2"], i2 // PTRS_PER_BLOCK)
            if not p1:
                return 0
            return self._read_ptr(p1, i2 % PTRS_PER_BLOCK)
        i3 = i2 - PTRS_PER_BLOCK * PTRS_PER_BLOCK
        if not node["indirect3"]:
            return 0
        p2 = self._read_ptr(node["indirect3"], i3 // (PTRS_PER_BLOCK * PTRS_PER_BLOCK))
        if not p2:
            return 0
        p1 = self._read_ptr(p2, (i3 // PTRS_PER_BLOCK) % PTRS_PER_BLOCK)
        if not p1:
            return 0
        return self._read_ptr(p1, i3 % PTRS_PER_BLOCK)

    def _set_block_at(self, node, idx, bno):
        def set_table(tbl, slot, val):
            raw = bytearray(self.read_block(tbl))
            struct.pack_into("<I", raw, slot * 4, val)
            self.write_block(tbl, raw)
        def ensure_slot(tbl, slot):
            p = self._read_ptr(tbl, slot)
            if p:
                return p
            p = self.alloc_block(b"")
            set_table(tbl, slot, p)
            return p
        if idx < DIRECT_BLOCKS:
            node["direct"][idx] = bno
            return
        i1 = idx - DIRECT_BLOCKS
        if i1 < PTRS_PER_BLOCK:
            if not node["indirect1"]:
                node["indirect1"] = self.alloc_block(b"")
            set_table(node["indirect1"], i1, bno)
            return
        i2 = i1 - PTRS_PER_BLOCK
        if i2 < PTRS_PER_BLOCK * PTRS_PER_BLOCK:
            if not node["indirect2"]:
                node["indirect2"] = self.alloc_block(b"")
            p1 = ensure_slot(node["indirect2"], i2 // PTRS_PER_BLOCK)
            set_table(p1, i2 % PTRS_PER_BLOCK, bno)
            return
        i3 = i2 - PTRS_PER_BLOCK * PTRS_PER_BLOCK
        if not node["indirect3"]:
            node["indirect3"] = self.alloc_block(b"")
        p2 = ensure_slot(node["indirect3"], i3 // (PTRS_PER_BLOCK * PTRS_PER_BLOCK))
        p1 = ensure_slot(p2, (i3 // PTRS_PER_BLOCK) % PTRS_PER_BLOCK)
        set_table(p1, i3 % PTRS_PER_BLOCK, bno)

    def read_file(self, ino):
        node = self.read_inode(ino)
        if node is None:
            raise SystemExit(f"bad inode {ino}")
        out = bytearray(node["size"])
        for bi, bno in enumerate(self.read_inode_blocks(node)):
            if bno:
                blk = self.read_block(bno)
                start = bi * BLOCK
                end = min(start + BLOCK, node["size"])
                out[start:end] = blk[:end - start]
        return bytes(out)

    def _pack_entry(self, buf, off, rec_len, ino, name, ftype):
        name_b = name.encode("utf-8") if isinstance(name, str) else name
        if off + rec_len > BLOCK or rec_len < rec_len_for(len(name_b)):
            raise SystemExit("directory entry does not fit")
        buf[off:off + rec_len] = b"\x00" * rec_len
        struct.pack_into("<IHBB", buf, off, ino, rec_len, len(name_b), ftype)
        buf[off + 8:off + 8 + len(name_b)] = name_b

    def _parse_dir_block(self, buf):
        out = []
        off = 0
        while off < BLOCK:
            if off + 8 > BLOCK:
                raise SystemExit("corrupt directory block")
            ino, rec_len, name_len, ftype = struct.unpack_from("<IHBB", buf, off)
            if rec_len < 8 or rec_len % 4 != 0 or off + rec_len > BLOCK:
                raise SystemExit("corrupt directory record")
            if name_len > rec_len - 8:
                raise SystemExit("corrupt directory name length")
            name = bytes(buf[off + 8:off + 8 + name_len])
            out.append((off, rec_len, ino, name, ftype))
            off += rec_len
        return out

    def read_dir(self, ino, include_dots=False):
        node = self.read_inode(ino)
        if node is None or node["itype"] != TYPE_DIR:
            return []
        out = []
        for bi, bno in enumerate(self.read_inode_blocks(node)):
            if not bno:
                continue
            blk = self.read_block(bno)
            for off, rec_len, cino, name, ftype in self._parse_dir_block(blk):
                if cino == 0:
                    continue
                n = name.decode("utf-8", "replace")
                if not include_dots and n in (".", ".."):
                    continue
                out.append((n, cino, ftype))
        return out

    def write_dir(self, entries, ino=None, perms=None, uid=0, parent=ROOT_INODE, now=None):
        if ino is None:
            ino, node = self.alloc_inode(TYPE_DIR, perms=perms, uid=uid, now=now)
            self.write_inode(ino, node)
        else:
            node = self.read_inode(ino)
            if node is None or node["itype"] == TYPE_FREE:
                # A reserved inode may not have been written yet.
                node = empty_inode(TYPE_DIR, perms=perms, uid=uid, now=now)
                self.write_inode(ino, node)
            if node["itype"] != TYPE_DIR:
                node["itype"] = TYPE_DIR
            if perms is not None:
                node["perms"] = perms
            if node["size"] == 0:
                node["uid"] = uid
        if perms is None:
            perms = node["perms"] or 0o755
        node["perms"] = perms
        # Build records: ".", "..", then children.
        full = [(".", ino, DIRENT_TYPE_DIR), ("..", parent, DIRENT_TYPE_DIR)]
        subdirs = 0
        for name, cino in entries:
            child = self.read_inode(cino)
            if child is None:
                raise SystemExit(f"missing child inode {cino} for {name}")
            ft = dir_type_of(child["itype"])
            if ft == DIRENT_TYPE_DIR:
                subdirs += 1
            full.append((name, cino, ft))
        blocks = []
        idx = 0
        while idx < len(full):
            blk = bytearray(BLOCK)
            off = 0
            last_off = None
            while idx < len(full):
                name, cino, ftype = full[idx]
                nb = name.encode("utf-8")
                if not (1 <= len(nb) <= DIRENT_NAME_MAX):
                    raise SystemExit(f"bad name {name!r}")
                actual = rec_len_for(len(nb))
                if off + actual > BLOCK:
                    break
                if last_off is not None:
                    struct.pack_into("<H", blk, last_off + 4, off - last_off)
                self._pack_entry(blk, off, BLOCK - off, cino, nb, ftype)
                last_off = off
                off += actual
                idx += 1
            if last_off is None:
                raise SystemExit("directory block overflow")
            struct.pack_into("<H", blk, last_off + 4, BLOCK - last_off)
            blocks.append(blk)
        data = b"".join(blocks)
        node["links"] = 2 + subdirs
        node["uid"] = uid if node.get("uid", 0) == 0 else node["uid"]
        self.set_inode_data(ino, data, itype=TYPE_DIR)
        node = self.read_inode(ino)
        node["perms"] = perms
        self.write_inode(ino, node)
        return ino

    def add_file(self, name, content, ino=None, uid=0, perms=None, now=None):
        if ino is None:
            ino, node = self.alloc_inode(TYPE_FILE, perms=perms or 0o644, uid=uid, now=now)
        else:
            node = self.read_inode(ino)
            if node is None:
                raise SystemExit(f"bad inode {ino}")
            if node["itype"] == TYPE_FREE:
                node = empty_inode(TYPE_FILE, perms=perms or 0o644, uid=uid, now=now)
            node["itype"] = TYPE_FILE
            node["perms"] = perms or 0o644
            node["uid"] = uid
        node["itype"] = TYPE_FILE
        node["perms"] = perms or 0o644
        node["uid"] = uid
        self.write_inode(ino, node)
        self.set_inode_data(ino, content, itype=TYPE_FILE)
        return ino

    def add_dir_entry(self, dir_ino, name, child_ino):
        nb = name.encode("utf-8")
        if not (1 <= len(nb) <= DIRENT_NAME_MAX) or "/" in name or "\x00" in name:
            raise SystemExit("bad guest file name")
        node = self.read_inode(dir_ino)
        if node is None or node["itype"] != TYPE_DIR:
            raise SystemExit("parent is not a directory")
        child = self.read_inode(child_ino)
        if child is None:
            raise SystemExit("child inode not found")
        ftype = dir_type_of(child["itype"])
        need = rec_len_for(len(nb))
        blocks = self.read_inode_blocks(node)
        for bi, bno in enumerate(blocks):
            if not bno:
                continue
            blk = bytearray(self.read_block(bno))
            entries = self._parse_dir_block(blk)
            for off, rec_len, cino, ename, etype in entries:
                if cino == 0 and rec_len >= need:
                    self._pack_entry(blk, off, rec_len, child_ino, nb, ftype)
                    self.write_block(bno, blk)
                    self._touch_dir(dir_ino, node)
                    return
                if cino != 0:
                    actual = rec_len_for(len(ename))
                    if rec_len >= actual + need:
                        oldtype = blk[off + 7]
                        self._pack_entry(blk, off, actual, cino, ename, oldtype)
                        self._pack_entry(blk, off + actual, rec_len - actual,
                                         child_ino, nb, ftype)
                        self.write_block(bno, blk)
                        self._touch_dir(dir_ino, node)
                        return
        # New block.
        new_blk = bytearray(BLOCK)
        self._pack_entry(new_blk, 0, BLOCK, child_ino, nb, ftype)
        new_bno = self.alloc_block(new_blk)
        node["size"] = (len(blocks) + 1) * BLOCK
        self._set_block_at(node, len(blocks), new_bno)
        node["blocks"] += 1
        now = int(time.time()) & 0xFFFFFFFF
        node["mtime"] = node["ctime"] = now
        self.write_inode(dir_ino, node)

    def _touch_dir(self, dir_ino, node):
        now = int(time.time()) & 0xFFFFFFFF
        node["mtime"] = now
        node["ctime"] = now
        self.write_inode(dir_ino, node)

    def remove_dir_entry(self, dir_ino, name):
        nb = name.encode("utf-8")
        node = self.read_inode(dir_ino)
        if node is None or node["itype"] != TYPE_DIR:
            return False
        blocks = self.read_inode_blocks(node)
        for bi, bno in enumerate(blocks):
            if not bno:
                continue
            blk = bytearray(self.read_block(bno))
            entries = self._parse_dir_block(blk)
            for idx, (off, rec_len, cino, ename, etype) in enumerate(entries):
                if cino != 0 and ename == nb:
                    if idx > 0:
                        prev_off = entries[idx - 1][0]
                        prev_len = entries[idx - 1][1]
                        struct.pack_into("<H", blk, prev_off + 4, prev_len + rec_len)
                        blk[off:off + rec_len] = b"\x00" * rec_len
                    else:
                        struct.pack_into("<I", blk, off, 0)
                    self.write_block(bno, blk)
                    self._touch_dir(dir_ino, node)
                    return True
        return False

    def resolve(self, path):
        if not path.startswith("/"):
            raise SystemExit("guest path must be absolute")
        ino = ROOT_INODE
        parts = [p for p in path.split("/") if p]
        for i, part in enumerate(parts):
            if part == ".":
                continue
            if part == "..":
                parent = self.read_dir(ino, include_dots=True)
                for n, cino, _ in parent:
                    if n == "..":
                        ino = cino
                        break
                continue
            node = self.read_inode(ino)
            if node is None or node["itype"] != TYPE_DIR:
                raise SystemExit(f"not a directory: /{'/'.join(parts[:i])}")
            found = None
            for n, cino, _ in self.read_dir(ino, include_dots=True):
                if n == part:
                    found = cino
                    break
            if found is None:
                raise SystemExit("directory not found: " + path)
            ino = found
        return ino

    def add_or_replace_file(self, guest_path, content, uid=None):
        if not guest_path.startswith("/"):
            raise SystemExit("guest path must be absolute")
        parts = [p for p in guest_path.split("/") if p]
        if not parts:
            raise SystemExit("guest path is a directory")
        parent_path = "/" + "/".join(parts[:-1])
        parent_ino = self.resolve(parent_path)
        name = parts[-1]
        existing = None
        for n, cino, _ in self.read_dir(parent_ino):
            if n == name:
                existing = cino
                break
        if existing is not None:
            node = self.read_inode(existing)
            if node is None or node["itype"] != TYPE_FILE:
                raise SystemExit("target exists and is not a regular file")
            wanted_uid = node["uid"] if uid is None else uid
            if node["uid"] == wanted_uid and node["size"] == len(content) and \
                    self.read_file(existing) == content:
                return existing
            ino = existing
            if uid is not None:
                node["uid"] = uid
            self.write_inode(ino, node)
        else:
            ino, node = self.alloc_inode(TYPE_FILE, perms=0o644,
                                         uid=(uid if uid is not None else 0))
            self.write_inode(ino, node)
            self.add_dir_entry(parent_ino, name, ino)
        node = self.read_inode(ino)
        if uid is not None:
            node["uid"] = uid
        self.write_inode(ino, node)
        self.set_inode_data(ino, content, itype=TYPE_FILE)
        return ino

    def fix_tree(self, dir_ino=ROOT_INODE, parent_ino=ROOT_INODE):
        """Update ".." of every subdirectory and link counts of all dirs."""
        node = self.read_inode(dir_ino)
        if node is None or node["itype"] != TYPE_DIR:
            return 0
        blocks = self.read_inode_blocks(node)
        subdirs = 0
        children = []
        for bi, bno in enumerate(blocks):
            if not bno:
                continue
            blk = bytearray(self.read_block(bno))
            changed = False
            entries = self._parse_dir_block(blk)
            for off, rec_len, cino, ename, etype in entries:
                if cino == 0:
                    continue
                if ename == b"..":
                    oldtype = blk[off + 7]
                    self._pack_entry(blk, off, rec_len, parent_ino, b"..", oldtype)
                    changed = True
                elif ename != b".":
                    children.append(cino)
            if changed:
                self.write_block(bno, blk)
        for cino in children:
            child = self.read_inode(cino)
            if child is None:
                continue
            if child["itype"] == TYPE_DIR:
                subdirs += 1
                self.fix_tree(cino, dir_ino)
        node = self.read_inode(dir_ino)
        node["links"] = 2 + subdirs
        self.write_inode(dir_ino, node)
        return subdirs

    def finalize(self):
        total_blocks = self.sb["total_blocks"]
        total_inodes = self.sb["total_inodes"]
        free_blocks = 0
        free_inodes = 0
        for g in range(self.sb["group_count"]):
            actual = group_blocks(total_blocks, g)
            # Ensure metadata/tail bits are set consistently.
            for bit in range(GROUP_META_BLOCKS):
                self._bit_set(self.bbms[g], bit, True)
            for bit in range(actual, BLOCKS_PER_GROUP):
                self._bit_set(self.bbms[g], bit, True)
            used_b = 0
            for bit in range(actual):
                if self._bit_get(self.bbms[g], bit):
                    used_b += 1
            fb = actual - used_b
            used_i = 0
            for bit in range(INODES_PER_GROUP):
                if self._bit_get(self.ibms[g], bit):
                    used_i += 1
            fi = INODES_PER_GROUP - used_i
            used_dirs = 0
            table = group_start(g) + GROUP_INODE_TABLE
            for t in range(INODE_TABLE_BLOCKS):
                raw = self.read_block(table + t)
                for s in range(INODES_PER_BLOCK):
                    o = s * INODE_SIZE
                    node = decode_inode(raw[o:o + INODE_SIZE])
                    if node is not None and node["itype"] == TYPE_DIR:
                        used_dirs += 1
            gd = self.read_gd(g)
            if gd is None:
                gd = {}
            gd.update({
                "block_bitmap": group_start(g) + GROUP_BLOCK_BITMAP,
                "inode_bitmap": group_start(g) + GROUP_INODE_BITMAP,
                "inode_table": group_start(g) + GROUP_INODE_TABLE,
                "free_blocks": fb, "free_inodes": fi,
                "used_dirs": used_dirs, "flags": 0,
            })
            self.write_gd(g, gd)
            self.write_block(gd["block_bitmap"], self.bbms[g])
            self.write_block(gd["inode_bitmap"], self.ibms[g])
            free_blocks += fb
            free_inodes += fi
        self.sb["free_blocks"] = free_blocks
        self.sb["free_inodes"] = free_inodes
        self.sb["total_inodes"] = total_inodes
        self.write_block(0, encode_superblock(self.sb))
