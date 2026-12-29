#!/bin/bash
set -e

echo "================================="
echo "Running VitaminOS26 in QEMU..."
echo "================================="

ISO="target/os.iso"
IMG="target/os.img"

if [ ! -f "$ISO" ]; then
    echo "ISO not found. Building..."
    ./scripts/build.sh
fi

if [ ! -f "$IMG" ]; then
    echo "Creating disk image: $IMG (8M)..."
    truncate -s 8M "$IMG"
fi

if ! command -v qemu-system-x86_64 &> /dev/null; then
    echo "Error: QEMU not found."
    exit 1
fi

# Doom WAD (для /bin/doom) и картинка PureDOOM.png (для /bin/viewer).
# В live-образе root работает из /tmp, поэтому кладём туда.
if [ -f "tools/vfs_add.py" ] && [ -f "$IMG" ]; then
    if [ -f "PureDOOM/doom1.wad" ]; then
        python3 tools/vfs_add.py "$IMG" PureDOOM/doom1.wad /tmp/doom1.wad \
            || echo "Warning: cannot add doom1.wad to $IMG"
    fi
    if [ -f "PureDOOM/images/PureDOOM.png" ]; then
        python3 tools/vfs_add.py "$IMG" PureDOOM/images/PureDOOM.png /tmp/PureDOOM.png \
            || echo "Warning: cannot add PureDOOM.png to $IMG"
    fi
fi

SMP="${VITAMIN_SMP:-4}"
MEM="${VITAMIN_MEM:-512M}"
ACCEL="${VITAMIN_ACCEL:-tcg,thread=multi}"

echo "Starting QEMU (${SMP} CPU, ${MEM}, net: user-mode, rtl8139, гость видит хост как 10.0.2.2)..."
# -netdev user — NAT-стек QEMU: 10.0.2.2 = хост, 10.0.2.15 = гость, DNS 10.0.2.3.
# rtl8139 — единственная карта, которую умеет polled-драйвер ядра (src/net.rs).
# -smp ... cores — многоядерный SMP (ядро поднимает AP через LAPIC INIT/SIPI);
# -accel tcg,thread=multi — параллельная эмуляция vCPU на потоках хоста.
qemu-system-x86_64 -cdrom "$ISO" -drive file="$IMG",format=raw,if=ide \
    -smp "${SMP},cores=${SMP},threads=1" -m "$MEM" -accel "$ACCEL" \
    -netdev user,id=n0 -device rtl8139,netdev=n0 \
    -device AC97 "$@"
