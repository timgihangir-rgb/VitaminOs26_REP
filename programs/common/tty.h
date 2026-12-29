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

#include "syscall.h"

static inline long abi_read(int fd, void *b, unsigned int l)
{
    return vita_syscall3(VITA_SYS_READ, fd, (long)b, (long)l);
}
static inline long abi_write(int fd, const void *b, unsigned int l)
{
    return vita_syscall3(VITA_SYS_WRITE, fd, (long)b, (long)l);
}
static inline int abi_tty_open(void)
{
    return (int)vita_syscall0(VITA_SYS_TTY_OPEN);
}
static inline int abi_tty_close(int id)
{
    return (int)vita_syscall1(VITA_SYS_TTY_CLOSE, id);
}
static inline int abi_tty_poll(int id)
{
    return (int)vita_syscall1(VITA_SYS_TTY_POLL, id);
}
static inline int abi_tty_read(int id, void *b, unsigned int l)
{
    return (int)vita_syscall3(VITA_SYS_TTY_READ, id, (long)b, (long)l);
}
static inline int abi_tty_write(int id, const void *b, unsigned int l)
{
    return (int)vita_syscall3(VITA_SYS_TTY_WRITE, id, (long)b, (long)l);
}
static inline long abi_tty_ioctl(int id, int c, unsigned long a)
{
    return vita_syscall3(VITA_SYS_TTY_IOCTL, id, c, (long)a);
}

#endif /* VITA_TTY_H */
