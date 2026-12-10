/* ============================================================================
 * syscall.h -- System call interface (INT 0x80 numbers + dispatcher)
 *
 * This header provides the SYS_* syscall number constants for the INT 0x80
 * fast path and the syscall_dispatch() prototype. The individual syscall
 * implementations in src/kernel/sched/syscall.c are static and return
 * NTSTATUS (int32_t); their prototypes are intentionally omitted here to
 * avoid return-type mismatches (NTSTATUS vs int64_t) when this header is
 * included by syscall.c. The single exported symbol is syscall_dispatch().
 * ============================================================================ */
#pragma once
#include "kernel/types.h"
struct task;
struct interrupt_frame;
#define SYS_WRITE 1
#define SYS_READ 2
#define SYS_EXIT 3
#define SYS_YIELD 4
#define SYS_FORK 5
#define SYS_EXEC 6
#define SYS_WAITPID 7
#define SYS_READFILE 8
#define SYS_READDIR 9
#define SYS_GETPROCS 10
#define SYS_KILL 11
#define SYS_UPTIME 12
#define SYS_REBOOT 13
#define SYS_SHUTDOWN 14
#define SYS_PING 15
#define SYS_NETINFO 16
#define SYS_LOG 17
#define SYS_GETPID 18
#define SYS_SETPGID 19
#define SYS_GETPGID 20
#define SYS_SETSID 21
#define SYS_GETSID 22
#define SYS_GETPGRP 23
#define SYS_TCSETPGRP 24
#define SYS_TCGETPGRP 25
#define SYS_GENCONSOLECTRL 26
#define SYS_PIPE 33
#define SYS_SIGNAL 34
#define SYS_SHMEM_CREATE 35
#define SYS_SHMEM_MAP 36
#define SYS_MMAP 37
#define SYS_MUNMAP 38
#define SYS_OPENFILE 39
#define SYS_CLOSEHANDLE 40
#define SYS_READHANDLE 41
#define SYS_OPENDIROBJ 42
#define SYS_QUERYDIROBJ 43
#define SYS_FAULT_INJECT 44
#define SYS_WRITEHANDLE 45
#define SYS_UNMAPVIEW 46
#define SYS_MPROTECT 47
#define SYS_TEST_REPORT 48
#define SYS_ABI_HANDSHAKE 49
#define SYS_PROT_NONE 0x01
#define SYS_PROT_READ 0x02
#define SYS_PROT_WRITE 0x04
#define SYS_PROT_EXEC 0x10
#define SYS_PROT_EXEC_READ 0x20
#define SYS_PROT_EXEC_READWRITE 0x40
#define SYS_PROT_NOCACHE 0x200
#define SYS_PROT_WRITECOMBINE 0x400
#ifdef KERNEL_TESTS
int64_t sys_fault_inject_dispatch(uint32_t kind, uint32_t countdown);
int64_t sys_test_report_dispatch(struct task *t, uint64_t passed,
                                 uint64_t failed, uint64_t skipped);
#endif
#define FAULT_KMALLOC_NEXT 1
#define FAULT_KMALLOC_COUNTDOWN 2
#define FAULT_PMM_NEXT 3
#define FAULT_VMM_MAP_NEXT 4
#define FAULT_VMM_MAP_COUNTDOWN 5
#define FAULT_VMM_UNMAP_NEXT 6
#define FAULT_VMM_UNMAP_COUNTDOWN 7
#define FAULT_PAGE_FAULT_NEXT 8
#define FAULT_PAGE_FAULT_COUNTDOWN 9
#define FAULT_KMALLOC_SITE 8
#define FAULT_PMM_SITE 9
#define FAULT_SITE_QUERY 10
#define FAULT_ALLOC_KMALLOC 1
#define FAULT_ALLOC_PMM 2
#define FAULT_SITE_NONE 0
#define FAULT_SITE_EXEC_ARGV_TABLE 1
#define FAULT_SITE_EXEC_PRIVATE_FRAMES 2
#define FAULT_SITE_PEB_FRAMES 3
#define FAULT_SITE_FORK_CHILD_PML4 4
#define FAULT_SITE_MAX 4
uint64_t syscall_dispatch(struct interrupt_frame *frame);
