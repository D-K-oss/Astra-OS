/* ============================================================================
 * syscall.c -- System call dispatcher and implementations
 *
 * Handles INT 0x80 from user-mode code.
 * Syscall number in RAX, arguments in RDI, RSI, RDX.
 * Return value placed back in frame->rax.
 * ============================================================================ */

#include "kernel/sched/syscall.h"
#include "kernel/abi_hash.h"
#include "kernel/idt.h"
#include "kernel/vectors.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/zw.h"
#include "kernel/security/privileges.h"
#include "kernel/nt/syscall_filter.h"
#include "kernel/nt/pledge.h"
#include "kernel/sched/task.h"
#include "kernel/test/test_usermode.h"
#include "kernel/env.h"
#include "kernel/sched/irql.h"
#include "kernel/smp.h"
#include "kernel/sched/irql_store.h"
#include "kernel/klog.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/drivers/serial.h"

#include "kernel/exec.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/cpu_security.h"
#include "kernel/timer.h"
#include "kernel/net/net.h"
#include "kernel/acpi.h"
#include "kernel/ipc/pipe.h"
#include "kernel/ipc/signal.h"
#include "kernel/ipc/pgroup.h"
#include "kernel/ipc/shmem.h"
#include "kernel/ob/ob_file.h"
#include "kernel/ob/ob_section.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/teb.h"
#include "kernel/boot_info.h"
#include "desktop/terminal.h"

