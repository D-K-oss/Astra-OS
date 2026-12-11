/* ============================================================================
 * nt_memory.c -- NT virtual memory SSDT handlers
 * ============================================================================ */

#include "kernel/nt/nt_memory.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/nt/zw.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/pmm.h"
#include "kernel/sched/task.h"
#include "kernel/klog.h"

static uint64_t page_protect_to_vmm(uint32_t protect)
{
    uint64_t flags = VMM_FLAG_PRESENT | VMM_FLAG_USER;
    if (protect & PAGE_NOACCESS)
        return 0;
    if (protect & (PAGE_READWRITE | PAGE_WRITECOPY |
                   PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
        flags |= VMM_FLAG_WRITABLE;
    if (!(protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                     PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        flags |= VMM_FLAG_NX;
    if (protect & PAGE_NOCACHE)
        flags |= VMM_FLAG_NOCACHE;
    if (protect & PAGE_WRITECOMBINE)
        flags |= VMM_FLAG_WRITETHROUGH;
    return flags;
}

#define NT_VM_U64_MAX   0xFFFFFFFFFFFFFFFFULL
#define NT_VM_MAX_PAGES 0x100000ULL

NTSTATUS nt_vm_check_range(uintptr_t base, uint64_t size,
                           uint64_t *out_size, uint64_t *out_pages)
{
    uint64_t rounded, pages;
    if (size == 0)
        return STATUS_INVALID_PARAMETER;
    if (size > NT_VM_U64_MAX - (VMM_PAGE_SIZE - 1))
        return STATUS_INVALID_PARAMETER;
    rounded = (size + VMM_PAGE_SIZE - 1) & ~((uint64_t)VMM_PAGE_SIZE - 1);
    if (rounded == 0)
        return STATUS_INVALID_PARAMETER;
    pages = rounded / VMM_PAGE_SIZE;
    if (pages > NT_VM_MAX_PAGES)
        return STATUS_INVALID_PARAMETER;
    if (base != 0 && (uint64_t)base > NT_VM_U64_MAX - (rounded - 1))
        return STATUS_INVALID_PARAMETER;
    *out_size = rounded;
    *out_pages = pages;
    return STATUS_SUCCESS;
}

static uint32_t vmm_to_page_protect(uint64_t flags)
{
    if (!(flags & VMM_FLAG_PRESENT))
        return PAGE_NOACCESS;
    if ((flags & VMM_FLAG_WRITABLE) && !(flags & VMM_FLAG_NX))
        return PAGE_EXECUTE_READWRITE;
    if (flags & VMM_FLAG_WRITABLE)
        return PAGE_READWRITE;
    if (!(flags & VMM_FLAG_NX))
        return PAGE_EXECUTE_READ;
    return PAGE_READONLY;
}

static NTSTATUS NtAllocateVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                                uint64_t a3, uint64_t a4,
                                                uint64_t a5, uint64_t a6)
{
    uintptr_t *base_ptr = (uintptr_t *)a2;
    uint64_t *size_ptr = (uint64_t *)a4;
    uint32_t alloc_type = (uint32_t)a5;
    uint32_t protect = (uint32_t)a6;
    uintptr_t base;
    uint64_t size, pages, i;
    uint64_t vmm_flags;
    NTSTATUS rc;
    (void)a1;
    (void)a3;
    if (!base_ptr || !size_ptr)
        return STATUS_INVALID_PARAMETER;
    rc = nt_vm_check_range(*base_ptr, *size_ptr, &size, &pages);
    if (!NT_SUCCESS(rc))
        return rc;
    base = *base_ptr;
    if (base == 0) {
        uintptr_t phys = pmm_alloc_contiguous(pages);
        if (phys == 0)
            return STATUS_NO_MEMORY;
        base = phys;
    }
    vmm_flags = page_protect_to_vmm(protect);
    if (alloc_type & MEM_COMMIT) {
        for (i = 0; i < pages; i++) {
            uintptr_t addr = base + i * VMM_PAGE_SIZE;
            uintptr_t phys = vmm_get_physical(addr);
            if (phys == 0) {
                phys = pmm_alloc_frame();
                if (phys == 0)
                    return STATUS_NO_MEMORY;
                vmm_map_page(addr, phys, vmm_flags);
            }
        }
    }
    {
        uint8_t *p = (uint8_t *)base;
        uint64_t total = pages * VMM_PAGE_SIZE;
        for (uint64_t j = 0; j < total; j++)
            p[j] = 0;
    }
    *base_ptr = base;
    *size_ptr = size;
    return STATUS_SUCCESS;
}

static NTSTATUS NtFreeVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                            uint64_t a3, uint64_t a4,
                                            uint64_t a5, uint64_t a6)
{
    uintptr_t *base_ptr = (uintptr_t *)a2;
    uint64_t *size_ptr = (uint64_t *)a3;
    uint32_t free_type = (uint32_t)a4;
    uintptr_t base;
    uint64_t size, pages, i;
    (void)a1;
    (void)a5;
    (void)a6;
    if (!base_ptr || !size_ptr)
        return STATUS_INVALID_PARAMETER;
    base = *base_ptr;
    size = *size_ptr;
    if (base == 0)
        return STATUS_MEMORY_NOT_ALLOCATED;
    if (free_type & MEM_RELEASE) {
        if (size == 0)
            return STATUS_INVALID_PARAMETER;
    }
    {
        NTSTATUS rc = nt_vm_check_range(base, size, &size, &pages);
        if (!NT_SUCCESS(rc))
            return rc;
    }
    for (i = 0; i < pages; i++) {
        uintptr_t addr = base + i * VMM_PAGE_SIZE;
        vmm_unmap_page(addr, 1);
    }
    *size_ptr = size;
    return STATUS_SUCCESS;
}

static NTSTATUS NtProtectVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                               uint64_t a3, uint64_t a4,
                                               uint64_t a5, uint64_t a6)
{
    uintptr_t *base_ptr = (uintptr_t *)a2;
    uint64_t *size_ptr = (uint64_t *)a3;
    uint32_t new_protect = (uint32_t)a4;
    uint32_t *old_protect = (uint32_t *)a5;
    uintptr_t base;
    uint64_t size, pages, i;
    uint64_t new_flags;
    (void)a1;
    (void)a6;
    if (!base_ptr || !size_ptr)
        return STATUS_INVALID_PARAMETER;
    base = *base_ptr;
    size = *size_ptr;
    if (base == 0)
        return STATUS_INVALID_PARAMETER;
    {
        NTSTATUS rc = nt_vm_check_range(base, size, &size, &pages);
        if (!NT_SUCCESS(rc))
            return rc;
    }
    new_flags = page_protect_to_vmm(new_protect);
    if (old_protect) {
        uint64_t current_flags = 0;
        uintptr_t phys = vmm_get_physical(base);
        if (phys != 0)
            current_flags = vmm_query_flags(base);
        *old_protect = vmm_to_page_protect(current_flags);
    }
    for (i = 0; i < pages; i++) {
        uintptr_t addr = base + i * VMM_PAGE_SIZE;
        uintptr_t phys = vmm_get_physical(addr);
        if (phys != 0) {
            if (new_flags == 0)
                vmm_unmap_page(addr, 0);
            else
                vmm_map_page(addr, phys, new_flags);
        }
    }
    *size_ptr = size;
    return STATUS_SUCCESS;
}

/* ---- NtQueryVirtualMemory (0x0053) --------------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t BaseAddress,
 * a3 = MemoryInformationClass, a4 = void* Buffer,
 * a5 = uint64_t Length, a6 = uint64_t* ReturnLength.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtQueryVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                              uint64_t a3, uint64_t a4,
                                              uint64_t a5, uint64_t a6)
{
    uintptr_t addr = (uintptr_t)a2;
    uint32_t info_class = (uint32_t)a3;
    void *buffer = (void *)a4;
    uint64_t length = a5;
    uint64_t *ret_length = (uint64_t *)a6;

    (void)a1;

    if (info_class != MemoryBasicInformation)
        return STATUS_INVALID_INFO_CLASS;

    if (!buffer || length < sizeof(MEMORY_BASIC_INFORMATION))
        return STATUS_BUFFER_TOO_SMALL;

    {
        MEMORY_BASIC_INFORMATION *mbi = (MEMORY_BASIC_INFORMATION *)buffer;
        uint64_t flags = vmm_query_flags(addr);

        mbi->BaseAddress = addr & ~((uint64_t)VMM_PAGE_SIZE - 1);
        mbi->AllocationBase = mbi->BaseAddress;
        mbi->RegionSize = VMM_PAGE_SIZE;
        mbi->_pad0 = 0;
        mbi->_pad1 = 0;

        if (!(flags & VMM_FLAG_PRESENT)) {
            mbi->State = MEM_FREE;
            mbi->Protect = PAGE_NOACCESS;
            mbi->AllocationProtect = 0;
            mbi->Type = 0;
        } else {
            mbi->State = MEM_COMMITTED;
            mbi->Protect = vmm_to_page_protect(flags);
            mbi->AllocationProtect = mbi->Protect;
            mbi->Type = MEM_PRIVATE;
        }

        if (ret_length)
            *ret_length = sizeof(MEMORY_BASIC_INFORMATION);
    }

    return STATUS_SUCCESS;
}

/* ---- NtReadVirtualMemory (0x0057) ---------------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t BaseAddress,
 * a3 = void* Buffer, a4 = uint64_t BufferSize,
 * a5 = uint64_t* NumberOfBytesRead.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtReadVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4,
                                             uint64_t a5, uint64_t a6)
{
    uintptr_t src = (uintptr_t)a2;
    uint8_t *dst = (uint8_t *)a3;
    uint64_t size = a4;
    uint64_t *bytes_read = (uint64_t *)a5;
    NTSTATUS rc;

    (void)a1;
    (void)a6;

    if (!dst || size == 0)
        return STATUS_INVALID_PARAMETER;

    /* Guarded copy: a bad source address returns STATUS_ACCESS_VIOLATION
     * instead of faulting the kernel. Cross-process reads are not yet
     * translated through the target CR3 (identity-mapped source). */
    rc = try_copy_from_user(dst, (const void *)src, size);
    if (!NT_SUCCESS(rc))
        return rc;

    if (bytes_read)
        *bytes_read = size;
    return STATUS_SUCCESS;
}

