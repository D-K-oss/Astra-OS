/* ============================================================================
 * syscall.c -- System call dispatcher and implementations
 *
 * Handles INT 0x80 from user-mode code.
 * Syscall number in RAX, arguments in RDI, RSI, RDX.
 * Return value placed back in frame->rax.
 * ============================================================================ */

#include "kernel/sched/syscall.h"
#include "kernel/abi_hash.h"   /* ASTRA_OS_ABI_HASH -- static facade over the
                                 * generated abi/generated/abi_contract.h; regenerating does
                                 * NOT rewrite this header (--write-shims repairs it) */
#include "kernel/idt.h"
#include "kernel/vectors.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/nt_memory.h"   /* nt_vm_check_range (SYS_MPROTECT) */
#include "kernel/nt/zw.h"
#include "kernel/security/privileges.h"  /* SeSinglePrivilegeCheck, SeShutdownPrivilege */
#include "kernel/nt/syscall_filter.h"   /* syscall_filter_task_dead on SYS_KILL */
#include "kernel/nt/pledge.h"           /* pledge/unveil enforcement on the legacy ABI */
#include "kernel/sched/task.h"
#include "kernel/test/test_usermode.h"  /* test_usermode_capture_start/_byte/_end -- KERNEL_TESTS
                                          * no-op in release builds */
#include "kernel/env.h"                 /* task_set_argv / env_adopt_block / argv_frame_bytes */
#include "kernel/sched/irql.h"
#include "kernel/smp.h"
#include "kernel/sched/irql_store.h"
#include "kernel/klog.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/drivers/serial.h"

/* File descriptor constants (must match user/include/syscall.h) */
#define STDIN_FD  0
#define STDOUT_FD 1
#define STDERR_FD 2

#include "kernel/exec.h"       /* EXEC_KMALLOC_STAGE_MAX -- heap staging cap */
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
#include "kernel/ipc/pgroup.h"          /* setpgid/setsid/getpgid/getsid/getpgrp/tc*pgrp */
#include "kernel/ipc/shmem.h"
#include "kernel/ob/ob_file.h"
#include "kernel/ob/ob_section.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/teb.h"
#include "kernel/boot_info.h"
#include "desktop/terminal.h"

/* --- Port I/O helper --- */
static inline __attribute__((unused)) void outb_sc(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline __attribute__((unused)) void outw_sc(uint16_t port, uint16_t val)
{
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

/* --- Input helper: try both keyboard and serial --- */
static char input_trygetchar(void)
{
    char c;
    c = keyboard_trygetchar();
    if (c)
        return c;
    c = serial_trygetchar();
    return c;
}

/* --- Syscall implementations (NTSTATUS return type) ---
 * These are the legacy INT 0x80 implementations, now returning NTSTATUS.
 * The INT 0x80 handler converts NTSTATUS + bytes_out to int64_t for
 * backward compatibility with existing user-mode binaries. */

/* SYS_WRITE: write data to a file descriptor. Returns bytes via *bytes_out. */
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
        /* Resolved ONCE per write(), not per byte -- ctx is a local on
         * THIS call's own stack, so staging into it needs no lock even
         * if another thread of this task is concurrently inside its own
         * write(). See test_usermode.h for why the buffer lives here
         * rather than on struct task. */
        struct utest_capture_ctx cap_ctx;
        test_usermode_capture_start(&cap_ctx);

        for (i = 0; i < len; i++) {
            /* Single read of this ring-3 byte: `c` feeds the NUL check,
             * the terminal echo, and (via test_usermode_capture_byte)
             * the source-level capture pipeline. str is a raw,
             * unvalidated ring-3 pointer with no copy_from_user --
             * re-dereferencing str[i] a second or third time would let
             * a concurrently mutating buffer present different bytes to
             * each sink. */
            char c = str[i];

            if (c == '\0')
                break;
            /* Buffer into terminal window -- sets term_dirty=1.
             * Do NOT call terminal_render() here: rendering happens in
             * the main compositor loop (main.c) which calls
             * terminal_render() before wm_composite() + fb_swap().
             * Calling terminal_render() from inside a syscall races
             * with that loop and causes:
             *   1. Text artifacts outside the window (partial composite)
             *   2. VBE Y-offset oscillation (fb_swap called from two paths) */
            if (terminal_is_open())
                terminal_putchar(c);
            /* test_usermode_capture_byte() consumes the byte into a
             * framed, escaped, non-forgeable record when this write is
             * capture-owned; it returns 0 (release builds always;
             * KERNEL_TESTS builds when not capture-owned) for the
             * untouched raw serial echo below. The payload crosses serial
             * AT MOST once -- never both ways, and zero times once the
             * owner has spent its producer emission budget, where the byte
             * is consumed and dropped. That case must NOT reach the raw
             * fallback: echoing it here would put the very payload the
             * budget stopped back on the wire unframed. */
            if (!test_usermode_capture_byte(&cap_ctx, c))
                serial_putchar(c);
        }
        test_usermode_capture_end(&cap_ctx);
    }

    *bytes_out = i;
    return STATUS_SUCCESS;
}

