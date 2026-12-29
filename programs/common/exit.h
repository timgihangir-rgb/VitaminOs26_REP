/* programs/common/exit.h — код возврата и позиция курсора после программы.
 *
 * Переменные живут в .data каждого ELF-образа (их заводит crt0.S) и после
 * возврата из `_start` передаются ядру syscall-ом exit(code, row, col).
 * Никаких фиксированных адресов 0x708C/0x7090/0x7098 больше нет.
 */
#ifndef VITA_EXIT_H
#define VITA_EXIT_H

extern volatile int vita_exit_row;
extern volatile int vita_exit_col;
extern volatile int vita_exit_code;

#define EXIT_ROW_P  ((unsigned long)&vita_exit_row)
#define EXIT_COL_P  ((unsigned long)&vita_exit_col)
#define EXIT_CODE_P ((unsigned long)&vita_exit_code)

#endif /* VITA_EXIT_H */
