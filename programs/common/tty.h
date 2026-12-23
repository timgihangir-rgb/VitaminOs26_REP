/* programs/common/tty.h — ABI TTY-канала между /bin/term и ядром. */

#ifndef VITA_TTY_H
#define VITA_TTY_H

#define TTY_NONE 0xFFFFu

#define TTY_ECHO   1u
#define TTY_ICANON 2u
#define TTY_ISIG   4u
#define TTY_ONLCR  8u

#define TTY_IOCTL_SET_WINSIZE 1
#define TTY_IOCTL_GET_WINSIZE 2
#define TTY_IOCTL_GET_FLAGS   3
#define TTY_IOCTL_SET_FLAGS   4

#define TTY_POLL_OUT  1u
#define TTY_POLL_IN   2u
#define TTY_POLL_HUP  4u
#define TTY_POLL_ERR  8u

#define REAP_PTR       0x7960
#define READ_PTR       0x7968
#define WRITE_PTR      0x7970
#define TTY_OPEN_PTR   0x7978
#define TTY_CLOSE_PTR  0x7980
#define TTY_POLL_PTR   0x7988
#define TTY_READ_PTR   0x7990
#define TTY_WRITE_PTR  0x7998
#define TTY_IOCTL_PTR  0x79A0

typedef long (*fn_read)(int, void *, unsigned int);
typedef long (*fn_write)(int, const void *, unsigned int);
typedef int (*fn_tty_open)(void);
typedef int (*fn_tty_close)(int);
typedef int (*fn_tty_poll)(int);
typedef int (*fn_tty_read)(int, void *, unsigned int);
typedef int (*fn_tty_write)(int, const void *, unsigned int);
typedef long (*fn_tty_ioctl)(int, int, unsigned long);

#define abi_read(fd, b, l)       ((*(volatile fn_read *)READ_PTR)((fd), (b), (l)))
#define abi_write(fd, b, l)      ((*(volatile fn_write *)WRITE_PTR)((fd), (b), (l)))
#define abi_tty_open()           ((*(volatile fn_tty_open *)TTY_OPEN_PTR)())
#define abi_tty_close(id)        ((*(volatile fn_tty_close *)TTY_CLOSE_PTR)((id)))
#define abi_tty_poll(id)         ((*(volatile fn_tty_poll *)TTY_POLL_PTR)((id)))
#define abi_tty_read(id, b, l)   ((*(volatile fn_tty_read *)TTY_READ_PTR)((id), (b), (l)))
#define abi_tty_write(id, b, l)  ((*(volatile fn_tty_write *)TTY_WRITE_PTR)((id), (b), (l)))
#define abi_tty_ioctl(id, c, a)  ((*(volatile fn_tty_ioctl *)TTY_IOCTL_PTR)((id), (c), (a)))

#endif /* VITA_TTY_H */
