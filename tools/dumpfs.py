#!/usr/bin/env python3
"""Dumps a VITAFS2 image tree and allocator statistics.

Usage: dumpfs.py <img>
"""
import sys
from vitafs2 import (
    Image, BLOCK, INODES_PER_GROUP, INODE_TABLE_BLOCKS, INODES_PER_BLOCK,
    INODE_SIZE, TYPE_DIR, TYPE_FILE, TYPE_CHARDEV, TYPE_SYMLINK,
    ROOT_INODE, decode_inode,
)


def walk(img, ino, prefix, out, seen=None):
    if seen is None:
        seen = set()
    if ino in seen:
        out.append(prefix + " [loop]")
        return
    seen.add(ino)
    node = img.read_inode(ino)
    if node is None:
        out.append(prefix + " [bad inode]")
        return
    tname = {TYPE_FILE: "file", TYPE_DIR: "dir", TYPE_CHARDEV: "chr",
             TYPE_SYMLINK: "sym"}.get(node["itype"], f"t{node['itype']}")
    out.append(f"{prefix} [{tname} ino={ino} size={node['size']} "
               f"mode={node['perms']:04o} uid={node['uid']} "
               f"links={node['links']} blocks={node['blocks']}]")
    if node["itype"] == TYPE_DIR:
        for name, cino, _ in img.read_dir(ino):
            walk(img, cino, prefix + "/" + name, out, seen)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    img = Image.open(sys.argv[1])
    sb = img.sb
    print("magic:", b"VITAFS2\x00")
    print(f"total_blocks={sb['total_blocks']} groups={sb['group_count']} "
          f"total_inodes={sb['total_inodes']} free_blocks={sb['free_blocks']} "
          f"free_inodes={sb['free_inodes']}")
    print(f"layout: journal={sb['journal_start']}+{sb['journal_blocks']} "
          f"gdt={sb['gdt_start']}+{sb['gdt_blocks']} "
          f"blocks/group={sb['blocks_per_group']} "
          f"inodes/group={sb['inodes_per_group']} "
          f"inode_size={sb['inode_size']}")
    for g in range(sb["group_count"]):
        gd = img.read_gd(g)
        used_b = sum(bin(b).count("1") for b in img.bbms[g])
        used_i = sum(bin(b).count("1") for b in img.ibms[g])
        print(f"group {g}: free_blocks={gd['free_blocks']} (bitmap free "
              f"{sb['blocks_per_group'] - used_b}-tail), free_inodes="
              f"{gd['free_inodes']} used_dirs={gd['used_dirs']}")
    print()
    lines = []
    walk(img, ROOT_INODE, "", lines)
    for line in lines:
        print(line)


if __name__ == "__main__":
    main()
