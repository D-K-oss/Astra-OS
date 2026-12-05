/* ============================================================================
 * vmm.c -- Virtual Memory Manager (x86-64 4-level paging)
 *
 * Takes over the boot-time page tables built by the UEFI bootloader
 * (setup_page_tables() in src/boot/uefi/bootx64.c) and provides fine-grained
 * 4 KiB page mapping via the PML4 -> PDPT -> PD -> PT hierarchy. There is no
 * assembly entry stub in the kernel; the bootloader loads CR3 and calls
 * kernel_main directly.
 *
 * The boot page tables already identity-map the first 4 GiB with 2 MiB pages.
 * This VMM adds the ability to map individual 4 KiB pages for dynamic use
 * (heap, userspace, device MMIO, etc).
 *
 * Page table structure (x86-64):
 *   Virtual address: [PML4 idx][PDPT idx][PD idx][PT idx][offset]
 *                     9 bits    9 bits    9 bits   9 bits  12 bits
 *
 * The canonical virtual layout this VMM will move to lives in
 * include/kernel/mm/memmap.h (docs/infrastructure/kernel-address-space.md).
 * Including it here keeps its _Static_assert layout gate live in every build.
 * ============================================================================ */

#include "kernel/mm/vmm.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/user_range.h"
#include "kernel/cpuid.h"
#include "kernel/idt.h"
#include "kernel/klog.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/mm/swap.h"
#include "kernel/mm/mmap.h"
#include "kernel/panic.h"
#include "kernel/except.h"              /* #PF triage: EXCEPTION_RECORD/CONTEXT + dispatch ABI */
#include "kernel/wer.h"                  /* WerpReportFault -- serial WER hook on the user terminal */
#include "kernel/boot_halt.h"           /* boot_halt: fatal NX-policy enforcement failure */
#include "kernel/bugcheck.h"            /* KeBugCheckEx: pt_walk hard-error on a corrupt PTE */
#include "kernel/sched/spinlock.h"      /* s_mmio_lock: SMP-safe MMIO VA allocator (unconditional) */
#include "kernel/smp.h"                 /* smp_this_cpu() + MAX_CPUS: per-CPU #PF exception scratch */
/* UNCONDITIONAL, and it must stay outside the KERNEL_TESTS guard below:
 * page_fault_handler calls kread_u8_fixup_lookup on the production path, so
 * test-gating this declaration breaks the release flavor (-UKERNEL_TESTS
 * -Werror) while every test build stays green. */
#include "kernel/cpu_security.h"        /* kread_u8_fixup_lookup: guarded-read routing */
#ifdef KERNEL_TESTS
#include "kernel/sched/irql.h"          /* KeGetCurrentIrql for thread-context gate */
#include "kernel/sched/task.h" /* task_current() for task-filter gate */
#endif

/* pte_t and PTE_ADDR_MASK now live in vmm.h (shared with swap.c walkers). */

#ifdef KERNEL_TESTS
/* Test-only vmm_map fault injection (kernel-test-harness roadmap). Same shape as the
 * kmalloc/pmm hooks: IRQL gate, task filter, max-injections cap,
 * per-CPU countdown. On fire, vmm_map_page returns -1 without touching
 * page tables, so the caller's partial-map rollback path is exercised. */
static uint64_t s_vmm_map_fault_injections;

static int vmm_map_fault_should_fire(void)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0;
    struct per_cpu_data *pc = smp_this_cpu();
    if (!pc || !pc->vmm_map_fail_countdown)
        return 0;

    if (pc->vmm_map_fail_task_pid != 0) {
        struct task *t = task_current();
        if (!t || t->pid != pc->vmm_map_fail_task_pid)
            return 0;
    }
    if (pc->vmm_map_fail_max_injections != 0 &&
        pc->vmm_map_fail_fired_counter >= pc->vmm_map_fail_max_injections) {
        return 0;
    }
    if (--pc->vmm_map_fail_countdown != 0)
        return 0;

    __atomic_fetch_add(&s_vmm_map_fault_injections, 1ull, __ATOMIC_RELAXED);
    pc->vmm_map_fail_fired_counter++;
    /* auto-reload for multi-fire: see the heap-side comment. */
    if (pc->vmm_map_fail_max_injections != 0 &&
        pc->vmm_map_fail_fired_counter < pc->vmm_map_fail_max_injections) {
        pc->vmm_map_fail_countdown = 1;
    }
    return 1;
}