/* ---- NtWriteVirtualMemory (0x0058) -------------------------------------- */
static NTSTATUS NtWriteVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                              uint64_t a3, uint64_t a4,
                                              uint64_t a5, uint64_t a6)
{
    uintptr_t dst_addr = (uintptr_t)a2;
    const uint8_t *src = (const uint8_t *)a3;
    uint64_t size = a4;
    uint64_t *bytes_written = (uint64_t *)a5;
    NTSTATUS rc;

    (void)a1;
    (void)a6;

    if (!src || size == 0)
        return STATUS_INVALID_PARAMETER;

    rc = try_copy_to_user((void *)dst_addr, src, size);
    if (!NT_SUCCESS(rc))
        return rc;

    if (bytes_written)
        *bytes_written = size;
    return STATUS_SUCCESS;
}

/* ---- NtLockVirtualMemory (0x0054) --------------------------------------- */
static NTSTATUS NtLockVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4,
                                             uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* All pages are already pinned (no swap yet) */
    return STATUS_SUCCESS;
}

/* ---- NtUnlockVirtualMemory (0x0055) ------------------------------------- */
static NTSTATUS NtUnlockVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                               uint64_t a3, uint64_t a4,
                                               uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return STATUS_SUCCESS;
}

/* ---- NtFlushVirtualMemory (0x0056) -------------------------------------- */
static NTSTATUS NtFlushVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                              uint64_t a3, uint64_t a4,
                                              uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* No dirty page tracking or backing store yet */
    return STATUS_SUCCESS;
}