static inline __attribute__((unused)) void outb_sc(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline __attribute__((unused)) void outw_sc(uint16_t port, uint16_t val)
{
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static char input_trygetchar(void)
{
    char c;
    c = keyboard_trygetchar();
    if (c) return c;
    c = serial_trygetchar();
    return c;
}

static NTSTATUS sys_write(uint64_t fd, uint64_t buf, uint64_t len,
                          uint64_t *bytes_out)
{
    uint64_t i;
    const char *str = (const char *)buf;

    if (fd != STDOUT_FD)
        return STATUS_INVALID_HANDLE;
    if (!str || len == 0) {
        *bytes_out = 0;
        return STATUS_SUCCESS;
    }

    {
        struct utest_capture_ctx cap_ctx;
        test_usermode_capture_start(&cap_ctx);

        for (i = 0; i < len; i++) {
            char c = str[i];
            if (c == '\0')
                break;
            if (terminal_is_open())
                terminal_putchar(c);
            if (!test_usermode_capture_byte(&cap_ctx, c))
                serial_putchar(c);
        }
        test_usermode_capture_end(&cap_ctx);
    }

    *bytes_out = i;
    return STATUS_SUCCESS;
}

static NTSTATUS sys_read(uint64_t fd, uint64_t buf, uint64_t len,
                         uint64_t *bytes_out)
{
    uint64_t i;
    char *dst = (char *)buf;
    char c;

    if (fd != STDIN_FD)
        return STATUS_INVALID_HANDLE;
    if (!dst || len == 0) {
        *bytes_out = 0;
        return STATUS_SUCCESS;
    }

    for (;;) {
        if (terminal_is_open()) {
            c = terminal_trygetchar();
        } else {
            c = input_trygetchar();
        }
        if (c != 0)
            break;
        yield();
    }
    dst[0] = c;

    for (i = 1; i < len; i++) {
        if (terminal_is_open())
            c = terminal_trygetchar();
        else
            c = input_trygetchar();
        if (c == 0)
            break;
        dst[i] = c;
    }
    *bytes_out = i;
    return STATUS_SUCCESS;
}

static void sys_exit(uint64_t code)
{
    task_exit((int32_t)code);
}

static NTSTATUS sys_readfile(uint64_t name_ptr, uint64_t buf_ptr,
                             uint64_t buf_size, uint64_t *bytes_out)
{
    const char *name = (const char *)name_ptr;
    uint8_t *buf = (uint8_t *)buf_ptr;
    struct vfs_node *root = vfs_get_drive_root('C');
    struct task *t = task_current();
    struct vfs_node *file;
    char resolved[VFS_MAX_PATH];
    uint64_t to_read;
    int opened = 0;

    if (!root || !name || !buf || buf_size == 0)
        return STATUS_INVALID_PARAMETER;

    if (pledge_check_file(t, VFS_O_READ) != STATUS_SUCCESS)
        pledge_terminate((uint32_t)SYS_READFILE);

    if (t && __atomic_load_n(&t->unveil_active, __ATOMIC_ACQUIRE)) {
        if (vfs_resolve_path("C:\\", name, resolved, sizeof(resolved)) != 0 ||
            unveil_check(t, resolved, UNVEIL_R) != STATUS_SUCCESS)
            return STATUS_ACCESS_DENIED;
        file = vfs_open(resolved, VFS_O_READ);
        opened = 1;
    } else {
        file = vfs_finddir(root, name);
    }
    if (!file)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    to_read = file->size < buf_size ? file->size : buf_size;
    if (vfs_read(file, 0, buf, to_read) != (int64_t)to_read) {
        if (opened) vfs_close(file);
        return STATUS_UNSUCCESSFUL;
    }
    if (opened) vfs_close(file);
    *bytes_out = to_read;
    return STATUS_SUCCESS;
}

static NTSTATUS sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot,
                             uint64_t *bytes_out)
{
    uint64_t size, pages, i;
    uint64_t vmm_flags;
    NTSTATUS rc;

    if (addr == 0 || len == 0)
        return STATUS_INVALID_PARAMETER;

    rc = nt_vm_check_range(addr, len, &size, &pages);
    if (!NT_SUCCESS(rc)) return rc;

    vmm_flags = 0;
    if (prot & SYS_PROT_READ) vmm_flags |= VMM_FLAG_PRESENT | VMM_FLAG_USER;
    if (prot & SYS_PROT_WRITE) vmm_flags |= VMM_FLAG_WRITABLE;
    if (!(prot & SYS_PROT_EXEC)) vmm_flags |= VMM_FLAG_NX;
    if (prot & SYS_PROT_NOCACHE) vmm_flags |= VMM_FLAG_NOCACHE;
    if (prot & SYS_PROT_WRITECOMBINE) vmm_flags |= VMM_FLAG_WRITETHROUGH;

    for (i = 0; i < pages; i++) {
        uintptr_t page_addr = addr + i * VMM_PAGE_SIZE;
        uintptr_t phys = vmm_get_physical(page_addr);
        if (phys != 0) {
            if (vmm_flags == 0)
                vmm_unmap_page(page_addr, 0);
            else
                vmm_map_page(page_addr, phys, vmm_flags);
        }
    }
    *bytes_out = size;
    return STATUS_SUCCESS;
}

int64_t syscall_dispatch(struct trap_frame *frame)
{
    uint64_t num = frame->rax;
    uint64_t a1 = frame->rdi, a2 = frame->rsi, a3 = frame->rdx;
    uint64_t a4 = frame->r10, a5 = frame->r8, a6 = frame->r9;
    int64_t ret = 0;
    uint64_t bytes_out = 0;
    NTSTATUS status = STATUS_SUCCESS;

    switch (num) {
    case SYS_WRITE:
        status = sys_write(a1, a2, a3, &bytes_out);
        ret = (int64_t)bytes_out;
        break;
    case SYS_READ:
        status = sys_read(a1, a2, a3, &bytes_out);
        ret = (int64_t)bytes_out;
        break;
    case SYS_EXIT:
        sys_exit(a1);
        __builtin_unreachable();
    case SYS_YIELD:
        yield();
        ret = 0;
        break;
    case SYS_FORK:
        ret = (int64_t)sys_fork();
        break;
    case SYS_EXEC:
        ret = sys_exec((const char *)a1, (char *const *)a2, (char *const *)a3);
        break;
    case SYS_WAITPID:
        ret = sys_waitpid((int32_t)a1, (int32_t *)a2, (int32_t)a3);
        break;
    case SYS_READFILE:
        status = sys_readfile(a1, a2, a3, &bytes_out);
        ret = (int64_t)bytes_out;
        break;
    case SYS_READDIR:
        ret = sys_readdir((char *)a1, a2, a3);
        break;
    case SYS_GETPROCS:
        ret = sys_getprocs((struct task_info *)a1, a2);
        break;
    case SYS_KILL:
        status = sys_kill((int32_t)a1);
        ret = (int64_t)status;
        break;
    case SYS_UPTIME:
        ret = (int64_t)sys_uptime();
        break;
    case SYS_REBOOT:
        sys_reboot();
        __builtin_unreachable();
    case SYS_SHUTDOWN:
        sys_shutdown();
        __builtin_unreachable();
    case SYS_PING:
        ret = sys_ping(a1);
        break;
    case SYS_NETINFO:
        ret = sys_netinfo((struct net_info *)a1, a2);
        break;
    case SYS_LOG:
        ret = sys_log((int32_t)a1, (const char *)a2, a3);
        break;
    case SYS_GETPID:
        ret = (int64_t)sys_getpid();
        break;
    case SYS_SETPGID:
        ret = sys_setpgid((int32_t)a1, (int32_t)a2);
        break;
    case SYS_GETPGID:
        ret = sys_getpgid((int32_t)a1);
        break;
    case SYS_SETSID:
        ret = sys_setsid();
        break;
    case SYS_GETSID:
        ret = sys_getsid((int32_t)a1);
        break;
    case SYS_GETPGRP:
        ret = sys_getpgrp();
        break;
    case SYS_TCSETPGRP:
        ret = sys_tcsetpgrp((int32_t)a1);
        break;
    case SYS_TCGETPGRP:
        ret = sys_tcgetpgrp();
        break;
    case SYS_GENCONSOLECTRL:
        ret = sys_genconsolectrl((uint32_t)a1, (int32_t)a2);
        break;
    case SYS_PIPE:
        ret = sys_pipe((int32_t *)a1);
        break;
    case SYS_SIGNAL:
        ret = sys_signal((int32_t)a1, (void *)a2);
        break;
    case SYS_SHMEM_CREATE:
        ret = sys_shmem_create((const char *)a1, a2);
        break;
    case SYS_SHMEM_MAP:
        ret = sys_shmem_map((int32_t)a1);
        break;
    case SYS_MMAP:
        ret = sys_mmap(a1, a2, a3, a4, a5, a6);
        break;
    case SYS_MUNMAP:
        ret = sys_munmap(a1, a2);
        break;
    case SYS_OPENFILE:
        ret = sys_openfile((const char *)a1, (int32_t)a2);
        break;
    case SYS_CLOSEHANDLE:
        ret = sys_closehandle((int32_t)a1);
        break;
    case SYS_READHANDLE:
        ret = sys_readhandle((int32_t)a1, (void *)a2, a3);
        break;
    case SYS_OPENDIROBJ:
        ret = sys_opendirobj((const char *)a1, (int32_t)a2, (int32_t *)a3);
        break;
    case SYS_QUERYDIROBJ:
        ret = sys_querydirobj((int32_t)a1, (void *)a2, a3, (void *)a4, (void *)a5);
        break;
    case SYS_FAULT_INJECT:
        ret = sys_fault_inject_dispatch((uint32_t)a1, (uint32_t)a2);
        break;
    case SYS_WRITEHANDLE:
        ret = sys_writehandle((int32_t)a1, (const void *)a2, a3);
        break;
    case SYS_UNMAPVIEW:
        ret = sys_unmapview(a1);
        break;
    case SYS_MPROTECT:
        status = sys_mprotect(a1, a2, a3, &bytes_out);
        ret = (int64_t)bytes_out;
        break;
    case SYS_TEST_REPORT:
        ret = sys_test_report(a1, a2, a3);
        break;
    case SYS_ABI_HANDSHAKE:
        ret = sys_abi_handshake();
        break;
    default:
        ret = (int64_t)STATUS_INVALID_SYSTEM_SERVICE;
        break;
    }

    if (num != SYS_EXIT && num != SYS_REBOOT && num != SYS_SHUTDOWN) {
        if (!NT_SUCCESS(status) && ret >= 0)
            ret = (int64_t)status;
    }
    return ret;
}