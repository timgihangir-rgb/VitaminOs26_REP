#!/bin/bash
set -e

PROGRAMS_DIR="programs"
KERNEL_ELF="target/x86_64-unknown-none/debug/vitamin_os26"
ISO_DIR="target/os.iso.dir"
ISO="target/os.iso"
ISO_LIVE="target/os-live.iso"
ISO_INSTALLER="target/os-installer.iso"
IMG="target/os.img"
INST_IMG="target/installer.img"

echo "================================="
echo "Building VitaminOS26..."
echo "================================="

###############################################################################
# 1. Check toolchain
###############################################################################
if ! command -v cargo &> /dev/null; then
    echo "Error: Cargo not found."
    exit 1
fi

TOOLCHAIN="nightly-2022-11-01"

if ! rustup toolchain list | grep -q "$TOOLCHAIN"; then
    echo "Installing $TOOLCHAIN toolchain..."
    rustup toolchain install "$TOOLCHAIN"
fi

if ! rustup component list --toolchain "$TOOLCHAIN" | grep -q "rust-src.*installed"; then
    echo "Installing rust-src for $TOOLCHAIN..."
    rustup component add rust-src --toolchain "$TOOLCHAIN"
fi

if ! command -v nasm &> /dev/null; then
    echo "Error: nasm not found. Install it with: apt install nasm"
    exit 1
fi

if ! command -v grub-mkrescue &> /dev/null; then
    echo "Error: grub-mkrescue not found. Install grub-common and xorriso."
    exit 1
fi

###############################################################################
# 2. Check for GCC (C program compilation)
###############################################################################
CC="gcc"
if ! command -v "$CC" &> /dev/null; then
    echo "Warning: gcc not found. C programs will not be compiled."
    CC=""
fi

###############################################################################
# 3. Compile programs (C and Rust) to static ELF executables
#
# Ядро грузит программы как статические ELF64 (ET_EXEC) с диска: сегменты
# PT_LOAD маппятся по p_vaddr, вход — e_entry. База линковки 0x400000
# (начало user-области). Символы срезаются (-s): содержимое /bin хранится
# в слепке VFS на диске (лимит 128 КБ).
###############################################################################
PROGRAM_LIST="target/programs.list"
mkdir -p target
: > "$PROGRAM_LIST"

if [ -n "$CC" ]; then
    echo ""
    echo "Compiling C programs..."

    LDSCRIPT="/tmp/vitamin_ldscript_$$"
    cat > "$LDSCRIPT" << 'ENDLD'
    PHDRS
    {
        all PT_LOAD FLAGS(7);
    }
    SECTIONS
    {
        . = 0x400000;
        .text : { *(.text._vstart) *(.text._start) *(.text) *(.text.*) } :all
        .rodata : { *(.rodata) *(.rodata.*) } :all
        .data : { *(.data) *(.data.*) *(.got) *(.got.*) } :all
        .bss : { *(.bss) *(.bss.*) *(COMMON) } :all
        /DISCARD/ : { *(.eh_frame) *(.comment) *(.note.*) }
    }
ENDLD
    CRT0_OBJ="target/crt0.o"
    $CC -m64 -c programs/common/crt0.S -o "$CRT0_OBJ"
fi

