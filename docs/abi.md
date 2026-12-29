# ABI VitaminOS26: ELF, syscalls и файловые дескрипторы

## Запуск программ

Программа — статический ELF64 `ET_EXEC` для x86-64. Ядро (`src/elf.rs`) маппит
сегменты `PT_LOAD` по `p_vaddr` и передаёт управление по `e_entry`. Точка входа
любого бинарника — `_vstart` из `programs/common/crt0.S`:

- ядро (`paging::setup_user_stack`) кладёт на стек стандартный SysV-блок
  `argc, argv[], NULL, envp NULL, auxv {AT_VITA_VGA, offset}, {AT_NULL, 0}`;
- `_vstart` находит `AT_VITA_VGA`, вызывает `_start(argc, argv, vga_offset)`;
- после возврата из `_start` crt0 вызывает `syscall exit(code, row, col)`.
  Код возврата и позиция курсора хранятся в `.data` образа (`vita_exit_*`).

Легаси-загрузки «сырого» бинарника с первого байта и exit-стаба по
фиксированному адресу больше нет.

## Syscall ABI

Вход в ядро — инструкция `syscall` (EFER.SCE + LSTAR/STAR/SFMASK настраиваются
в `src/interrupts.rs`). Никаких таблиц указателей и машинных трамплинов в
низкой памяти нет: обёртки `programs/common/syscall.h` встраивают `syscall`
прямо в программу.

    rax = номер вызова
    rdi, rsi, rdx, r10, r8, r9 = аргументы 1..6
    rax = результат

`rcx` и `r11` — как в обычном x86-64 `syscall`, ядро их не сохраняет.
Кадр прерывания/возврата совпадает с планировщиком (`src/syscall.rs`),
переключение задач работает и из syscall-пути.

## Файалы и дескрипторы

Данные файлов читаются и пишутся только через дескрипторы:

- `SYS_OPEN(path, flags)` → fd (≥3) / `-1` / `-2` (permission denied);
- `SYS_READ(fd, buf, len)`, `SYS_WRITE(fd, buf, len)`;
- `SYS_SEEK(fd, off, whence)`, `SYS_CLOSE(fd)`, `SYS_STAT(path, buf)`.

Старые path-сисколы `SYS_VFS_WRITE/READ/APPEND` и `FS_OP_READ/WRITE/APPEND/
READ_AT` удалены. Утилиты метаданных (`LS`, `MK/`RM`, `COPY`, `MOVE`, `FIND`,
`CHMOD`, `CHOWN`, `SYMLINK`) по-прежнему доступны через `SYS_FS`.
Пользовательские хелперы `abi_vfs_read/write/append/read_at` реализованы
поверх `open/read/write/seek/close`.

## Проверка указателей

Все syscall-хендлеры проверяют пользовательские диапазоны **до** чтения,
записи, аллокаций и изменения состояния. Для этого используются
`user_range_ok/user_range_w` (`src/paging.rs`, с проверкой переполнения и
прав страниц) и центральные `copy_from_user`/`copy_to_user`/`read_user_str`.
Низкие страницы ниже `0x5000` из user-указателей запрещены.

Общая память графической подсистемы (кадровый буфер, таблица окон, состояние
мыши/UI в `programs/common/gfx.h`) остаётся явным разделяемым окном,
отображённым в адресное пространство клиентов; это не часть syscall-ABI.
