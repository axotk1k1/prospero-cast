#pragma once
#include <stddef.h>
#define CTL_KERN 1
#define KERN_PROC 14
#define KERN_PROC_PROC 8
int sysctl(const int *mib, unsigned count, void *old, size_t *size, const void *new_value, size_t new_size);
