/* ============================================================================
 * boot_progress.h -- Named-stage boot progress API
 *
 * High-level wrapper over boot_progress() that adds typed stage tracking,
 * a 32-entry stage history (capped), elapsed-ms timing, and splash progress
 * forwarding. Used by panic forensics and boot timing reports.
 *
 * XREF: 01-boot-platform/TODO-14-boot-diagnostics.md
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* ---- Boot stage enum ----------------------------------------------------
 *
 * Ordered by actual boot sequence. Each stage maps to a phase, POST code,
 * splash progress percentage, and internal name. User-friendly status messages
 * are set via explicit boot_splash_status() calls before boot_stage_report().
 * ============================================================================ */

typedef enum {
    /* Phase 0 -- Critical Init (interrupts disabled) */
    BOOT_STAGE_UEFI_HANDOFF    =  0,  /* UEFI boot info parse + validation */
    BOOT_STAGE_KERNEL_STACK    =  1,  /* Boot stack validation */
    BOOT_STAGE_SERIAL_ADOPT    =  2,  /* UART reprogram from boot_info */
    BOOT_STAGE_BOOT_ARGS       =  3,  /* boot.conf / cmdline parse */
    BOOT_STAGE_UEFI_RUNTIME    =  4,  /* UEFI SetVirtualAddressMap + RT */
    BOOT_STAGE_POST_NVRAM      =  5,  /* Read prior POST, write "booting" */
    BOOT_STAGE_UEFI_VARS       =  6,  /* UEFI variable services + time */
    BOOT_STAGE_SECURE_BOOT     =  7,  /* Secure Boot state detection */
    BOOT_STAGE_TPM             =  8,  /* TPM measured boot */
    BOOT_STAGE_PMM             =  9,  /* Physical Memory Manager */
    BOOT_STAGE_VMM             = 10,  /* Virtual Memory Manager */
    BOOT_STAGE_HEAP            = 11,  /* Kernel Heap */
    BOOT_STAGE_KLOG            = 12,  /* Kernel Log (ring + serial) */
    BOOT_STAGE_CPUID           = 13,  /* CPU Feature Probe */
    BOOT_STAGE_CPU_HARDEN      = 14,  /* CPU Security Hardening (NX, etc) */
    BOOT_STAGE_PAT             = 15,  /* PAT Configuration (WC for FB) */
    BOOT_STAGE_SIMD            = 16,  /* SIMD Enable (AVX2/SSE2) */

    /* Phase 1 -- Platform Services */
    BOOT_STAGE_GDT             = 17,  /* Global Descriptor Table */
    BOOT_STAGE_IDT             = 18,  /* Interrupt Descriptor Table */
    BOOT_STAGE_XSAVE           = 19,  /* XSAVE/XCR0 Finalize */
    BOOT_STAGE_PCID            = 20,  /* CR4.PCIDE Activation */
    BOOT_STAGE_CR_PINNED       = 21,  /* CR0/CR4 Safety Pinning */
    BOOT_STAGE_ACPI            = 22,  /* ACPI Tables */
    BOOT_STAGE_LAPIC_IOAPIC    = 23,  /* Local + I/O APIC */
    BOOT_STAGE_PIC             = 24,  /* Legacy PIC Masking */
    BOOT_STAGE_RTC             = 25,  /* Real-Time Clock */
    BOOT_STAGE_TPM_TRANSPORT   = 26,  /* TPM2 Command Transport */
    BOOT_STAGE_CSPRNG          = 27,  /* Kernel CSPRNG Seed */
    BOOT_STAGE_BOOT_SEED       = 28,  /* Boot Info Seed Payload */
    BOOT_STAGE_BOOT_HL_AUTHZ   = 29,  /* Headless Enrollment Authz */
    BOOT_STAGE_TPM_CONFIRM     = 30,  /* TPM Enrollment Confirm */
    BOOT_STAGE_KEYBOARD        = 31,  /* PS/2 Keyboard */
    BOOT_STAGE_MOUSE           = 32,  /* PS/2 Mouse */
    BOOT_STAGE_FB              = 33,  /* Framebuffer Init */
    BOOT_STAGE_SPLASH          = 34,  /* Boot Splash Screen */
    BOOT_STAGE_SMBIOS          = 35,  /* SMBIOS Tables */
    BOOT_STAGE_BOOT_TIMING     = 36,  /* Boot Timing Infrastructure */
    BOOT_STAGE_FW_TABLES       = 37,  /* Firmware Tables */

    /* Phase 2 -- System Services */
    BOOT_STAGE_PCI             = 38,  /* PCI Enumeration */
    BOOT_STAGE_XHCI            = 39,  /* xHCI USB Controller */
    BOOT_STAGE_NIC             = 40,  /* Network Adapter */
    BOOT_STAGE_NET             = 41,  /* Network Stack */
    BOOT_STAGE_ATA             = 42,  /* ATA / Legacy IDE */
    BOOT_STAGE_AHCI            = 43,  /* AHCI SATA */
    BOOT_STAGE_VFS             = 44,  /* Virtual File System */
    BOOT_STAGE_PARTITION       = 45,  /* Partition Scan */
    BOOT_STAGE_BLACKBOX        = 46,  /* BlackBox Directory Skeleton */
    BOOT_STAGE_KLOG_DISK       = 47,  /* Klog Disk Logging */
    BOOT_STAGE_REGISTRY        = 48,  /* Registry */
    BOOT_STAGE_SMP             = 49,  /* SMP Bringup */
    BOOT_STAGE_NVME            = 50,  /* NVMe Controller */
    BOOT_STAGE_OB              = 51,  /* Object Manager */
    BOOT_STAGE_EX              = 52,  /* Executive Primitives */
    BOOT_STAGE_NLS             = 53,  /* National Language Support */
    BOOT_STAGE_KNF             = 54,  /* Kernel Notification Facility */
    BOOT_STAGE_QUOTA           = 55,  /* Resource Quota */
    BOOT_STAGE_ACPI_PM         = 56,  /* ACPI Power Management */
    BOOT_STAGE_ACPI_EC         = 57,  /* ACPI Embedded Controller */

    /* Phase 3 -- User Platform / Desktop */
    BOOT_STAGE_SCHED           = 58,  /* Scheduler */
    BOOT_STAGE_WQ              = 59,  /* Work Queues */
    BOOT_STAGE_IPC             = 60,  /* IPC Primitives */
    BOOT_STAGE_EXEC            = 61,  /* Binary Execution */
    BOOT_STAGE_FONTS           = 62,  /* Font Loading */
    BOOT_STAGE_ICONS           = 63,  /* Icon Loading */
    BOOT_STAGE_CURSORS         = 64,  /* Cursor Loading */
    BOOT_STAGE_WALLPAPER       = 65,  /* Wallpaper Loading */
    BOOT_STAGE_DESKTOP         = 66,  /* Desktop Compositor */
    BOOT_STAGE_COMPOSITOR      = 67,  /* Compositor Running */

    /* Deferred Init */
    BOOT_STAGE_DEFERRED        = 68,  /* Deferred Init Start */
    BOOT_STAGE_DEFERRED_NET    = 69,  /* Deferred Network */
    BOOT_STAGE_DEFERRED_INPUT  = 70,  /* Deferred Input */

    BOOT_STAGE_TIMER           = 71,  /* System Timer / PIT kickoff */
    BOOT_STAGE_CPU_AUDIT       = 72,  /* Per-CPU audit after SMP bringup */
    BOOT_STAGE_SYS_SVC         = 73,  /* System services registry/callbacks */

    BOOT_STAGE_COUNT           = 74,
} boot_stage_t;