void vmm_map_fail_countdown_set(uint32_t n) { smp_this_cpu()->vmm_map_fail_countdown = n; }
void vmm_map_fail_countdown_clear(void)    { smp_this_cpu()->vmm_map_fail_countdown = 0; }
void vmm_map_fail_next(void)               { smp_this_cpu()->vmm_map_fail_countdown = 1; }
uint64_t vmm_map_fail_injections_triggered(void)
{
    return __atomic_load_n(&s_vmm_map_fault_injections, __ATOMIC_RELAXED);
}
void vmm_map_fail_task_filter_set(uint32_t task_pid)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->vmm_map_fail_task_pid     = task_pid;
    pc->vmm_map_fail_fired_counter = 0;
}
void vmm_map_fail_task_filter_clear(void)  { smp_this_cpu()->vmm_map_fail_task_pid = 0; }
void vmm_map_fail_max_injections_set(uint32_t max)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->vmm_map_fail_max_injections = max;
    pc->vmm_map_fail_fired_counter  = 0;
}
void vmm_map_fail_max_injections_clear(void)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->vmm_map_fail_max_injections = 0;
    pc->vmm_map_fail_fired_counter  = 0;
}
uint32_t vmm_map_fail_fired_counter(void)
{
    return smp_this_cpu()->vmm_map_fail_fired_counter;
}
#endif /* KERNEL_TESTS */

/* Number of entries per page table level */
#define PT_ENTRIES 512

/* PTE_ADDR_MASK moved to vmm.h (shared with swap.c). */

/* 1 GiB page alignment: lower 30 bits must be zero */
#define GIB_ALIGN_MASK  0x3FFFFFFFULL
#define GIB_SIZE        (1ULL << 30)

/* Kernel root page table as the HHDM WALK pointer (section 9 walker
 * conversion): the physical root translated through the direct map, so every
 * walker dereferences it safely once the identity map is gone. Written ONCE in
 * vmm_init on the BSP before any AP starts, read-only afterwards, so no lock is
 * needed. The PHYSICAL root (the value loaded raw into CR3) is NOT stored as a
 * second global -- it is derived on demand via mm_hhdm_to_phys(kernel_pml4) in
 * vmm_get_kernel_cr3(). This keeps the phys-vs-walk split (spec item 1) at zero
 * new BSS cost: a second static pointer trips the zero-headroom BSS ceiling
 * that section 7 has not yet retired, which would break section 9's
 * independent-bootability guarantee. */
static pte_t *kernel_pml4;

/* --- Address decomposition --- */

static inline uint64_t pml4_index(uintptr_t addr)
{
    return (addr >> 39) & 0x1FF;
}

static inline uint64_t pdpt_index(uintptr_t addr)
{
    return (addr >> 30) & 0x1FF;
}

static inline uint64_t pd_index(uintptr_t addr)
{
    return (addr >> 21) & 0x1FF;
}

static inline uint64_t pt_index(uintptr_t addr)
{
    return (addr >> 12) & 0x1FF;
}

/* --- CR3 helpers --- */

static inline uintptr_t read_cr3(void)
{
    uintptr_t val;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(val));
    return val;
}

static inline uintptr_t read_cr2(void)
{
    uintptr_t val;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(val));
    return val;
}

static inline void write_cr3(uintptr_t val)
{
    __asm__ volatile ("mov %0, %%cr3" : : "r"(val) : "memory");
}

/* --- TLB management --- */

void vmm_flush_tlb(uintptr_t virt)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
}

void vmm_flush_tlb_all(void)
{
    write_cr3(read_cr3());
}

/* --- Zero a page-sized allocation --- */

