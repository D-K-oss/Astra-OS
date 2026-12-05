/* ============================================================================
 * syscall.h -- System call interface
 *
 * User-mode programs invoke system calls via INT 0x80.
 * Syscall number in RAX, arguments in RDI, RSI, RDX.
 * Return value in RAX.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

struct task;   /* sched/task.h -- only the test-flavor decls below need it */

/* Syscall numbers */
#define SYS_WRITE    1   /* sys_write(fd, buf, len) → bytes written */
#define SYS_READ     2   /* sys_read(fd, buf, len)  → bytes read */
#define SYS_EXIT     3   /* sys_exit(code)           → no return */
#define SYS_YIELD    4   /* sys_yield()              → 0 */
#define SYS_FORK     5   /* sys_fork()               → child PID / 0 */
#define SYS_EXEC     6   /* sys_exec(path, argv, envp) → 0 / -1 */
#define SYS_WAITPID  7   /* sys_waitpid(child_pid)   → exit status */
#define SYS_READFILE 8   /* sys_readfile(name, buf, bufsize) → bytes read */
#define SYS_READDIR  9   /* sys_readdir(name_buf, bufsize, index) → 0=ok / -1 */
#define SYS_GETPROCS 10  /* sys_getprocs(buf, bufsize) → num processes */
#define SYS_KILL     11  /* sys_kill(pid)             → 0 / -1 */
#define SYS_UPTIME   12  /* sys_uptime()              → seconds */
#define SYS_REBOOT   13  /* sys_reboot()              → no return */
#define SYS_SHUTDOWN 14  /* sys_shutdown()             → no return */
#define SYS_PING     15  /* sys_ping(ip_addr)           → 0 / -1 */
#define SYS_NETINFO  16  /* sys_netinfo(buf, size)       → 0 */
#define SYS_LOG      17  /* sys_log(level, msg, len)     → 0 / -1 */
#define SYS_GETPID   18  /* sys_getpid()                  → current task PID */
#define SYS_SETPGID  19  /* sys_setpgid(pid, pgid)        → 0 / -errno */
#define SYS_GETPGID  20  /* sys_getpgid(pid)              → pgid / -errno */
#define SYS_SETSID   21  /* sys_setsid()                  → new sid / -errno */
#define SYS_GETSID   22  /* sys_getsid(pid)               → sid / -errno */
#define SYS_GETPGRP  23  /* sys_getpgrp()                 → caller pgid */
#define SYS_TCSETPGRP 24 /* sys_tcsetpgrp(pgid)           → 0 / -errno */
#define SYS_TCGETPGRP 25 /* sys_tcgetpgrp()               → fg pgid / -errno */
#define SYS_GENCONSOLECTRL 26 /* GenerateConsoleCtrlEvent(event, pgid) → 1 / 0 */
#define SYS_PIPE     33  /* sys_pipe(fds)                → 0 / -1 */
#define SYS_SIGNAL   34  /* sys_signal(sig, handler)      → old handler */
#define SYS_SHMEM_CREATE 35 /* sys_shmem_create(name, size) → id / -1 */
#define SYS_SHMEM_MAP    36 /* sys_shmem_map(id)            → ptr / 0 */
#define SYS_MMAP         37 /* sys_mmap(addr, len, prot, flags, fd, off) → ptr */
#define SYS_MUNMAP       38 /* sys_munmap(addr, len)         → 0 / -1 */
#define SYS_OPENFILE     39 /* sys_openfile(path, access)    → HANDLE / -1 */
#define SYS_CLOSEHANDLE  40 /* sys_closehandle(handle)       → 0 / -1 */
#define SYS_READHANDLE   41 /* sys_readhandle(handle, buf, size) → bytes / -1 */
#define SYS_OPENDIROBJ   42 /* NtOpenDirectoryObject(name, access, &handle) → 0 / -1 */
#define SYS_QUERYDIROBJ  43 /* NtQueryDirectoryObject(handle, buf, count, &ctx, &ret) → 0 / -1 */
#define SYS_FAULT_INJECT 44 /* sys_fault_inject(kind, countdown) → 0 / -1
                             * (test=1 gated, self-pid scoped) -- see the
                             * user-mode fault-injection bridge section in
                             * the user-mode test framework TODO
                             * KERNEL_TESTS-gated: the handler exists only in
                             * the test flavor; `make KERNEL_TESTS=off` drops
                             * it and syscall 44 returns -1 as an unknown
                             * syscall. The NUMBER stays reserved in both
                             * flavors (ABI promise + IMPOSSIBLE_OS_ABI_HASH
                             * input), so the fingerprint does not differ. */
#define SYS_WRITEHANDLE  45 /* sys_writehandle(handle, buf, size) → bytes / -1
                             * mirror of SYS_READHANDLE; routes through
                             * ob_file_write() so pipe write-ends and future
                             * file write paths go through the OB handle
                             * table like their read siblings. */
#define SYS_UNMAPVIEW    46 /* sys_unmapview(addr) → 0 / -1
                             * Drops the section view + ObReferenceObject pin
                             * that SYS_SHMEM_MAP took. Without this,
                             * task_cleanup leaves mapped sections pinned
                             * until reboot because handle_table destroy
                             * does NOT walk section views. Mirror of
                             * NtUnmapViewOfSection on the INT 0x80 path. */
