/**
 * @file syscalls.c
 * @brief Minimal newlib syscalls for STM32F4 CAN loopback (USART6 + SWV ITM).
 */

#include "stm32f4xx.h"
#include <errno.h>
#include <sys/stat.h>

extern void F4ConsoleWrite(const char* ptr, int len);

int _write(int file, char* ptr, int len)
{
    (void)file;
    F4ConsoleWrite(ptr, len);
    return len;
}

int _read(int file, char* ptr, int len)          { (void)file; (void)ptr; (void)len; errno = ENOSYS; return -1; }
int _open(const char* name, int flags, int mode) { (void)name; (void)flags; (void)mode; errno = ENOSYS; return -1; }
int _close(int file)                             { (void)file; return -1; }
int _lseek(int file, int ptr, int dir)           { (void)file; (void)ptr; (void)dir; return 0; }
int _isatty(int file)                            { (void)file; return 1; }
int _getpid(void)                                { return 1; }
int _kill(int pid, int sig)                      { (void)pid; (void)sig; errno = EINVAL; return -1; }
int _getentropy(void* buf, size_t len)           { (void)buf; (void)len; errno = ENOSYS; return -1; }

int _fstat(int file, struct stat* st)
{
    (void)file;
    st->st_mode = S_IFCHR;
    return 0;
}