static void zero_page(uintptr_t phys_addr)
{
    /* Write through the HHDM alias, not the raw physical address: a freshly
     * allocated page-table frame is zeroed here before it is installed, and
     * that write must land through a mapping that outlives the identity map. */
    uint64_t *page = (uint64_t *)pt_walk(phys_addr);
    uint32_t i;
    for (i = 0; i < VMM_PAGE_SIZE / 8; i++)
        page[i] = 0;
}

/* --- Page table walking / creation --- */

/* The single sanctioned page-table dereference primitive (see vmm.h). Kept
 * non-inline so its body exists once rather than at every walk site -- the
 * inlined form pushed the kernel image over the pre-section-7 user ceiling. */
pte_t *pt_walk(uintptr_t phys)
{
    void *v = mm_phys_to_hhdm(phys);
    if (!v)
        KeBugCheckEx(BUGCHECK_CRITICAL_STRUCTURE_CORRUPTION,
                     (uint64_t)phys, 0, 0, 0);
    return (pte_t *)v;
}

/*
 * Get or create a page table at the next level.
 * If 'create' is true and the entry doesn't exist, allocates a new frame.
 * Returns pointer to the next-level table, or NULL on failure.
 */
static pte_t *get_or_create_table(pte_t *table, uint64_t index, int create,
                                   uint64_t leaf_flags)
{
    pte_t entry = table[index];

    /* If already present, return the next-level table as an HHDM walk
     * pointer (pt_walk) -- and propagate the User bit upward if the caller
     * is installing a
     * user-mode leaf PTE. Intermediate levels (PML4/PDPT/PD) must have
     * the User bit set at EVERY level for ring-3 page walks to
     * succeed; without this, a leaf PTE with VMM_FLAG_USER still
     * faults on user-mode access because the CPU's page walk rejects
     * the walk at the first level without the User bit. */
    if (entry & VMM_FLAG_PRESENT) {
        pte_t *next = pt_walk(entry & PTE_ADDR_MASK);
        if (leaf_flags & VMM_FLAG_USER) {
            /* Propagate User bit upward: intermediate tables must have
             * User=1 for user-mode walks to reach the leaf. */
            if (!(table[index] & VMM_FLAG_USER)) {
                table[index] |= VMM_FLAG_USER;
            }
        }
        return next;
    }

    if (!create)
        return (void *)0;

    /* Allocate a new page-table frame */
    uintptr_t frame = pmm_alloc_frame();
    if (!frame)
        return (void *)0;

    zero_page(frame);

    /* Install the new table with Present + User (if leaf needs it) */
    uint64_t flags = VMM_FLAG_PRESENT;
    if (leaf_flags & VMM_FLAG_USER)
        flags |= VMM_FLAG_USER;
    table[index] = frame | flags;

    return pt_walk(frame);
}

/* --- vmm_map_page --- */

int vmm_map_page(uintptr_t virt, uintptr_t phys, uint64_t flags)
{
#ifdef KERNEL_TESTS
    if (vmm_map_fault_should_fire())
        return -1;
#endif

    pte_t *pml4 = kernel_pml4;
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 1, flags);
    if (!pdpt)
        return -1;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 1, flags);
    if (!pd)
        return -1;
    pte_t *pt = get_or_create_table(pd, pd_index(virt), 1, flags);
    if (!pt)
        return -1;

    pt[pt_index(virt)] = (phys & PTE_ADDR_MASK) | flags;
    vmm_flush_tlb(virt);
    return 0;
}

/* --- vmm_unmap_page --- */

void vmm_unmap_page(uintptr_t virt, int free_frame)
{
    pte_t *pml4 = kernel_pml4;
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 0, 0);
    if (!pdpt)
        return;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 0, 0);
    if (!pd)
        return;
    pte_t *pt = get_or_create_table(pd, pd_index(virt), 0, 0);
    if (!pt)
        return;

    uint64_t pte = pt[pt_index(virt)];
    if (free_frame && (pte & VMM_FLAG_PRESENT)) {
        uintptr_t phys = pte & PTE_ADDR_MASK;
        pmm_free_frame(phys);
    }
    pt[pt_index(virt)] = 0;
    vmm_flush_tlb(virt);
}

/* --- vmm_get_physical --- */