/* SYS_READ: blocking read from stdin. Returns bytes via *bytes_out. */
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

    /* Read bytes until buffer full, NUL encountered, or EOF */
    i = 0;
    while (i < len) {
        /* Blocking read for the next byte */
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

        /* Check for NUL terminator */
        if (c == '\0')
            break;

        dst[i++] = c;

        /* If buffer is full, stop and let caller handle it */
        if (i >= len)
            break;

        /* After first byte, read remaining bytes non-blocking */
        while (i < len) {
            if (terminal_is_open())
                c = terminal_trygetchar();
            else
                c = input_trygetchar();
            if (c == 0)
                break;
            if (c == '\0')
                break;
            dst[i++] = c;
            if (i >= len)
                break;
        }
        /* If no more bytes available or NUL/EOF, exit outer loop */
        if (c == 0 || c == '\0' || i >= len)
            break;
    }

    *bytes_out = i;
    return STATUS_SUCCESS;
}

/* SYS_EXIT: terminate the current task. */
static void sys_exit(uint64_t code)
{
    task_exit((int32_t)code);
}

/* SYS_READFILE: read a file from C:\ by name. Returns bytes via *bytes_out. */
static NTSTATUS sys_readfile(uint64_t name_ptr, uint64_t buf_ptr,
                             uint64_t buf_size, uint64_t *bytes_out)
{
    const char *name = (const char *)name_ptr;
    uint8_t *buf = (uint8_t *)buf_ptr;
    struct vfs_node *root = vfs_get_drive_root('C');
    struct task *t = task_current();
    struct vfs_node *file;
    char resolved[VFS_MAX_PATH];
    int64_t bytes_read;

    if (!root || !name || !buf || buf_size == 0)
        return STATUS_INVALID_PARAMETER;

    /* Reading a file by name opens it for read: rpath pledge + unveil 'r'. */
    if (pledge_check_file(t, VFS_O_READ) != STATUS_SUCCESS)
        pledge_terminate((uint32_t)SYS_READFILE);   /* noreturn */

    /* Resolve the path root-relative once, for BOTH branches. A bare
     * finddir() matches only a direct child of C:\ and silently fails for
     * "dir\\file"; it also skips the open/close lifecycle that vfs_close()
     * below expects (handle tracking + the FS open hook). The unveil check
     * (when active) validates the SAME canonical path that is then opened --
     * never validate one path and read another. */
    if (vfs_resolve_path("C:\\", name, resolved, sizeof(resolved)) != 0)
        return STATUS_INVALID_PARAMETER;
    if (t && __atomic_load_n(&t->unveil_active, __ATOMIC_ACQUIRE) &&
        unveil_check(t, resolved, UNVEIL_R) != STATUS_SUCCESS)
        return STATUS_ACCESS_DENIED;
    file = vfs_open(resolved, VFS_O_READ);
    if (!file)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    /* Read file content into the provided buffer. vfs_read returns the number
     * of bytes read (may be < buf_size at EOF) or a negative error code. */
    bytes_read = vfs_read(file, 0, (uint32_t)buf_size, buf);
    if (bytes_read < 0) {
        *bytes_out = 0;
        return STATUS_UNSUCCESSFUL;
    }

    *bytes_out = (uint64_t)bytes_read;
    vfs_close(file);

    /* NOT instrumented with the task_acct_note_read_io seam, deliberately.
     * This primitive is slated for RETIREMENT in favour of NtReadFile (which
     * already routes through the canonical seam), and it hands the caller's
     * ring-3 `buf` straight to vfs_read for the filesystem to write through in
     * kernel mode. Adding accounting here would both instrument a path being
     * deleted and imply this syscall is a supported, reviewed I/O route. The
     * missing accounting is intentional.
     */
    return STATUS_SUCCESS;
}

