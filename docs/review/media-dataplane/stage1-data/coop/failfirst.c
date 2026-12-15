#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/syscall.h>
static int tries;
long syscall(long n, ...)
{
	va_list ap;
	unsigned long a[6];
	int i;
	long (*real)(long, ...);
	va_start(ap, n);
	for (i = 0; i < 6; i++) a[i] = va_arg(ap, unsigned long);
	va_end(ap);
	if (n == __NR_io_uring_setup && tries++ == 0) {
		errno = EINVAL;
		return -1;
	}
	real = (long (*)(long, ...)) dlsym(RTLD_NEXT, "syscall");
	return real(n, a[0], a[1], a[2], a[3], a[4], a[5]);
}