uintptr_t vmm_get_physical(uintptr_t virt)
{
    pte_t *pml4 = kernel_pml4;
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 0, 0);
    if (!pdpt)
        return 0;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 0, 0);
    if (!pd)
        return 0;
    pte_t *pt = get_or_create_table(pd, pd_index(virt), 0, 0);
    if (!pt)
        return 0;

    pte_t pte = pt[pt_index(virt)];
    if (!(pte & VMM_FLAG_PRESENT))
        return 0;
    return pte & PTE_ADDR_MASK;
}

/* --- vmm_create_user_pml4 --- */

uintptr_t vmm_create_user_pml4(void)
{
    uintptr_t frame = pmm_alloc_frame();
    if (!frame)
        return 0;

    zero_page(frame);

    pte_t *new_pml4 = pt_walk(frame);
    pte_t *kernel_pml4_walk = kernel_pml4;

    /* Clone kernel mappings (upper half, >= 0xFFFF800000000000) */
    for (uint64_t i = 256; i < 512; i++) {
        new_pml4[i] = kernel_pml4_walk[i];
    }

    /* Split the 2 MiB user ELF huge page (0x800000-0x9FFFFF) into 4 KiB pages
     * so individual pages can have the User bit set. */
    uintptr_t elf_base = 0x800000;
    uintptr_t elf_end  = 0xA00000;
    for (uintptr_t va = elf_base; va < elf_end; va += VMM_PAGE_SIZE) {
        vmm_set_user_page(frame, va);
    }

    return frame;
}

/* --- vmm_set_user_page --- */

void vmm_set_user_page(uintptr_t pml4_phys, uintptr_t virt)
{
    pte_t *pml4 = pt_walk(pml4_phys);
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 1, VMM_FLAG_USER);
    if (!pdpt)
        return;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 1, VMM_FLAG_USER);
    if (!pd)
        return;

    uint64_t pd_entry = pd[pd_index(virt)];
    if (pd_entry & VMM_FLAG_HUGE) {
        /* Split 2 MiB huge page into a page table */
        uintptr_t pt_frame = pmm_alloc_frame();
        if (!pt_frame)
            return;
        zero_page(pt_frame);
        pte_t *pt = pt_walk(pt_frame);

        uintptr_t huge_phys = pd_entry & PTE_ADDR_MASK;
        uint64_t huge_flags = pd_entry & ~VMM_FLAG_HUGE;
        huge_flags |= VMM_FLAG_USER;

        for (uint32_t i = 0; i < 512; i++) {
            pt[i] = (huge_phys + i * VMM_PAGE_SIZE) | huge_flags;
        }

        pd[pd_index(virt)] = pt_frame | VMM_FLAG_PRESENT | VMM_FLAG_USER;
    }

    pte_t *pt = get_or_create_table(pd, pd_index(virt), 1, VMM_FLAG_USER);
    if (!pt)
        return;

    pt[pt_index(virt)] |= VMM_FLAG_USER;
}

/* --- vmm_map_user_page --- */

int vmm_map_user_page(uintptr_t cr3, uintptr_t virt, uintptr_t phys)
{
    pte_t *pml4 = pt_walk(cr3);
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 1, VMM_FLAG_USER);
    if (!pdpt)
        return -1;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 1, VMM_FLAG_USER);
    if (!pd)
        return -1;

    uint64_t pd_entry = pd[pd_index(virt)];
    if (pd_entry & VMM_FLAG_HUGE) {
        uintptr_t pt_frame = pmm_alloc_frame();
        if (!pt_frame)
            return -1;
        zero_page(pt_frame);
        pte_t *pt = pt_walk(pt_frame);

        uintptr_t huge_phys = pd_entry & PTE_ADDR_MASK;
        uint64_t huge_flags = pd_entry & ~VMM_FLAG_HUGE;
        huge_flags |= VMM_FLAG_USER;

        for (uint32_t i = 0; i < 512; i++) {
            pt[i] = (huge_phys + i * VMM_PAGE_SIZE) | huge_flags;
        }

        pd[pd_index(virt)] = pt_frame | VMM_FLAG_PRESENT | VMM_FLAG_USER;
    }

    pte_t *pt = get_or_create_table(pd, pd_index(virt), 1, VMM_FLAG_USER);
    if (!pt)
        return -1;

    /* Zero-fill the frame before mapping to prevent kernel data leaking */
    {
        uint8_t *p = (uint8_t *)pt_walk(phys);
        for (uint32_t i = 0; i < VMM_PAGE_SIZE; i++)
            p[i] = 0;
    }

    pt[pt_index(virt)] = (phys & PTE_ADDR_MASK) | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER;
    vmm_flush_tlb(virt);
    return 0;
}

