#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
uint32_t kernel_get_fw_version(void);
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t handle);
int kernel_dynlib_handle(pid_t pid, const char *basename, uint32_t *handle);
intptr_t kernel_dynlib_dlsym(pid_t pid, uint32_t handle, const char *symbol);
intptr_t kernel_get_proc(pid_t pid);
int32_t kernel_copyout(intptr_t address, void *out, size_t n);
int kernel_proc_copyin(pid_t pid, const void *data, intptr_t address, size_t n);
int kernel_proc_copyout(pid_t pid, intptr_t address, void *out, size_t n);
int kernel_get_vmem_protection(pid_t pid, intptr_t address, size_t n);
int kernel_mprotect(pid_t pid, intptr_t address, size_t n, int protection);
