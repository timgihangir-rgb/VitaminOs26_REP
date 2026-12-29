#!/bin/bash
# scripts/run-vdisk.sh
#
# VitaminOS26 на виртуальном диске: один образ, который сначала пуст, а после
# установки содержит саму систему - загрузчик, ядро и VITAFS с /bin, /etc,
# /home и всем, что пользователь создаст внутри системы.
#
#   scripts/run-vdisk.sh                 первый запуск: установка, затем
#                                        загрузка с уже установленного диска
#   scripts/run-vdisk.sh --fresh         стереть диск и поставить систему заново
#   scripts/run-vdisk.sh --install       войти в установщик поверх готовой системы
#   scripts/run-vdisk.sh --no-boot       после установки не загружать систему
#   scripts/run-vdisk.sh --size 256M     размер нового виртуального диска
#   scripts/run-vdisk.sh --disk path.img свой путь к образу диска
#   scripts/run-vdisk.sh -display none -serial stdio
#                                        лишние аргументы уходят в QEMU
#
# В отличие от run-installer.sh здесь один и тот же образ переживает
# перезапуски. Пока системы на диске нет, скрипт грузит установочный ISO и
# подключает образ как целевой диск (ata1). Установщик пишет на него MBR,
# stage2, ядро и копию VITAFS - после этого диск загружается сам, без ISO.
#
# Установленная VITAFS повторяет размер установочной ФС (target/installer.img),
# поэтому остаток виртуального диска пока не размечается - это запас на будущее.
set -e

PROG="$(basename "$0")"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

ISO="target/os-installer.iso"
LIVE_IMG="target/installer.img"
DISK="target/vitaminos-disk.img"
DISK_SIZE="128M"
LAYOUT="src/bootldr/layout.inc"
FRESH=0
FORCE_INSTALL=0
AUTO_BOOT=1

die() { echo "ОШИБКА: $*" >&2; exit 1; }

usage() {
    cat <<EOF
Использование:
  $PROG [--fresh] [--install] [--no-boot] [--size РАЗМЕР] [--disk ФАЙЛ]
         [аргументы QEMU...]

  --fresh        стереть виртуальный диск и установить систему заново
  --install      запустить установщик, даже если система уже установлена
  --no-boot      после установки не загружать систему автоматически
  --size РАЗМЕР  размер нового диска (по умолчанию $DISK_SIZE)
  --disk ФАЙЛ    путь к образу диска (по умолчанию $DISK)
  -h, --help     эта справка

Первый запуск: пустой $DISK -> установщик -> загрузка с диска.
Следующие запуски: VitaminOS26 грузится прямо с $DISK.
Файлы, конфиги и учётные записи остаются на диске после выхода из QEMU.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --fresh|-f)   FRESH=1; shift ;;
        --install|-i) FORCE_INSTALL=1; shift ;;
        --no-boot)    AUTO_BOOT=0; shift ;;
        --disk)       DISK="$2"; shift 2 ;;
        --size)       DISK_SIZE="$2"; shift 2 ;;
        -h|--help)    usage; exit 0 ;;
        --)           shift; break ;;
        *)            break ;;
    esac
done

if ! command -v qemu-system-x86_64 &> /dev/null; then
    die "QEMU не найден (пакет qemu-system-x86)"
fi

# Виртуальный диск - только файл: --disk /dev/sdX стёр бы живое устройство.
if [ -e "$DISK" ] && [ ! -f "$DISK" ]; then
    die "$DISK: нужен файл образа, а не устройство"