/* SYS_MPROTECT: change protection on a memory region. */
static NTSTATUS sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot)
{
    uint64_t size, pages, i;
    uint64_t vmm_flags;
    NTSTATUS rc;

    if (addr == 0 || len == 0)
        return STATUS_INVALID_PARAMETER;

    rc = nt_vm_check_range(addr, len, &size, &pages);
    if (!NT_SUCCESS(rc))
        return rc;

    vmm_flags = 0;
    if (prot & SYS_PROT_READ)
        vmm_flags |= VMM_FLAG_PRESENT | VMM_FLAG_USER;
    if (prot & SYS_PROT_WRITE)
        vmm_flags |= VMM_FLAG_WRITABLE;
    if (!(prot & SYS_PROT_EXEC))
        vmm_flags |= VMM_FLAG_NX;
    if (prot & SYS_PROT_NOCACHE)
        vmm_flags |= VMM_FLAG_NOCACHE;
    if (prot & SYS_PROT_WRITECOMBINE)
        vmm_flags |= VMM_FLAG_WRITETHROUGH;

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
    return STATUS_SUCCESS;
}

/* ============================================================================
 * syscall_handler -- INT 0x80 (Linux-style) syscall dispatcher
 *
 * Called from isr_handler via the IDT for vector 128 (INT 0x80).
 * Syscall number in frame->rax, arguments in frame->rdi, frame->rsi,
 * frame->rdx, frame->r10, frame->r8, frame->r9 (Linux x86-64 ABI).
 * Returns the frame pointer (for preemptive scheduling).
 *
 * The names arg1..arg3 are part of the ABI contract: gen-user-abi.py reads
 * the argument count of every SYS_* case from them (and rejects a handler
 * whose prologue no longer copies frame->rdi/rsi/rdx into them).
 * ============================================================================ */
uint64_t syscall_handler(struct interrupt_frame *frame)
{
    uint64_t arg1 = frame->rdi;
    uint64_t arg2 = frame->rsi;
    uint64_t arg3 = frame->rdx;
    uint64_t syscall_num = frame->rax;
    int64_t result = STATUS_NOT_IMPLEMENTED;

    switch (syscall_num) {
    case SYS_WRITE:
        result = sys_write(arg1, arg2, arg3, (uint64_t *)frame->r10);
        break;
    case SYS_READ:
        result = sys_read(arg1, arg2, arg3, (uint64_t *)frame->r10);
        break;
    case SYS_EXIT:
        sys_exit(arg1);
        result = STATUS_SUCCESS;  /* never returns */
        break;
    case SYS_READFILE:
        result = sys_readfile(arg1, arg2, arg3, (uint64_t *)frame->r10);
        break;
    case SYS_MPROTECT:
        result = sys_mprotect(arg1, arg2, arg3);
        break;
    default:
        result = STATUS_NOT_IMPLEMENTED;
        break;
    }

    frame->rax = (uint64_t)result;
    return (uint64_t)frame;
}