/* --- vmm_share_user_page --- */

int vmm_share_user_page(uintptr_t cr3, uintptr_t virt, uintptr_t phys)
{
    pte_t *pml4 = pt_walk(cr3);
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 1, VMM_FLAG_USER);
    if (!pdpt)
        return -1;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 1, VMM_FLAG_USER);
    if (!pd)
        return -1;

    uint64_t pd_entry = pd[pd_index(virt)];
    if (pd_entry & VMM_FLAG_HUGE) {
        uintptr_t pt_frame = pmm_alloc_frame();
        if (!pt_frame)
            return -1;
        zero_page(pt_frame);
        pte_t *pt = pt_walk(pt_frame);

        uintptr_t huge_phys = pd_entry & PTE_ADDR_MASK;
        uint64_t huge_flags = pd_entry & ~VMM_FLAG_HUGE;
        huge_flags |= VMM_FLAG_USER;

        for (uint32_t i = 0; i < 512; i++) {
            pt[i] = (huge_phys + i * VMM_PAGE_SIZE) | huge_flags;
        }

        pd[pd_index(virt)] = pt_frame | VMM_FLAG_PRESENT | VMM_FLAG_USER;
    }

    pte_t *pt = get_or_create_table(pd, pd_index(virt), 1, VMM_FLAG_USER);
    if (!pt)
        return -1;

    pt[pt_index(virt)] = (phys & PTE_ADDR_MASK) | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER;
    vmm_flush_tlb(virt);
    return 0;
}

/* --- vmm_unmap_user_page --- */

void vmm_unmap_user_page(uintptr_t cr3, uintptr_t virt)
{
    pte_t *pml4 = pt_walk(cr3);
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 0, 0);
    if (!pdpt)
        return;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 0, 0);
    if (!pd)
        return;
    pte_t *pt = get_or_create_table(pd, pd_index(virt), 0, 0);
    if (!pt)
        return;

    uint64_t pte = pt[pt_index(virt)];
    if (pte & VMM_FLAG_PRESENT) {
        uintptr_t phys = pte & PTE_ADDR_MASK;
        pmm_free_frame(phys);
    }
    pt[pt_index(virt)] = 0;
    vmm_flush_tlb(virt);
}

/* --- vmm_unshare_user_page --- */

void vmm_unshare_user_page(uintptr_t cr3, uintptr_t virt)
{
    pte_t *pml4 = pt_walk(cr3);
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 0, 0);
    if (!pdpt)
        return;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 0, 0);
    if (!pd)
        return;
    pte_t *pt = get_or_create_table(pd, pd_index(virt), 0, 0);
    if (!pt)
        return;

    pt[pt_index(virt)] = 0;
    vmm_flush_tlb(virt);
}

/* --- vmm_remap_user_page --- */