fi
case "$DISK" in
    /dev/*) die "$DISK: сюда пишем только файл образа, не устройство" ;;
esac

if [ ! -f "$ISO" ] || [ ! -f "$LIVE_IMG" ]; then
    echo "Нет установочных артефактов, запускаю сборку..."
    ./scripts/build.sh
fi

[ -f "$ISO" ]      || die "нет установочного ISO $ISO"
[ -f "$LIVE_IMG" ] || die "нет установочной ФС $LIVE_IMG"

# Раскладка диска: PART1_LBA нужен, чтобы проверить минимальный размер и
# объяснить, почему маленький образ не подойдёт. Число берём из того же
# layout.inc, что и загрузчик, - иначе оно разъедется молча.
[ -f "$LAYOUT" ] || die "нет $LAYOUT"

layout() {
    local name="$1" line
    line="$(grep -E "^[[:space:]]*$name[[:space:]]+equ" "$LAYOUT" | head -1)"
    [ -n "$line" ] || return 1
    echo "${line#*equ}" | awk '{print $1}'
}

PART1_LBA="$(layout PART1_LBA)" || die "в $LAYOUT нет PART1_LBA"

if [ "$FRESH" -eq 1 ]; then
    if [ -e "$DISK" ]; then
        echo "Стираю виртуальный диск: $DISK"
        rm -f "$DISK"
    fi
fi

CREATED=0
if [ ! -e "$DISK" ]; then
    echo "Создаю виртуальный диск: $DISK ($DISK_SIZE)..."
    mkdir -p "$(dirname "$DISK")"
    truncate -s "$DISK_SIZE" "$DISK" || die "не удалось создать $DISK"
    CREATED=1
fi

disk_bytes="$(stat -c%s "$DISK")"
need_bytes=$((PART1_LBA * 512 + $(stat -c%s "$LIVE_IMG")))
if [ "$disk_bytes" -lt "$need_bytes" ]; then
    [ "$CREATED" -eq 1 ] && rm -f "$DISK"
    die "диск $DISK меньше минимума: нужно $((need_bytes / 1024 / 1024)) МиБ, а не $((disk_bytes / 1024 / 1024)) МиБ"
fi

# Читает u32 LE по смещению в файле диска.
read_le32() {
    local off="$1" b
    b=($(dd if="$DISK" bs=1 skip="$off" count=4 status=none | od -An -tu1))
    echo $(( b[0] + (b[1] << 8) + (b[2] << 16) + (b[3] << 24) ))
}

# На диске есть установленная система? Проверяем ровно то, что пишет
# установщик: MBR с подписью 0x55AA, раздел типа 0x83 и сигнатуру VITAFS2
# в начале раздела. Пустой (нулевой) образ не проходит первую же проверку.
disk_has_os() {
    local sig ptype start magic
    sig="$(dd if="$DISK" bs=1 skip=510 count=2 status=none | od -An -tx1 | tr -d ' \n')"
    [ "$sig" = "55aa" ] || return 1

    ptype="$(dd if="$DISK" bs=1 skip=$((0x1BE + 4)) count=1 status=none | od -An -tu1 | tr -d ' \n')"
    [ "$ptype" = "131" ] || return 1

    start="$(read_le32 $((0x1BE + 8)))"
    [ "$start" -gt 0 ] || return 1

    magic="$(dd if="$DISK" bs=1 skip=$((start * 512)) count=8 status=none | od -An -tx1 | tr -d ' \n')"
    [ "$magic" = "5649544146533200" ] || return 1
}

QEMU_NET=(-netdev user,id=n0 -device rtl8139,netdev=n0)
SMP="${VITAMIN_SMP:-4}"
MEM="${VITAMIN_MEM:-512M}"
ACCEL="${VITAMIN_ACCEL:-tcg,thread=multi}"
QEMU_HW=(-smp "${SMP},cores=${SMP},threads=1" -m "$MEM" -accel "$ACCEL")

run_installer() {
    local serial=(-serial "file:target/vdisk-installer-serial.log") arg

    # Если QEMU уже просит serial/nographic, свой лог не навязываем.
    for arg in "$@"; do
        case "$arg" in
            -serial*|-nographic) serial=() ;;
        esac
    done

    echo "================================="
    echo "Запускаю установщик VitaminOS26 в QEMU..."
    echo "  live  : $LIVE_IMG (ata0)"
    echo "  цель  : $DISK (ata1)"
    echo "Пройдите меню установщика: после перезагрузки система"
    echo "загрузится уже с виртуального диска."
    echo "================================="

    # -no-reboot: установщик в конце перезагружает машину, а нам нужно
    # дождаться выхода QEMU и проверить, что на диске действительно появилась
    # система. Следующий запуск QEMU идёт уже с этого диска.
    qemu-system-x86_64 -boot order=d -cdrom "$ISO" \
        -drive file="$LIVE_IMG",format=raw,if=ide \
        -drive file="$DISK",format=raw,if=ide \
        "${QEMU_HW[@]}" \
        "${QEMU_NET[@]}" -device AC97 -no-reboot \
        "${serial[@]}" "$@" || die "QEMU завершился с ошибкой (код $?)"
}

run_installed() {
    echo "================================="
    echo "Запускаю VitaminOS26 с виртуального диска..."
    echo "  диск: $DISK"
    echo "Все изменения сохраняются в этом образе."
    echo "================================="

    qemu-system-x86_64 -boot order=c \
        -drive file="$DISK",format=raw,if=ide \
        "${QEMU_HW[@]}" \
        "${QEMU_NET[@]}" -device AC97 "$@" || die "QEMU завершился с ошибкой (код $?)"
}

if disk_has_os && [ "$FORCE_INSTALL" -eq 0 ]; then
    echo "На $DISK уже установлена VitaminOS26."
    echo "Загружаю её (--install - запустить установщик, --fresh - стереть)."
    run_installed "$@"
    exit 0
fi

if [ "$FORCE_INSTALL" -eq 1 ] && disk_has_os; then
    echo "================================="
    echo "ВНИМАНИЕ: --install запустит установщик поверх уже установленной"
    echo "системы. Если подтвердить установку, содержимое $DISK будет стёрто."
    echo "================================="
fi

run_installer "$@"

echo ""
echo "================================="
echo "QEMU завершён."

if disk_has_os; then
    echo "Система установлена: $DISK"
    echo "Serial-лог установки: target/vdisk-installer-serial.log"
    if [ "$AUTO_BOOT" -eq 1 ]; then
        echo "Загружаю установленную систему..."
        echo "================================="
        run_installed "$@"
    else
        echo "Автозагрузка отключена (--no-boot)."
        echo "Следующий запуск $PROG загрузит систему с диска."
        echo "================================="
    fi
else
    echo "На $DISK нет установленной системы: установка не завершена."
    echo "Запустите $PROG снова и пройдите установщик до конца."
    echo "================================="
    exit 1
fi
