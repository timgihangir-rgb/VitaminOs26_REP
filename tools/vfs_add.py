#!/usr/bin/env python3
"""Adds or replaces a file inside a VitaminOS26 VITAFS2 image.

Works with a raw VITAFS2 image and with a disk image containing an MBR +
VITAFS2 partition. Supports files up to the triple-indirect limit.

Usage:
    tools/vfs_add.py IMAGE HOST_FILE GUEST_PATH [--uid N]
"""
import os
import sys

from vitafs2 import Image, BLOCK, INODES_PER_GROUP


def main():
    args = sys.argv[1:]
    uid = None
    if "--uid" in args:
        i = args.index("--uid")
        uid = int(args[i + 1], 0)
        del args[i:i + 2]
    if len(args) != 3:
        raise SystemExit(__doc__)
    image_path, host_path, guest_path = args
    if not os.path.exists(image_path):
        raise SystemExit(f"image not found: {image_path}")
    if not os.path.exists(host_path):
        raise SystemExit(f"host file not found: {host_path}")
    with open(host_path, "rb") as f:
        content = f.read()
    with open(image_path, "rb") as f:
        before = f.read()
    img = Image.open(image_path)
    ino = img.add_or_replace_file(guest_path, content, uid)
    img.fix_tree()
    img.finalize()
    if bytes(img.raw) != before:
        img.save(image_path)
    node = img.read_inode(ino)
    print(f"{guest_path}: ino={ino} size={len(content)} uid={node['uid']} "
          f"blocks={node['blocks']}")


if __name__ == "__main__":
    main()