int vmm_remap_user_page(uintptr_t cr3, uintptr_t virt)
{
    pte_t *pml4 = pt_walk(cr3);
    pte_t *pdpt = get_or_create_table(pml4, pml4_index(virt), 0, 0);
    if (!pdpt)
        return -1;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(virt), 0, 0);
    if (!pd)
        return -1;
    pte_t *pt = get_or_create_table(pd, pd_index(virt), 0, 0);
    if (!pt)
        return -1;

    uint64_t pte = pt[pt_index(virt)];
    if (!(pte & VMM_FLAG_PRESENT))
        return -1;

    uintptr_t old_phys = pte & PTE_ADDR_MASK;
    uint64_t flags = pte & ~PTE_ADDR_MASK;

    uintptr_t new_frame = pmm_alloc_frame();
    if (!new_frame)
        return -1;

    /* Copy old data to new frame */
    {
        uint8_t *dst = (uint8_t *)pt_walk(new_frame);
        uint8_t *src = (uint8_t *)pt_walk(old_phys);
        for (uint32_t i = 0; i < VMM_PAGE_SIZE; i++)
            dst[i] = src[i];
    }

    /* Install new frame with PAGE_OWNED flag */
    pt[pt_index(virt)] = (new_frame & PTE_ADDR_MASK) | flags | VMM_FLAG_PAGE_OWNED;
    vmm_flush_tlb(virt);

    /* Free old frame if it was also PAGE_OWNED (shouldn't happen in normal use) */
    if (pte & VMM_FLAG_PAGE_OWNED) {
        pmm_free_frame(old_phys);
    }

    return 0;
}

/* --- vmm_destroy_user_pml4 --- */

void vmm_destroy_user_pml4(uintptr_t pml4_phys)
{
    pte_t *pml4 = pt_walk(pml4_phys);

    for (uint64_t i = 0; i < 512; i++) {
        pte_t pdpt_entry = pml4[i];
        if (!(pdpt_entry & VMM_FLAG_PRESENT))
            continue;
        if (!(pdpt_entry & VMM_FLAG_PT_OWNED))
            continue;  /* kernel-shared PDPT, don't free */

        pte_t *pdpt = pt_walk(pdpt_entry & PTE_ADDR_MASK);
        for (uint64_t j = 0; j < 512; j++) {
            pte_t pd_entry = pdpt[j];
            if (!(pd_entry & VMM_FLAG_PRESENT))
                continue;
            if (!(pd_entry & VMM_FLAG_PT_OWNED))
                continue;  /* kernel-shared PD, don't free */

            pte_t *pd = pt_walk(pd_entry & PTE_ADDR_MASK);
            for (uint64_t k = 0; k < 512; k++) {
                pte_t pt_entry = pd[k];
                if (!(pt_entry & VMM_FLAG_PRESENT))
                    continue;
                if (pt_entry & VMM_FLAG_PAGE_OWNED) {
                    uintptr_t phys = pt_entry & PTE_ADDR_MASK;
                    pmm_free_frame(phys);
                }
            }
            uintptr_t pt_phys = pd_entry & PTE_ADDR_MASK;
            pmm_free_frame(pt_phys);
        }
        uintptr_t pdpt_phys = pdpt_entry & PTE_ADDR_MASK;
        pmm_free_frame(pdpt_phys);
    }

    pmm_free_frame(pml4_phys);
}

/* --- vmm_get_kernel_cr3 --- */

uintptr_t vmm_get_kernel_cr3(void)
{
    return mm_hhdm_to_phys((uintptr_t)kernel_pml4);
}

/* --- vmm_get_kernel_pml4 --- */

pte_t *vmm_get_kernel_pml4(void)
{
    return kernel_pml4;
}

/* --- vmm_protect --- */

static uint64_t prot_to_vmm_flags(uint32_t prot, uint64_t existing_flags)
{
    uint64_t flags = VMM_FLAG_PRESENT;

    /* Preserve User bit from existing entry */
    if (existing_flags & VMM_FLAG_USER)
        flags |= VMM_FLAG_USER;

    /* Preserve Global bit */
    if (existing_flags & VMM_FLAG_GLOBAL)
        flags |= VMM_FLAG_GLOBAL;

    /* Preserve NX bit unless PROT_EXEC is requested */
    if (existing_flags & VMM_FLAG_NX) {
        if (!(prot & PROT_EXEC))
            flags |= VMM_FLAG_NX;
    }

    /* Preserve PKU key */
    flags |= (existing_flags & (0xFULL << 59));

    /* Preserve PAT bits (WT, UC) */
    flags |= (existing_flags & (VMM_FLAG_WRITETHROUGH | VMM_FLAG_NOCACHE));

    /* Set new protection */
    if (prot & PROT_WRITE)
        flags |= VMM_FLAG_WRITABLE;

    return flags;
}

