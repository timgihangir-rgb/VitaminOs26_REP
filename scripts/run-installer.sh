#!/bin/bash
# scripts/run-installer.sh
#
# Запускает установщик VitaminOS26 в QEMU: грузит установочный ISO, отдаёт
# ядру установочную ФС (target/installer.img с маркером /etc/installer) и
# пустой целевой диск, на который установщик поставит систему.
#
#   scripts/run-installer.sh                 запуск с целевым диском по умолчанию
#   scripts/run-installer.sh --fresh         пересоздать целевой диск (стереть систему)
#   scripts/run-installer.sh --size 128M     размер нового целевого диска
#   scripts/run-installer.sh -display none -serial stdio
#                                            лишние аргументы уходят в QEMU
#
# Диски: installer.img - IDE master (ata0), цель - IDE slave (ata1).
# Установщик ставит систему только на диск, отличный от live, поэтому
# целевой диск обязателен - иначе в меню нечего будет выбрать.
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

ISO="target/os-installer.iso"
INSTALLER_IMG="target/installer.img"
TARGET_IMG="target/install-target.img"
TARGET_SIZE="64M"
FRESH=0

die() { echo "ОШИБКА: $*" >&2; exit 1; }

usage() {
    cat <<EOF
Использование:
  $0 [--fresh] [--size РАЗМЕР] [аргументы QEMU...]

  --fresh        пересоздать целевой диск ($TARGET_IMG)
  --size РАЗМЕР  размер нового целевого диска (по умолчанию $TARGET_SIZE)
  -h, --help     эта справка

Целевой диск: $TARGET_IMG
Установочная ФС: $INSTALLER_IMG
Установочный ISO: $ISO
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --fresh|-f) FRESH=1; shift ;;
        --size)     TARGET_SIZE="$2"; shift 2 ;;
        -h|--help)  usage; exit 0 ;;
        --)         shift; break ;;
        *)          break ;;
    esac
done

if ! command -v qemu-system-x86_64 &> /dev/null; then
    die "QEMU не найден (пакет qemu-system-x86)"
fi

if [ ! -f "$ISO" ] || [ ! -f "$INSTALLER_IMG" ]; then
    echo "Нет установочных артефактов, запускаю сборку..."
    ./scripts/build.sh
fi

[ -f "$ISO" ]           || die "нет установочного ISO $ISO"
[ -f "$INSTALLER_IMG" ] || die "нет установочной ФС $INSTALLER_IMG"

if [ "$FRESH" -eq 1 ] || [ ! -f "$TARGET_IMG" ]; then
    echo "Создаю целевой диск: $TARGET_IMG ($TARGET_SIZE)..."
    mkdir -p "$(dirname "$TARGET_IMG")"
    rm -f "$TARGET_IMG"
    truncate -s "$TARGET_SIZE" "$TARGET_IMG" || die "не удалось создать $TARGET_IMG"
else
    echo "Целевой диск: $TARGET_IMG (сохраняю, --fresh чтобы стереть)"
fi

echo "================================="
echo "Запускаю установщик VitaminOS26 в QEMU..."
echo "  live  : $INSTALLER_IMG (ata0)"
echo "  цель  : $TARGET_IMG (ata1)"
echo "В BIOS QEMU грузимся с CD (установочный ISO)."
echo "================================="

# -serial file: диагностика установщика ([I] ...) пишется рядом с образом,
# чтобы ход установки было видно, даже если экран не читается.
SERIAL=(-serial "file:target/installer-serial.log")
for arg in "$@"; do
    case "$arg" in
        -serial*|-nographic) SERIAL=() ;;
    esac
done

SMP="${VITAMIN_SMP:-4}"
MEM="${VITAMIN_MEM:-512M}"
ACCEL="${VITAMIN_ACCEL:-tcg,thread=multi}"
qemu-system-x86_64 -boot order=d -cdrom "$ISO" \
    -drive file="$INSTALLER_IMG",format=raw,if=ide \
    -drive file="$TARGET_IMG",format=raw,if=ide \
    -smp "${SMP},cores=${SMP},threads=1" -m "$MEM" -accel "$ACCEL" \
    -netdev user,id=n0 -device rtl8139,netdev=n0 \
    -device AC97 \
    "${SERIAL[@]}" "$@"

echo ""
echo "================================="
echo "QEMU завершён."
echo "Установленная система: $TARGET_IMG"
echo "Serial-лог установки:  target/installer-serial.log"
echo "Загрузить установленную систему:"
echo "  qemu-system-x86_64 -drive file=$TARGET_IMG,format=raw,if=ide"
echo "================================="