/* ---- AWE stubs (0x0059-0x005B) -- owned by advanced-virtual-memory
 * Address Windowing Extensions (needs per-process physical page windows) - */
static NTSTATUS NtAWE_stub(uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return STATUS_NOT_IMPLEMENTED;
}

void nt_memory_register_ssdt(void)
{
    ssdt_register(SSDT_NtAllocateVirtualMemory, NtAllocateVirtualMemory_handler);
    ssdt_register(SSDT_NtFreeVirtualMemory, NtFreeVirtualMemory_handler);
    ssdt_register(SSDT_NtProtectVirtualMemory, NtProtectVirtualMemory_handler);
    ssdt_register(SSDT_NtQueryVirtualMemory, NtQueryVirtualMemory_handler);
    ssdt_register(SSDT_NtLockVirtualMemory, NtLockVirtualMemory_handler);
    ssdt_register(SSDT_NtUnlockVirtualMemory, NtUnlockVirtualMemory_handler);
    ssdt_register(SSDT_NtFlushVirtualMemory, NtFlushVirtualMemory_handler);
    ssdt_register(SSDT_NtReadVirtualMemory, NtReadVirtualMemory_handler);
    ssdt_register(SSDT_NtWriteVirtualMemory, NtWriteVirtualMemory_handler);
    ssdt_register(SSDT_NtAllocateUserPhysicalPages, NtAWE_stub);
    ssdt_register(SSDT_NtFreeUserPhysicalPages, NtAWE_stub);
    ssdt_register(SSDT_NtMapUserPhysicalPages, NtAWE_stub);

    klog(LOG_INFO, "nt", "NT memory: 12 handlers registered (SSDT 0x0050-0x005B)");
}
