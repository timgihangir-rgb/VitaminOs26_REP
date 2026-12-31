#!/bin/bash
# scripts/run-live.sh
#
# Live-сборка VitaminOS26 на одном CD: ядро и VITAFS-образ (live.img)
# грузятся через GRUB, файловая система работает из оперативной памяти.
# В live.img включены PureDOOM/doom1.wad -> /tmp/doom1.wad и
# PureDOOM/images/PureDOOM.png -> /tmp/PureDOOM.png.
#
#   scripts/run-live.sh                собрать live ISO и запустить QEMU
#   scripts/run-live.sh --build-only   только собрать target/os-live.iso
#   scripts/run-live.sh --burn /dev/sr0
#                                      собрать и записать ISO на CD-R/-RW
#   scripts/run-live.sh --no-build     запустить уже готовый ISO
#   scripts/run-live.sh -display none -serial stdio
#                                      лишние аргументы уходят в QEMU
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

KERNEL="target/x86_64-unknown-none/debug/vitamin_os26"
PROGRAM_LIST="target/programs.list"
LIVE_IMG="target/live.img"
ISO="target/os-live.iso"
GRUBCFG="grub-live.cfg"
ISO_DIR="target/os-live.iso.dir"
LIVE_SIZE="16777216"

BUILD_ONLY=0
NO_BUILD=0
BURN_DEV=""

die() { echo "ОШИБКА: $*" >&2; exit 1; }

usage() {
    cat <<EOF
Использование:
  $0 [--build-only] [--no-build] [--burn УСТРОЙСТВО] [аргументы QEMU...]

  --build-only     собрать $ISO и выйти
  --no-build       не пересобирать live.img/ISO перед запуском
  --burn УСТРОЙСТВО
                   собрать ISO и записать его через xorriso на CD/DVD
  -h, --help       эта справка

Live-образ содержит:
  /tmp/doom1.wad   - WAD для /bin/doom
  /tmp/PureDOOM.png - картинка для /bin/viewer
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --build-only) BUILD_ONLY=1; shift ;;
        --no-build)   NO_BUILD=1; shift ;;
        --burn)       BURN_DEV="${2:-}"; [ -n "$BURN_DEV" ] || die "--burn требует устройство"; shift 2 ;;
        -h|--help)    usage; exit 0 ;;
        --)           shift; break ;;
        *)            break ;;
    esac
done

if [ ! -f "$KERNEL" ] || [ ! -f "$PROGRAM_LIST" ]; then
    if [ -n "${VITAMIN_LIVE_CALLED_FROM_BUILD:-}" ]; then
        die "нет $KERNEL или $PROGRAM_LIST"
    fi
    echo "Нет артефактов сборки, запускаю ./scripts/build.sh..."
    ./scripts/build.sh
fi

if [ "$NO_BUILD" -eq 0 ]; then
    echo "Собираю live VITAFS: $LIVE_IMG ($LIVE_SIZE байт)..."
    python3 tools/mkfs.py "$LIVE_IMG" "$PROGRAM_LIST" --size "$LIVE_SIZE"
    if [ -f "PureDOOM/doom1.wad" ]; then
        python3 tools/vfs_add.py "$LIVE_IMG" PureDOOM/doom1.wad /tmp/doom1.wad
    else
        echo "Предупреждение: PureDOOM/doom1.wad не найден"
    fi
    if [ -f "PureDOOM/images/PureDOOM.png" ]; then
        python3 tools/vfs_add.py "$LIVE_IMG" PureDOOM/images/PureDOOM.png /tmp/PureDOOM.png
    else
        echo "Предупреждение: PureDOOM/images/PureDOOM.png не найден"
    fi

    echo "Собираю live ISO: $ISO..."
    rm -rf "$ISO_DIR"
    mkdir -p "$ISO_DIR/boot/grub"
    cp "$KERNEL" "$ISO_DIR/boot/vitamin_os26.elf"
    cp "$GRUBCFG" "$ISO_DIR/boot/grub/grub.cfg"
    cp "$LIVE_IMG" "$ISO_DIR/boot/live.img"
    grub-mkrescue -o "$ISO" "$ISO_DIR" > /dev/null 2>&1
    rm -rf "$ISO_DIR"
fi

if [ -n "$BURN_DEV" ]; then
    [ -b "$BURN_DEV" ] || die "$BURN_DEV: не блочное устройство"
    command -v xorriso > /dev/null || die "xorriso не найден"
    echo "Записываю $ISO на $BURN_DEV..."
    xorriso -as cdrecord -v dev="$BURN_DEV" -eject "$ISO"
    echo "Готово: CD записан."
    exit 0
fi

if [ "$BUILD_ONLY" -eq 1 ]; then
    echo "Готово: $ISO"
    exit 0
fi

if ! command -v qemu-system-x86_64 &> /dev/null; then
    die "QEMU не найден"
fi

SMP="${VITAMIN_SMP:-4}"
MEM="${VITAMIN_MEM:-512M}"
ACCEL="${VITAMIN_ACCEL:-tcg,thread=multi}"

echo "================================="
echo "Running VitaminOS26 Live in QEMU..."
echo "  ISO: $ISO (only CD, no disk image)"
echo "  /tmp/doom1.wad, /tmp/PureDOOM.png включены в live.img"
echo "================================="
qemu-system-x86_64 -boot order=d -cdrom "$ISO" \
    -smp "${SMP},cores=${SMP},threads=1" -m "$MEM" -accel "$ACCEL" \
    -netdev user,id=n0 -device rtl8139,netdev=n0 \
    -device AC97 "$@"