for prog_dir in "$PROGRAMS_DIR"/*/; do
    prog_name=$(basename "$prog_dir")
    c_src="${prog_dir}main.c"
    rs_src="${prog_dir}main.rs"
    elf_file="${prog_dir}${prog_name}.elf"

    if [ ! -f "$c_src" ] && [ ! -f "$rs_src" ]; then
        echo ""
        echo "  Skipping $prog_name (no main.c / main.rs)"
        continue
    fi

    if [ -f "$c_src" ]; then
        echo ""
        echo "  Compiling (C): ${prog_dir}*.c"

        # Программа может состоять из нескольких .c (например браузер web:
        # main.c + tls_*.c). Компилируем каждый и линкуем вместе.
        c_srcs=("${prog_dir}"*.c)
        objs=()
        for src in "${c_srcs[@]}"; do
            obj="${src%.c}.o"
            echo "    CC $src"
            # -O2: без флага gcc компилирует в -O0, и растеризация (блит
            # поверхности, композитор) обходилась в 7-9 раз дороже — на
            # медленном TCG это была основная причина «проскока» кадров.
            #
            # -mno-sse/-mno-sse2/-mno-mmx/-mno-avx обязательны при -O2:
            # оптимизатор охотно кладёт числа в xmm-регистры, а в модели
            # процессора QEMU, на которой гоняется система, SSE отсутствует —
            # первая же movq/movaps даёт #UD и убивает процесс (проверено:
            # gfxsrv падал на 0x40117c). Контекстное переключение XMM не
            # сохраняет, поэтому без этих флагов SSE нельзя разрешать и в
            # ядре.
            OPT="-O2"
            if [ "$prog_name" = "browser" ]; then OPT="-Os"; fi
            $CC -std=gnu11 -m64 "$OPT" -mno-sse -mno-sse2 -mno-mmx -mno-avx \
                -nostdlib -ffreestanding -fno-stack-protector -fno-pic \
                -mno-red-zone -c "$src" -o "$obj" 2>&1
            objs+=("$obj")
        done

        ld -nostdlib -s -T "$LDSCRIPT" -e _vstart \
            -o "$elf_file" "$CRT0_OBJ" "${objs[@]}" 2>&1

        rm -f "${objs[@]}"
    else
        echo ""
        echo "  Compiling (Rust): $rs_src"
        # static + --no-pie: на выходе ET_EXEC (загрузчик ядра не понимает
        # ET_DYN/релокации). -s срезает символы.
        RUSTFLAGS="-C relocation-model=static -C link-arg=--no-pie -C link-arg=-s -C link-arg=-T$(pwd)/${prog_dir}linker.ld -C link-arg=$(pwd)/$CRT0_OBJ" \
            cargo build -Z build-std=core,compiler_builtins \
            --target x86_64-unknown-none \
            --manifest-path "${prog_dir}Cargo.toml" \
            --release 2>&1

        built="${prog_dir}target/x86_64-unknown-none/release/${prog_name}"
        cp "$built" "$elf_file"
    fi

    size=$(stat -c%s "$elf_file")
    echo "    -> ${elf_file} (${size} bytes)"

    echo -e "${prog_name}\t$(pwd)/${elf_file}" >> "$PROGRAM_LIST"

    # Устаревшие flat-артефакты больше не нужны.
    rm -f "${prog_dir}${prog_name}.bin"
done

if [ -n "$CC" ]; then
    rm -f "$LDSCRIPT"
fi

###############################################################################
# 5. Build kernel (Rust + NASM)
###############################################################################
echo ""
echo "Running: cargo build"
cargo build

echo ""
echo "Kernel ELF: $KERNEL_ELF"

###############################################################################
# 6. Build GRUB ISOs (live + installer)
#
# Оба грузят один и тот же kernel ELF; маркер режима установщика лежит в
# /etc/installer на installer.img (см. tools/mkfs.py --installer).
###############################################################################
STRIPPED="target/vitamin_os26.stripped"

echo ""
echo "Stripping kernel for the installer image: $STRIPPED"
strip -o "$STRIPPED" "$KERNEL_ELF"

build_iso() {
    local iso="$1" cfg="$2"
    rm -rf "$ISO_DIR"
    mkdir -p "$ISO_DIR/boot/grub"
    cp "$KERNEL_ELF" "$ISO_DIR/boot/vitamin_os26.elf"
    cp "$cfg" "$ISO_DIR/boot/grub/grub.cfg"
    grub-mkrescue -o "$iso" "$ISO_DIR" > /dev/null 2>&1
    rm -rf "$ISO_DIR"
    echo "  $iso"
}

echo "Building GRUB ISOs..."
build_iso "$ISO_LIVE" grub.cfg
build_iso "$ISO_INSTALLER" grub-installer.cfg
cp "$ISO_LIVE" "$ISO"

###############################################################################
# 6.5. Disk images.
# os.img        - рабочая (live) VITAFS 8 МиБ с /bin, ядро не хранится.
# installer.img - установочная VITAFS 16 МиБ: /bin + /boot/vitamin_os26.elf
#                 + маркер /etc/installer.
###############################################################################
echo ""
echo "Creating disk image: $IMG (VITAFS 8M, seeded with /bin programs)..."
python3 tools/mkfs.py "$IMG" "$PROGRAM_LIST"

echo "Creating installer image: $INST_IMG (VITAFS 16M, kernel + marker)..."
python3 tools/mkfs.py "$INST_IMG" "$PROGRAM_LIST" \
    --size 16777216 --kernel "$STRIPPED" --installer

echo ""
echo "================================="
echo "Build SUCCESS!"
echo "Live ISO:      $ISO_LIVE"
echo "Installer ISO: $ISO_INSTALLER"
echo "Disk (live):   $IMG"
echo "Disk (inst):   $INST_IMG"
echo "Run live: ./scripts/run.sh"
echo "Run installer: ./scripts/run-installer.sh"
echo "Run on disk: ./scripts/run-vdisk.sh"
echo "================================="
