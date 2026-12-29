use std::path::{Path, PathBuf};
use std::process::Command;

/// Собирает один исходник nasm в объект нужного формата.
fn nasm(src: &Path, format: &str, out: &Path, include_dir: &Path) {
    let status = Command::new("nasm")
        .arg("-I")
        .arg(include_dir)
        .args(["-f", format, &src.to_string_lossy(), "-o"])
        .arg(out)
        .status()
        .expect("nasm not found; install nasm (apt install nasm)");
    assert!(status.success(), "nasm failed on {}", src.display());
}

fn main() {
    let out_dir = PathBuf::from(std::env::var("OUT_DIR").unwrap());

    // Загрузчик ядра: 32-битный трамполин, который GRUB поднимает в 64-битный
    // режим. Формат elf64 - его нужно линковать с Rust-объектами.
    nasm(
        Path::new("src/boot.asm"),
        "elf64",
        &out_dir.join("boot.o"),
        Path::new("src"),
    );

    // Трамплин secondary CPU: реальный режим -> long mode, формат bin;
    // встраивается в ядро через include_bytes и копируется в 0x6000.
    nasm(
        Path::new("src/aptramp.asm"),
        "bin",
        &out_dir.join("aptramp.bin"),
        Path::new("src"),
    );
    let tramp = std::fs::metadata(out_dir.join("aptramp.bin"))
        .expect("aptramp.bin missing")
        .len();
    assert!(
        tramp <= 4096,
        "aptramp.bin must fit in one page, got {} bytes",
        tramp
    );

    // Собственный загрузчик установленной системы. Две стадии, обе в
    // реальном режиме, формат bin: их не с чем линковать, они идут на диск
    // как есть. stage1 обязан быть ровно 512 байт - это MBR целиком.
    let bootldr = Path::new("src/bootldr");
    nasm(
        &bootldr.join("stage1.asm"),
        "bin",
        &out_dir.join("stage1.bin"),
        bootldr,
    );
    nasm(
        &bootldr.join("stage2.asm"),
        "bin",
        &out_dir.join("stage2.bin"),
        bootldr,
    );

    // Проверяем размеры на этапе сборки, а не в рантайме установщика:
    // stage1 не влезает в MBR - это тихо ломает загрузку у клиента.
    let stage1 = std::fs::metadata(out_dir.join("stage1.bin"))
        .expect("stage1.bin missing")
        .len();
    assert!(
        stage1 == 512,
        "stage1 must be exactly 512 bytes (MBR), got {}",
        stage1
    );
    let stage2 = std::fs::metadata(out_dir.join("stage2.bin"))
        .expect("stage2.bin missing")
        .len();
    assert!(
        stage2 <= 16 * 512,
        "stage2 must fit in STAGE2_SECTORS=16 sectors, got {} bytes",
        stage2
    );

    // Встроенная копия /bin/sh: нужна, когда система стартует с пустого
    // диска (ФС только что отформатирована, /bin пуст), но шелл всё равно
    // должен работать в ring 3. Собираем тем же способом, что и программы в
    // scripts/build.sh (без SSE, статический ET_EXEC на 0x400000).
    let sh_obj = out_dir.join("sh.o");
    let crt0_obj = out_dir.join("crt0.o");
    let sh_elf = out_dir.join("sh.elf");
    let sh_ld = out_dir.join("sh.ld");
    std::fs::write(
        &sh_ld,
        "PHDRS { all PT_LOAD FLAGS(7); }\n\
         SECTIONS {\n\
             . = 0x400000;\n\
             .text : { *(.text._vstart) *(.text._start) *(.text) *(.text.*) } :all\n\
             .rodata : { *(.rodata) *(.rodata.*) } :all\n\
             .data : { *(.data) *(.data.*) *(.got) *(.got.*) } :all\n\
             .bss : { *(.bss) *(.bss.*) *(COMMON) } :all\n\
             /DISCARD/ : { *(.eh_frame) *(.comment) *(.note.*) }\n\
         }\n",
    )
    .expect("write sh ld script");
    let status = Command::new("gcc")
        .args(["-m64", "-c", "programs/common/crt0.S", "-o"])
        .arg(&crt0_obj)
        .status()
        .expect("gcc not found; install gcc for crt0");
    assert!(status.success(), "gcc failed on programs/common/crt0.S");
    let status = Command::new("gcc")
        .args([
            "-std=gnu11",
            "-m64",
            "-O2",
            "-mno-sse",
            "-mno-sse2",
            "-mno-mmx",
            "-mno-avx",
            "-nostdlib",
            "-ffreestanding",
            "-fno-stack-protector",
            "-fno-pic",
            "-mno-red-zone",
            "-c",
            "programs/sh/main.c",
            "-o",
        ])
        .arg(&sh_obj)
        .status()
        .expect("gcc not found; install gcc for /bin/sh fallback");
    assert!(status.success(), "gcc failed on programs/sh/main.c");
    let status = Command::new("ld")
        .args(["-nostdlib", "-s", "-T"])
        .arg(&sh_ld)
        .arg("-e")
        .arg("_vstart")
        .arg("-o")
        .arg(&sh_elf)
        .arg(&crt0_obj)
        .arg(&sh_obj)
        .status()
        .expect("ld not found");
    assert!(status.success(), "ld failed on sh.o");
    println!("cargo:rerun-if-changed=programs/sh/main.c");
    println!("cargo:rerun-if-changed=programs/common/vitauser.h");
    println!("cargo:rerun-if-changed=programs/common/tty.h");
    println!("cargo:rerun-if-changed=programs/common/syscall.h");
    println!("cargo:rerun-if-changed=programs/common/exit.h");
    println!("cargo:rerun-if-changed=programs/common/crt0.S");

    let archive = out_dir.join("libboot.a");
    let status = Command::new("ar")
        .args(["crs", &archive.to_string_lossy()])
        .arg(out_dir.join("boot.o"))
        .status()
        .expect("ar not found");
    assert!(status.success(), "ar failed");

    println!("cargo:rustc-link-search=native={}", out_dir.display());
    println!("cargo:rustc-link-lib=static=boot");
    println!("cargo:rerun-if-changed=src/boot.asm");
    println!("cargo:rerun-if-changed=src/aptramp.asm");
    println!("cargo:rerun-if-changed=src/bootldr/stage1.asm");
    println!("cargo:rerun-if-changed=src/bootldr/stage2.asm");
    println!("cargo:rerun-if-changed=src/bootldr/layout.inc");
    println!("cargo:rerun-if-changed=src/bootldr/print.inc");
    println!("cargo:rerun-if-changed=src/bootldr/print32.inc");
    println!("cargo:rerun-if-changed=config/vita.conf");
    println!("cargo:rerun-if-changed=linker.ld");
}