int vmm_protect(uintptr_t cr3, uintptr_t addr, uint64_t len, uint32_t prot)
{
    if (len == 0)
        return 0;

    pte_t *pml4;
    if (cr3 == 0) {
        pml4 = kernel_pml4;
    } else {
        pml4 = pt_walk(cr3);
    }

    uintptr_t start = addr & ~((uintptr_t)VMM_PAGE_SIZE - 1);
    uintptr_t end = (addr + len + VMM_PAGE_SIZE - 1) & ~((uintptr_t)VMM_PAGE_SIZE - 1);

    for (uintptr_t va = start; va < end; va += VMM_PAGE_SIZE) {
        pte_t *pdpt = get_or_create_table(pml4, pml4_index(va), 0, 0);
        if (!pdpt)
            return -1;
        pte_t *pd = get_or_create_table(pdpt, pdpt_index(va), 0, 0);
        if (!pd)
            return -1;
        pte_t *pt = get_or_create_table(pd, pd_index(va), 0, 0);
        if (!pt)
            return -1;

        uint32_t pt_idx = pt_index(va);
        pte_t pte = pt[pt_idx];
        if (!(pte & VMM_FLAG_PRESENT))
            return -1;  /* page not mapped */

        uint64_t new_flags = prot_to_vmm_flags(prot, pte);
        uintptr_t phys = pte & PTE_ADDR_MASK;
        pt[pt_idx] = (phys & PTE_ADDR_MASK) | new_flags;
        vmm_flush_tlb(va);
    }

    return 0;
}

int vmm_protect_kernel(uintptr_t addr, uint64_t len, uint32_t prot)
{
    return vmm_protect(0, addr, len, prot);
}

/* --- vmm_get_protection --- */

static uint32_t vmm_flags_to_prot(uint64_t flags)
{
    uint32_t prot = PROT_NONE;
    if (flags & VMM_FLAG_PRESENT)
        prot |= PROT_READ;
    if (flags & VMM_FLAG_WRITABLE)
        prot |= PROT_WRITE;
    if (!(flags & VMM_FLAG_NX))
        prot |= PROT_EXEC;
    return prot;
}

uint32_t vmm_get_protection(uintptr_t cr3, uintptr_t addr)
{
    pte_t *pml4;
    if (cr3 == 0) {
        pml4 = kernel_pml4;
    } else {
        pml4 = pt_walk(cr3);
    }

    pte_t *pdpt = get_or_create_table(pml4, pml4_index(addr), 0, 0);
    if (!pdpt)
        return PROT_NONE;
    pte_t *pd = get_or_create_table(pdpt, pdpt_index(addr), 0, 0);
    if (!pd)
        return PROT_NONE;
    pte_t *pt = get_or_create_table(pd, pd_index(addr), 0, 0);
    if (!pt)
        return PROT_NONE;

    pte_t pte = pt[pt_index(addr)];
    if (!(pte & VMM_FLAG_PRESENT))
        return PROT_NONE;

    return vmm_flags_to_prot(pte);
}

uint32_t vmm_get_protection_kernel(uintptr_t addr)
{
    return vmm_get_protection(0, addr);
}

/* --- vmm_init --- */

boot_result_t vmm_init(void)
{
    /* The bootloader (bootx64.c) has already built page tables and loaded CR3.
     * We just need to capture the kernel PML4 as our walk pointer. */
    uintptr_t cr3 = read_cr3();
    kernel_pml4 = (pte_t *)mm_phys_to_hhdm(cr3);
    if (!kernel_pml4) {
        klog("VMM: failed to translate kernel CR3 to HHDM\n");
        return BOOT_FATAL;
    }

    /* Register page fault handler (ISR 14) */
    idt_set_handler(14, page_fault_handler);

    klog("VMM: initialized, kernel PML4 at %p (phys %p)\n", kernel_pml4, cr3);
    return BOOT_OK;
}

/* --- vmm_register_page_fault_handler --- */

void vmm_register_page_fault_handler(void)
{
    idt_set_handler(14, page_fault_handler);
}