#define SYS_MPROTECT     47 /* sys_mprotect(addr, len, prot) → 0 / -errno
                             * Change protection on a region of virtual memory.
                             * Mirrors NtProtectVirtualMemory on the INT 0x80 path. */
#define SYS_TEST_REPORT  48 /* sys_test_report(passed, failed, skipped) -> 0 / -1
                             * Ring-3 harness self-report: the assertion and
                             * skip-block statistics a test binary accumulated,
                             * submitted ONCE from UTEST_END before the binary
                             * returns. The launcher reads the record off the
                             * child's TCB after it dies, so a binary that
                             * skipped a sub-test is no longer indistinguishable
                             * from one that ran every case: an exit code
                             * carries two outcomes and honest reporting needs
                             * three. FAIL-CLOSED, because every count here is
                             * ring-3 supplied. A second call, a count above
                             * TASK_UTEST_REPORT_MAX, or counts that contradict
                             * the exit status mark the record INVALID and the
                             * launcher escalates that binary to FAIL. A binary
                             * that never calls it stays on the legacy
                             * exit-code-only path (state NONE).
                             * KERNEL_TESTS-gated exactly like SYS_FAULT_INJECT:
                             * the NUMBER stays reserved in both flavors (ABI
                             * promise + IMPOSSIBLE_OS_ABI_HASH input) but the
                             * release flavor drops the case, so syscall 48
                             * returns -1 as an unknown syscall. */
#define SYS_ABI_HANDSHAKE 49 /* sys_abi_handshake() -> IMPOSSIBLE_OS_ABI_HASH
                              * Returns the kernel's 64-bit ABI fingerprint
                              * FNV-1a over the SYS_ SSDT_ TEB KUSD layout.
                              * User crt0 compares the returned value against
                              * the hash it was compiled with; mismatch means
                              * EX_ABI_MISMATCH=0x42 abort BEFORE any other
                              * syscall with corrupted semantics. Section 17
                              * drift generator guarantees the values match
                              * at build time; this is the runtime gate. */

#ifdef KERNEL_TESTS
/* Test-flavor only: the SYS_FAULT_INJECT dispatch behind syscall 44, exposed
 * non-static so kernel unit tests can drive the gate logic directly. Declared
 * here rather than privately in each consumer so a signature change is caught
 * by the compiler instead of linking under an incompatible calling contract. */
int64_t sys_fault_inject_dispatch(uint32_t kind, uint32_t countdown);

/* Test-flavor only: the SYS_TEST_REPORT dispatch behind syscall 48, exposed
 * non-static for the same reason -- kernel unit tests drive the validation
 * ladder (double call, over-cap counts) directly against a scratch TCB
 * instead of spawning a ring-3 binary, which the test policy forbids. */
int64_t sys_test_report_dispatch(struct task *t, uint64_t passed,
                                 uint64_t failed, uint64_t skipped);
#endif /* KERNEL_TESTS */

/* ---- SYS_FAULT_INJECT subcommand selectors ----
 * All fault-injection countdowns are per-CPU + task-filtered. The
 * `countdown` argument is the N-th call to fail (N=1 => next call).
 * `pmm_fail_next` variants reuse the existing kernel-test-harness fault
 * injection APIs; the user-mode bridge just forwards the countdown +
 * the caller's own PID as the task filter so a test can only DoS
 * itself. */
#define FAULT_KMALLOC_NEXT       1  /* arg2 ignored; fail next kmalloc      */
#define FAULT_KMALLOC_COUNTDOWN  2  /* arg2 = N; fail the N-th kmalloc      */
#define FAULT_PMM_NEXT           3  /* fail next pmm_alloc_frame            */
#define FAULT_VMM_MAP_NEXT       4  /* fail next vmm_map_page               */
#define FAULT_COPY_USER_NEXT     5  /* fail next copy_from_user/to_user     */
#define FAULT_CLEAR_ALL          6  /* disarm every countdown + filter      */
#define FAULT_PMM_COUNTDOWN      7  /* arg2 = N; fail the N-th pmm_alloc    */
#define FAULT_VMM_MAP_COUNTDOWN  8  /* arg2 = N; fail the N-th vmm_map_page */
#define FAULT_COPY_USER_COUNTDOWN 9 /* arg2 = N; fail the N-th copy_user    */

/* ---- SYS_MPROTECT protection flags (match PAGE_* from ntstatus.h) ----
 * These are the legacy INT 0x80 protection flags, kept in sync with
 * the NT PAGE_* constants used by NtProtectVirtualMemory. */
#define SYS_PROT_NONE       0x01  /* PAGE_NOACCESS */
#define SYS_PROT_READ       0x02  /* PAGE_READONLY */
#define SYS_PROT_WRITE      0x04  /* PAGE_READWRITE */
#define SYS_PROT_EXEC       0x10  /* PAGE_EXECUTE */
#define SYS_PROT_EXEC_READ  0x20  /* PAGE_EXECUTE_READ */
#define SYS_PROT_EXEC_WRITE 0x40  /* PAGE_EXECUTE_READWRITE */
#define SYS_PROT_NOCACHE    0x200 /* PAGE_NOCACHE */
#define SYS_PROT_WRITECOMBINE 0x400 /* PAGE_WRITECOMBINE */

/* Forward declaration for the mprotect handler */
NTSTATUS sys_mprotect(uint64_t addr, uint64_t len, uint32_t prot, uint64_t *bytes_out);