/* ---- History entry ------------------------------------------------------ */

#define BOOT_STAGE_HISTORY_MAX  32

typedef struct {
    boot_stage_t stage;
    uint64_t     tsc;          /* raw TSC at report time */
    uint32_t     elapsed_ms;   /* ms since KERNEL_ENTRY */
    const char  *msg;          /* short description */
} boot_stage_entry_t;

/* ---- API ---------------------------------------------------------------- */

/* Report a boot stage milestone. Calls boot_progress(), records history,
 * forwards to boot_splash_status() if splash is active. */
void boot_stage_report(boot_stage_t stage, const char *msg);

/* Returns milliseconds since BOOT_STAGE_KERNEL_ENTRY was reported.
 * Returns 0 if TSC frequency is unknown or kernel entry not yet reported. */
uint32_t boot_get_elapsed_ms(void);

/* Get the stage history array. *out_count = number of valid entries (<=32). */
const boot_stage_entry_t *boot_stage_history_get(uint32_t *out_count);

/* Lightweight refresh for timer callbacks -- re-sends the last stage
 * message to boot_splash_status() without recording a new entry. */
void boot_progress_poll(void);

/* Write boot timeline. Path resolution: primary is
 * `X:\Perf\boot-timeline.json` when the BlackBox partition is mounted
 * (klog_using_blackbox);
 * fallback is `C:\Impossible\System\Logs\boot-timeline.json` if BlackBox
 * is unavailable. JSON array of records: FPDT firmware-phase entries
 * first (source="fpdt", unreliable=true on zero/garbage records), then
 * bootloader+kernel TSC steps (source="tsc"). Each record carries
 * {stage, phase, post, start_ms, duration_ms, target_ms, source,
 * unreliable}; target_ms is the per-step boot_perf_budget target
 * (0 when the step has no budget row). On a short write the writer
 * attempts to re-truncate the file to empty (best-effort fail-closed);
 * if that recovery open also fails a malformed JSON prefix can remain,
 * so consumers must treat both an empty and an unparseable timeline
 * file as no-data for that boot. See docs/boot/boot-timeline-schema.md.
 * When FPDT is reliable, all start_ms values are ms-since-firmware-reset
 * so FPDT and TSC entries form one monotonic timeline; when unreliable,
 * FPDT entries collapse to start_ms=0 with unreliable=true, and TSC
 * entries fall back to ms-since-bl_entry (also stamped unreliable=true
 * so consumers cannot mistake fallback for absolute time).
 * Contract pinned by 01-boot-platform/TODO-04 firmware-table-platform-inventory
 * (item: "Export JSON to X:\Perf\boot-timeline.json"). */
void boot_timeline_dump_json(void);

/* Render 4-digit hex POST code at native 8 px scale in top-right corner.
 * Writes I/O port 0x80 (high byte) for hardware POST cards.
 * Skips pixel writes if SUBSYS_FB not ready. */
void post_display16(uint16_t code);
