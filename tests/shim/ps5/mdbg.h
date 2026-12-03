#include <stdint.h>
#include <sys/types.h>
int mdbg_copyout(pid_t pid, intptr_t address, void *out, size_t n);
