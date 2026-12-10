/* ============================================================================
 * syscall.h -- System call interface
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
int64_t syscall_dispatch(struct interrupt_frame *frame);
int64_t sys_write(uint64_t fd, uint64_t buf, uint64_t len);
int64_t sys_read(uint64_t fd, uint64_t buf, uint64_t len);
void sys_exit(uint64_t code);
int64_t sys_readfile(uint64_t name_ptr, uint64_t buf_ptr, uint64_t buf_size);
int64_t sys_readdir(uint64_t name_buf, uint64_t bufsize, uint64_t index);
int64_t sys_getprocs(uint64_t buf, uint64_t bufsize);
int64_t sys_kill(uint64_t pid);
int64_t sys_uptime(void);
void sys_reboot(void);
void sys_shutdown(void);
int64_t sys_ping(uint64_t ip_addr);
int64_t sys_netinfo(uint64_t buf, uint64_t size);
int64_t sys_log(uint64_t level, uint64_t msg, uint64_t len);
int64_t sys_getpid(void);
int64_t sys_setpgid(uint64_t pid, uint64_t pgid);
int64_t sys_getpgid(uint64_t pid);
int64_t sys_setsid(void);
int64_t sys_getsid(uint64_t pid);
int64_t sys_getpgrp(void);
int64_t sys_tcsetpgrp(uint64_t pgid);
int64_t sys_tcgetpgrp(void);
int64_t sys_genconsolectrl(uint64_t event, uint64_t pgid);
int64_t sys_pipe(uint64_t fds);
int64_t sys_signal(uint64_t sig, uint64_t handler);
int64_t sys_shmem_create(uint64_t name, uint64_t size);
int64_t sys_shmem_map(uint64_t id);
int64_t sys_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                 uint64_t fd, uint64_t off);
int64_t sys_munmap(uint64_t addr, uint64_t len);
int64_t sys_openfile(uint64_t path, uint64_t access);
int64_t sys_closehandle(uint64_t handle);
int64_t sys_readhandle(uint64_t handle, uint64_t buf, uint64_t size);
int64_t sys_opendirobj(uint64_t name, uint64_t access, uint64_t handle_ptr);
int64_t sys_querydirobj(uint64_t handle, uint64_t buf, uint64_t count,
                        uint64_t ctx_ptr, uint64_t ret_ptr);
int64_t sys_writehandle(uint64_t handle, uint64_t buf, uint64_t size);
int64_t sys_unmapview(uint64_t addr);
int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot);
int64_t sys_test_report(uint64_t passed, uint64_t failed, uint64_t skipped);
int64_t sys_abi_handshake(void);
