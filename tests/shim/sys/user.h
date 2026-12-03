#pragma once
/* Host stand-ins for the console's headers, for tests/watch_sim.c only. */
#include <stdint.h>
struct kinfo_vmentry { int kve_structsize; uint64_t kve_start, kve_end; int kve_protection; };
struct kinfo_proc { int ki_structsize; int ki_pid; char ki_comm[20], ki_tdname[20]; int ki_flag; char ki_stat; };
