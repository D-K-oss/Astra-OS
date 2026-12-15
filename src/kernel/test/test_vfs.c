/* ============================================================================
 * test_vfs.c -- VFS unit tests
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/fs/vfs.h"
#include "kernel/fs/mbr.h"
#include "kernel/fs/gpt.h"
#include "kernel/types.h"
#include "libc/string.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/nt_file.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/nt/zw.h"
#include "kernel/ob/ob_file.h"
#include "kernel/sched/task.h"

/* The kernel test image sits at its USER_BASE ceiling, so this file's test
 * code is optimised for size; the code under test keeps -O2. */
#pragma clang attribute push (__attribute__((minsize)), apply_to = function)

/* Test: create, write, read, close a file */
static void test_vfs_file_roundtrip(void)
{
    /* Create a test file on IXFS (root filesystem) */
    int rc = vfs_create("C:\\astraos\\test_unit.tmp", VFS_FILE);
    TEST_ASSERT(rc == 0, "vfs_create test file succeeds");

    struct vfs_node *f = vfs_open("C:\\astraos\\test_unit.tmp", 0);
    TEST_ASSERT(f != NULL, "vfs_open test file returns non-NULL");

    if (f) {
        /* Write test data */
        const uint8_t data[] = "Hello, test!";
        rc = vfs_write(f, 0, sizeof(data), data);
        TEST_ASSERT(rc >= 0, "vfs_write succeeds");

        /* Read it back */
        uint8_t buf[32];
        for (uint32_t i = 0; i < sizeof(buf); i++) buf[i] = 0;
        rc = vfs_read(f, 0, sizeof(data), buf);
        TEST_ASSERT(rc >= 0, "vfs_read succeeds");
        TEST_ASSERT(buf[0] == 'H' && buf[5] == ',', "vfs_read returns correct data");

        vfs_close(f);
    }

    /* Clean up */
    vfs_unlink("C:\\astraos\\test_unit.tmp");
}

/* Test: open nonexistent file returns NULL */
static void test_vfs_open_nonexistent(void)
{
    struct vfs_node *f = vfs_open("C:\\astraos\\nonexistent_xyzzy.tmp", 0);
    TEST_ASSERT(f == NULL, "vfs_open nonexistent file returns NULL");
}

/* Test: create and delete directory */
static void test_vfs_mkdir_rmdir(void)
{
    int rc = vfs_create("C:\\astraos\\test_dir_unit", VFS_DIRECTORY);
    TEST_ASSERT(rc == 0, "vfs_create directory succeeds");

    /* Verify it exists by opening */
    struct vfs_node *d = vfs_open("C:\\astraos\\test_dir_unit", 0);
    TEST_ASSERT(d != NULL, "created directory is openable");
    if (d) vfs_close(d);

    /* Clean up */
    rc = vfs_unlink("C:\\astraos\\test_dir_unit");
    TEST_ASSERT(rc == 0, "vfs_unlink directory succeeds");
}

/* ---- Bulletproofing: VFS + partition constants ---- */

static void test_vfs_drive_constants(void)
{

    /* drive_index rejects letters outside A-Z via vfs_is_mounted returning 0 */
    TEST_ASSERT(vfs_is_mounted('Z') == 0 || vfs_is_mounted('Z') == 1,
                "Z is a valid drive letter (mounted or not)");
    /* '[' is the character after 'Z' -- should be rejected */
    TEST_ASSERT(vfs_is_mounted('[') == 0, "[ (after Z) rejected as drive letter");
    TEST_ASSERT(vfs_is_mounted('@') == 0, "@ (before A) rejected as drive letter");
}

/* ---- VFS_O_TRUNC end-to-end ------------------------------------------ */

/* Helper: write `len` bytes of `pattern` at offset 0 of `path`. */
static void vfs_test_write_n(const char *path, uint8_t pattern, uint32_t len)
{
    struct vfs_node *f = vfs_open(path,
                                  VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    if (!f) return;
    uint8_t buf[64];
    uint32_t off = 0;
    while (off < len) {
        uint32_t chunk = (len - off > sizeof(buf)) ? sizeof(buf) : len - off;
        for (uint32_t i = 0; i < chunk; i++) buf[i] = pattern;
        vfs_write(f, off, chunk, buf);
        off += chunk;
    }
    vfs_close(f);
}

/* Long file written, reopened with TRUNC + shorter payload, read back at
 * exactly the shorter size with no stale tail bytes. */
static void test_vfs_o_trunc_ixfs_shrinks(void)
{
    const char *path = "C:\\astraos\\test_trunc_ixfs.tmp";

    vfs_test_write_n(path, 0xAA, 256);

    struct vfs_node *f = vfs_open(path,
                                  VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    TEST_ASSERT(f != NULL, "VFS_O_TRUNC reopen succeeds");
    if (!f) { vfs_unlink(path); return; }

    uint8_t shorter[32];
    for (uint32_t i = 0; i < sizeof(shorter); i++) shorter[i] = 0xBB;
    int wrote = vfs_write(f, 0, sizeof(shorter), shorter);
    TEST_ASSERT(wrote == (int)sizeof(shorter), "short write returns 32");
    vfs_close(f);

    struct vfs_node *r = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(r != NULL, "post-TRUNC reopen for read succeeds");
    if (r) {
        TEST_ASSERT_EQ((uint64_t)r->size, (uint64_t)32u,
                       "TRUNC + short write yields exact-size 32");
        uint8_t verify[64];
        for (uint32_t i = 0; i < sizeof(verify); i++) verify[i] = 0;
        int got = vfs_read(r, 0, sizeof(shorter), verify);
        TEST_ASSERT(got == (int)sizeof(shorter), "read back 32 bytes");
        int all_bb = 1;
        for (uint32_t i = 0; i < sizeof(shorter); i++)
            if (verify[i] != 0xBB) { all_bb = 0; break; }
        TEST_ASSERT(all_bb, "no stale 0xAA tail bytes");
        vfs_close(r);
    }

    vfs_unlink(path);
}

/* VFS_O_TRUNC without VFS_O_WRITE returns NULL on FILES. */
static void test_vfs_o_trunc_no_write_rejected(void)
{
    const char *path = "C:\\astraos\\test_trunc_no_write.tmp";
    vfs_test_write_n(path, 0xCC, 16);

    struct vfs_node *f = vfs_open(path, VFS_O_READ | VFS_O_TRUNC);
    TEST_ASSERT(f == NULL, "TRUNC + READ-only rejects with NULL");

    struct vfs_node *r = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(r != NULL, "file survives rejected TRUNC");
    if (r) {
        TEST_ASSERT_EQ((uint64_t)r->size, (uint64_t)16u,
                       "rejected TRUNC did NOT shrink file");
        vfs_close(r);
    }
    vfs_unlink(path);
}

/* Read-only directory open with stray TRUNC bit -- TRUNC is masked at
 * the VFS layer (directory mask runs before the WRITE-required check),
 * so the open succeeds and the directory is preserved. */
static void test_vfs_o_trunc_directory_read_only_masked(void)
{
    const char *dir_path = "C:\\astraos\\test_trunc_ro_dir";
    int rc = vfs_create(dir_path, VFS_DIRECTORY);
    TEST_ASSERT(rc == 0, "create test directory");

    struct vfs_node *d = vfs_open(dir_path, VFS_O_READ | VFS_O_TRUNC);
    TEST_ASSERT(d != NULL, "READ + TRUNC on directory returns non-NULL");
    if (d) vfs_close(d);

    struct vfs_node *d2 = vfs_open(dir_path, VFS_O_READ);
    TEST_ASSERT(d2 != NULL, "directory survives masked TRUNC");
    if (d2) vfs_close(d2);

    vfs_unlink(dir_path);
}

/* VFS_O_TRUNC on a directory is silently masked at the VFS layer. */
static void test_vfs_o_trunc_directory_silently_masked(void)
{
    const char *dir_path = "C:\\astraos\\test_trunc_dir";
    int rc = vfs_create(dir_path, VFS_DIRECTORY);
    TEST_ASSERT(rc == 0, "create test directory");

    struct vfs_node *d = vfs_open(dir_path, VFS_O_WRITE | VFS_O_TRUNC);
    /* IXFS dir-open hook may reject WRITE on dirs. Pin only "TRUNC was
     * masked, not enacted" -- the dir still exists either way. */
    if (d) vfs_close(d);

    struct vfs_node *d2 = vfs_open(dir_path, VFS_O_READ);
    TEST_ASSERT(d2 != NULL, "directory survives TRUNC attempt");
    if (d2) vfs_close(d2);

    vfs_unlink(dir_path);
}

/* FAT32 lowercase-LFN TRUNC round-trip. Unblocked by the sector-cache
 * coherence overlays in fat32_read/write_sectors_multi (the
 * fat32_zero_cluster cache-vs-direct-write gap that previously zeroed
 * freshly created files). Exercises: LFN create on FAT32, TRUNC reopen
 * via cached SFN, shrink, exact-size + no-stale-tail read-back. */
static void test_vfs_o_trunc_fat32_lowercase_lfn(void)
{
    const char *path = "X:\\Boot\\trunc_lfn_roundtrip.tmp";

    if (!vfs_is_mounted('X')) {
        TEST_SKIP("X: (FAT32 BlackBox) not mounted on this platform");
        return;
    }

    vfs_test_write_n(path, 0xAA, 256);

    struct vfs_node *f = vfs_open(path,
                                  VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    TEST_ASSERT(f != NULL, "FAT32 VFS_O_TRUNC reopen succeeds");
    if (!f) { vfs_unlink(path); return; }

    uint8_t shorter[32];
    for (uint32_t i = 0; i < sizeof(shorter); i++) shorter[i] = 0xBB;
    int wrote = vfs_write(f, 0, sizeof(shorter), shorter);
    TEST_ASSERT(wrote == (int)sizeof(shorter), "FAT32 short write returns 32");
    vfs_close(f);

    struct vfs_node *r = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(r != NULL, "FAT32 post-TRUNC reopen for read succeeds");
    if (r) {
        TEST_ASSERT_EQ((uint64_t)r->size, (uint64_t)32u,
                       "FAT32 TRUNC + short write yields exact-size 32");
        uint8_t verify[64];
        for (uint32_t i = 0; i < sizeof(verify); i++) verify[i] = 0;
        int got = vfs_read(r, 0, sizeof(shorter), verify);
        TEST_ASSERT(got == (int)sizeof(shorter), "FAT32 read back 32 bytes");
        int all_bb = 1;
        for (uint32_t i = 0; i < sizeof(shorter); i++)
            if (verify[i] != 0xBB) { all_bb = 0; break; }
        TEST_ASSERT(all_bb, "FAT32 no stale 0xAA tail (cache coherent)");
        vfs_close(r);
    }

    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_unlink(path), 0u,
                   "FAT32 LFN unlink succeeds (LFN-aware delete)");
}

/* IXFS rejects vfs_rename_ex REPLACE_EXISTING explicitly. */
static void test_vfs_rename_replace_ixfs_rejects(void)
{
    const char *src = "C:\\astraos\\rn_src.tmp";
    const char *dst = "C:\\astraos\\rn_dst.tmp";
    vfs_test_write_n(src, 0xAA, 16);
    vfs_test_write_n(dst, 0xBB, 16);

    int rc = vfs_rename_ex(src, dst, VFS_RENAME_REPLACE_EXISTING);
    /* Cast int->uint32_t first to avoid sign-extending -1 to a 64-bit
     * 0xFFFFFFFFFFFFFFFF; the assert helper takes uint64_t. */
    TEST_ASSERT_EQ((uint64_t)(uint32_t)rc, (uint64_t)(uint32_t)-1,
                   "IXFS rejects REPLACE_EXISTING with -1");

    struct vfs_node *a = vfs_open(src, VFS_O_READ);
    struct vfs_node *b = vfs_open(dst, VFS_O_READ);
    TEST_ASSERT(a != NULL, "src still openable after rejected replace");
    TEST_ASSERT(b != NULL, "dst still openable after rejected replace");
    if (a) vfs_close(a);
    if (b) vfs_close(b);

    vfs_unlink(src);
    vfs_unlink(dst);
}

/* Legacy 2-arg vfs_rename still routes correctly through vfs_rename_ex shim. */
static void test_vfs_rename_legacy_no_flag_ixfs(void)
{
    const char *src = "C:\\astraos\\rn_legacy_src.tmp";
    const char *dst = "C:\\astraos\\rn_legacy_dst.tmp";
    vfs_test_write_n(src, 0xCD, 8);
    vfs_unlink(dst);

    int rc = vfs_rename(src, dst);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)0u,
                   "legacy vfs_rename returns 0 with no dst collision");

    struct vfs_node *r = vfs_open(dst, VFS_O_READ);
    TEST_ASSERT(r != NULL, "renamed file readable at new path");
    if (r) vfs_close(r);

    vfs_unlink(dst);
    vfs_unlink(src);
}

/* VFS_RENAME_REPLACE_EXISTING flag-bit consistency. */
static void test_vfs_rename_replace_flag_bit(void)
{
    TEST_ASSERT(VFS_RENAME_REPLACE_EXISTING != 0,
                "REPLACE_EXISTING flag is non-zero");
    TEST_ASSERT((VFS_RENAME_REPLACE_EXISTING & 0xFFFF0000u) == 0,
                "REPLACE_EXISTING fits in low 16 bits");
}

/* ---- Delete-on-close (TODO-04 s9) ------------------------------------- */

/* Generic VFS DELETE_ON_CLOSE: a second open is refused while the marked
 * node is open, and closing the last handle unlinks the file. Runs on IXFS. */
static void test_vfs_delete_on_close_ixfs(void)
{
    const char *path = "C:\\astraos\\test_delclose_ixfs.tmp";

    vfs_unlink(path);
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_create(path, VFS_FILE), 0u,
                   "create delete-on-close file");

    struct vfs_node *f = vfs_open(path, VFS_O_WRITE | VFS_O_DELETE_ON_CLOSE);
    TEST_ASSERT(f != NULL, "open with VFS_O_DELETE_ON_CLOSE succeeds");
    if (!f) { vfs_unlink(path); return; }

    TEST_ASSERT(vfs_open(path, VFS_O_READ) == NULL,
                "second open on a pending node is refused");
    TEST_ASSERT(vfs_open(path, VFS_O_DELETE_ON_CLOSE) == NULL,
                "repeat DELETE_ON_CLOSE open is refused");

    vfs_close(f);

    struct vfs_stat st;
    TEST_ASSERT(vfs_stat(path, &st) != 0,
                "file is gone after the last delete-on-close handle");
    vfs_unlink(path);
}

/* A directory's delete-on-close has to go through the parent's rmdir: FAT32's
 * unlink refuses a directory, so the last close used to leave the entry on
 * disk. Covers IXFS and FAT32 when it is mounted. */
static void test_vfs_delete_on_close_directory(void)
{
    static const char *paths[] = {
        "C:\\astraos\\test_delclose_dir",
        "X:\\Boot\\nt_delclose_dir",
    };
    uint32_t i;

    for (i = 0; i < 2; i++) {
        const char *path = paths[i];
        struct vfs_node *d;
        struct vfs_stat st;
        int created;

        if (path[0] == 'X' && !vfs_is_mounted('X'))
            continue;

        vfs_rmdir(path);
        created = vfs_create(path, VFS_DIRECTORY);
        TEST_ASSERT_EQ((uint64_t)(uint32_t)created, 0u,
                       "create delete-on-close directory");
        if (created != 0)
            continue;

        d = vfs_open(path, VFS_O_READ | VFS_O_DELETE_ON_CLOSE);
        TEST_ASSERT(d != NULL,
                    "open directory with DELETE_ON_CLOSE succeeds");
        if (!d) {
            vfs_rmdir(path);
            continue;
        }

        vfs_close(d);
        TEST_ASSERT(vfs_stat(path, &st) != 0,
                    "directory is gone after the last delete-on-close handle");
        vfs_rmdir(path);   /* no-op if the delete already happened */
    }
}

/* --- vfs_close_as: per-handle close and delete dispatch (mock driver) ---- */

/* Nodes live on the test stack: a struct vfs_node is large enough that two
 * static ones pushed the kernel BSS across USER_BASE. */
static struct vfs_node *s_close_mock_child;
static int s_mock_close_ref = -1;
static int s_mock_unlink_ref = -1;
static int s_mock_unlink_calls;
static int s_mock_rmdir_calls;

static int mock_close_op(struct vfs_node *node)
{
    s_mock_close_ref = (int)node->ref_count;
    return 0;
}

static int mock_unlink_op(struct vfs_node *parent, const char *name)
{
    (void)parent;
    (void)name;
    s_mock_unlink_calls++;
    s_mock_unlink_ref = (int)s_close_mock_child->ref_count;
    return 0;
}

static int mock_rmdir_op(struct vfs_node *parent, const char *name)
{
    (void)parent;
    (void)name;
    s_mock_rmdir_calls++;
    return 0;
}

static struct vfs_ops s_close_mock_ops = {
    .close  = mock_close_op,
    .unlink = mock_unlink_op,
    .rmdir  = mock_rmdir_op,
};

/* The driver's close must run while the closing handle still holds the node,
 * and a directory's delete-on-close must go through rmdir (FAT32's unlink
 * refuses a directory). */
static void test_vfs_close_holds_node_and_dispatches(void)
{
    struct vfs_node parent;
    struct vfs_node child;

    memset(&parent, 0, sizeof(parent));
    memset(&child, 0, sizeof(child));
    parent.type = VFS_DIRECTORY;
    parent.ops = &s_close_mock_ops;
    strcpy(child.name, "mock.tmp");
    s_close_mock_child = &child;

    child.type = VFS_FILE;
    child.ops = &s_close_mock_ops;
    child.parent = &parent;
    child.ref_count = 1;
    s_mock_close_ref = -1;
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_close(&child), 0u,
                   "file close");
    TEST_ASSERT_EQ((uint64_t)(uint32_t)s_mock_close_ref, 1u,
                   "close sees node held");
    TEST_ASSERT_EQ((uint64_t)child.ref_count, 0u,
                   "ref drops after close");

    /* A file's delete-on-close unlinks while the last handle still holds the
     * node; the reference can only drop afterwards. */
    child.type = VFS_FILE;
    child.ref_count = 1;
    child.delete_on_close = 1;
    s_mock_unlink_calls = 0;
    s_mock_rmdir_calls = 0;
    s_mock_unlink_ref = -1;
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_close(&child), 0u,
                   "file delclose");
    TEST_ASSERT_EQ((uint64_t)s_mock_unlink_calls, 1u,
                   "file unlinks");
    TEST_ASSERT_EQ((uint64_t)s_mock_rmdir_calls, 0u,
                   "file not rmdir");
    TEST_ASSERT_EQ((uint64_t)(uint32_t)s_mock_unlink_ref, 1u,
                   "unlink sees node held");
    TEST_ASSERT_EQ((uint64_t)child.ref_count, 0u,
                   "ref drops after unlink");

    child.type = VFS_DIRECTORY;
    child.ref_count = 1;
    child.delete_on_close = 1;
    s_mock_unlink_calls = 0;
    s_mock_rmdir_calls = 0;
    s_mock_unlink_ref = -1;
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_close(&child), 0u,
                   "dir close");
    TEST_ASSERT_EQ((uint64_t)s_mock_rmdir_calls, 1u,
                   "dir rmdirs");
    TEST_ASSERT_EQ((uint64_t)s_mock_unlink_calls, 0u,
                   "dir not unlink");
    TEST_ASSERT_EQ((uint64_t)child.delete_on_close, 0u,
                   "delclose cleared");
    TEST_ASSERT_EQ((uint64_t)child.ref_count, 0u,
                   "ref drops after rmdir");
    s_close_mock_child = (struct vfs_node *)0;
}

/* Closing one handle must release its own share entry. The node's
 * last-open flags belong to the most recent opener, not to this close. */
static void test_vfs_close_as_releases_own_share_slot(void)
{
    const char *path = "C:\\astraos\\test_close_as.tmp";
    uint32_t bflags = VFS_O_WRITE | (VFS_SHARE_READ << 8);
    struct vfs_node *a, *b, *c;

    vfs_unlink(path);
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_create(path, VFS_FILE), 0u,
                   "create close_as test file");

    a = vfs_open(path, VFS_O_READ);
    b = vfs_open(path, bflags);
    TEST_ASSERT(a != NULL, "reader opens");
    TEST_ASSERT(b != NULL, "writer sharing only reads opens");
    if (!a || !b) {
        if (a) vfs_close_as(a, VFS_O_READ);
        if (b) vfs_close_as(b, bflags);
        vfs_unlink(path);
        return;
    }

    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_close_as(a, VFS_O_READ), 0u,
                   "reader closes with its own flags");

    /* B's read-only share must still refuse a writer. If A's close matched
     * by the node's last-open flags it would have released B's slot. */
    c = vfs_open(path, VFS_O_WRITE);
    TEST_ASSERT(c == NULL,
                "writer still refused after the reader closes");
    if (c) vfs_close(c);

    vfs_close_as(b, bflags);
    c = vfs_open(path, VFS_O_WRITE);
    TEST_ASSERT(c != NULL, "writer succeeds after the sharing handle closes");
    if (c) vfs_close(c);
    vfs_unlink(path);
}

/* Build OBJECT_ATTRIBUTES over an ASCII path (ASCII-in-char convention used
 * by the NT file handlers, see oa_extract_path and test_alpc). */
static void vfs_test_oa(char *path, UNICODE_STRING *us,
                        OBJECT_ATTRIBUTES *oa)
{
    uint32_t n = (uint32_t)strlen(path);

    us->Length        = (uint16_t)n;
    us->MaximumLength = (uint16_t)(n + 1);
    us->_pad          = 0;
    us->Buffer        = (uint16_t *)path;
    InitializeObjectAttributes(oa, us, 0, (HANDLE)0, (void *)0);
}

/* Build OBJECT_ATTRIBUTES over a real UTF-16 path (the convention used by
 * NtDeleteFile's nt_wname_to_ascii decoder, unlike oa_extract_path). */
static void vfs_test_oa_wide(char *path, uint16_t *w, uint32_t wcap,
                             UNICODE_STRING *us, OBJECT_ATTRIBUTES *oa)
{
    uint32_t n = 0;

    while (path[n] && n + 1 < wcap) {
        w[n] = (uint16_t)(uint8_t)path[n];
        n++;
    }
    w[n] = 0;
    us->Length        = (uint16_t)(n * 2);
    us->MaximumLength = (uint16_t)((n + 1) * 2);
    us->_pad          = 0;
    us->Buffer        = w;
    InitializeObjectAttributes(oa, us, 0, (HANDLE)0, (void *)0);
}

/* NT end-to-end: NtCreateFile(FILE_DELETE_ON_CLOSE) -> any subsequent open
 * (including one repeating DELETE_ON_CLOSE) and NtDeleteFile report
 * STATUS_DELETE_PENDING; NtClose of the last handle deletes the file. */
static void test_nt_delete_pending_status(void)
{
    char path[] = "C:\\astraos\\test_nt_delclose.tmp";
    uint16_t wpath[VFS_MAX_PATH];
    UNICODE_STRING us;
    UNICODE_STRING wus;
    OBJECT_ATTRIBUTES oa;
    OBJECT_ATTRIBUTES woa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = INVALID_HANDLE_VALUE;
    HANDLE h2 = INVALID_HANDLE_VALUE;
    NTSTATUS st;
    uint64_t delopt = (uint64_t)((uint32_t)FILE_DELETE_ON_CLOSE << 16);

    vfs_unlink(path);
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_create(path, VFS_FILE), 0u,
                   "create NT delete-on-close file");
    vfs_test_oa(path, &us, &oa);
    vfs_test_oa_wide(path, wpath, VFS_MAX_PATH, &wus, &woa);

    st = ssdt_dispatch(SSDT_NtCreateFile, (uint64_t)&h,
                       (uint64_t)GENERIC_WRITE, (uint64_t)&oa,
                       (uint64_t)&iosb, (uint64_t)FILE_OPEN, delopt);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS,
                   "NtCreateFile(FILE_DELETE_ON_CLOSE) succeeds");
    TEST_ASSERT(h != INVALID_HANDLE_VALUE,
                "delete-on-close handle is valid");

    /* Second open, without the flag. */
    st = ssdt_dispatch(SSDT_NtCreateFile, (uint64_t)&h2,
                       (uint64_t)GENERIC_READ, (uint64_t)&oa,
                       (uint64_t)&iosb, (uint64_t)FILE_OPEN, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_DELETE_PENDING,
                   "second NtCreateFile returns STATUS_DELETE_PENDING");
    TEST_ASSERT_EQ((uint32_t)iosb.Status, (uint32_t)STATUS_DELETE_PENDING,
                   "IOSB also carries STATUS_DELETE_PENDING");
    TEST_ASSERT(h2 == INVALID_HANDLE_VALUE,
                "rejected open does not return a handle");

    /* Repeat with DELETE_ON_CLOSE must not extend the lifetime either. */
    st = ssdt_dispatch(SSDT_NtCreateFile, (uint64_t)&h2,
                       (uint64_t)GENERIC_WRITE, (uint64_t)&oa,
                       (uint64_t)&iosb, (uint64_t)FILE_OPEN, delopt);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_DELETE_PENDING,
                   "repeat DELETE_ON_CLOSE open returns DELETE_PENDING");

    /* NtDeleteFile on the pending name is not a NOT_FOUND. */
    st = ssdt_dispatch(SSDT_NtDeleteFile, (uint64_t)&woa, 0, 0, 0, 0, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_DELETE_PENDING,
                   "NtDeleteFile on a pending name returns DELETE_PENDING");

    /* Renaming a pending file would move the name out from under the
     * path-keyed registry; refuse instead of silently dropping the deferred
     * unlink. */
    {
        FILE_RENAME_INFORMATION ri;
        const char *newname = "test_nt_delclose_ren.tmp";
        uint32_t nn = (uint32_t)strlen(newname);
        uint32_t k;

        memset(&ri, 0, sizeof(ri));
        ri.FileNameLength = nn * 2;
        for (k = 0; k < nn; k++)
            ri.FileName[k] = (uint16_t)(uint8_t)newname[k];
        st = ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)h,
                           (uint64_t)&iosb, (uint64_t)&ri,
                           (uint64_t)(20 + nn * 2),
                           (uint64_t)FileRenameInformation, 0);
        TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_ACCESS_DENIED,
                       "rename of a delete-pending file is refused");
    }

    if (h != INVALID_HANDLE_VALUE) {
        st = ZwClose((uint64_t)h);
        TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS,
                       "NtClose of the last handle succeeds");
    }

    struct vfs_stat vst;
    TEST_ASSERT(vfs_stat(path, &vst) != 0,
                "NT file is gone after the last handle closes");
    TEST_ASSERT_EQ((uint64_t)(uint32_t)ob_file_delete_pending(path), 0u,
                   "NT pending path cleared after the unlink");
    vfs_unlink(path);
}

/* Rename then FileDispositionInformation(TRUE) through the same handle: the
 * handle's canonical path is stale, so the path-keyed pending registry cannot
 * represent the request. It must fail closed instead of silently dropping the
 * delete; the renamed file survives. */
static void test_nt_disposition_after_rename(void)
{
    char path[] = "C:\\astraos\\test_nt_ren_stale.tmp";
    char newpath[] = "C:\\astraos\\test_nt_ren_stale2.tmp";
    const char *newname = "test_nt_ren_stale2.tmp";
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = INVALID_HANDLE_VALUE;
    NTSTATUS st;
    FILE_RENAME_INFORMATION ri;
    FILE_DISPOSITION_INFORMATION di;
    uint32_t nn, k;

    vfs_unlink(path);
    vfs_unlink(newpath);
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_create(path, VFS_FILE), 0u,
                   "create rename+disposition test file");
    vfs_test_oa(path, &us, &oa);

    st = ssdt_dispatch(SSDT_NtCreateFile, (uint64_t)&h,
                       (uint64_t)GENERIC_WRITE, (uint64_t)&oa,
                       (uint64_t)&iosb, (uint64_t)FILE_OPEN, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS,
                   "open rename+disposition test file");
    TEST_ASSERT(h != INVALID_HANDLE_VALUE, "rename test handle is valid");

    memset(&ri, 0, sizeof(ri));
    nn = (uint32_t)strlen(newname);
    ri.FileNameLength = nn * 2;
    for (k = 0; k < nn; k++)
        ri.FileName[k] = (uint16_t)(uint8_t)newname[k];
    st = ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)h,
                       (uint64_t)&iosb, (uint64_t)&ri,
                       (uint64_t)(20 + nn * 2),
                       (uint64_t)FileRenameInformation, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS,
                   "rename through an open handle succeeds");

    di.DeleteFile = 1;
    st = ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)h,
                       (uint64_t)&iosb, (uint64_t)&di,
                       (uint64_t)sizeof(di),
                       (uint64_t)FileDispositionInformation, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_ACCESS_DENIED,
                   "disposition after rename fails closed");

    if (h != INVALID_HANDLE_VALUE)
        (void)ZwClose((uint64_t)h);

    struct vfs_stat vst;
    TEST_ASSERT(vfs_stat(path, &vst) != 0,
                "old name is gone after the rename");
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_stat(newpath, &vst), 0u,
                   "renamed file survives (delete was not silently dropped)");
    TEST_ASSERT_EQ((uint64_t)(uint32_t)ob_file_delete_pending(newpath), 0u,
                   "denied disposition left no pending marker");
    vfs_unlink(newpath);
}

/* FAT32 NT delete-on-close: the OB path registry (not the VFS node state)
 * carries the pending marker across FAT32's directory-cache rebuilds. */
static void test_nt_delete_pending_fat32(void)
{
    char path[] = "X:\\Boot\\nt_delclose_unit.tmp";
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = INVALID_HANDLE_VALUE;
    HANDLE h2 = INVALID_HANDLE_VALUE;
    NTSTATUS st;
    uint64_t delopt = (uint64_t)((uint32_t)FILE_DELETE_ON_CLOSE << 16);

    if (!vfs_is_mounted('X')) {
        TEST_SKIP("X: (FAT32 BlackBox) not mounted on this platform");
        return;
    }

    vfs_unlink(path);
    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_create(path, VFS_FILE), 0u,
                   "FAT32 create NT delete-on-close file");
    vfs_test_oa(path, &us, &oa);

    st = ssdt_dispatch(SSDT_NtCreateFile, (uint64_t)&h,
                       (uint64_t)GENERIC_WRITE, (uint64_t)&oa,
                       (uint64_t)&iosb, (uint64_t)FILE_OPEN, delopt);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS,
                   "FAT32 NtCreateFile(FILE_DELETE_ON_CLOSE) succeeds");
    TEST_ASSERT(h != INVALID_HANDLE_VALUE,
                "FAT32 delete-on-close handle is valid");

    st = ssdt_dispatch(SSDT_NtCreateFile, (uint64_t)&h2,
                       (uint64_t)GENERIC_READ, (uint64_t)&oa,
                       (uint64_t)&iosb, (uint64_t)FILE_OPEN, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_DELETE_PENDING,
                   "FAT32 second open returns STATUS_DELETE_PENDING");

    if (h != INVALID_HANDLE_VALUE) {
        st = ZwClose((uint64_t)h);
        TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS,
                       "FAT32 NtClose of the last handle succeeds");
    }

    struct vfs_stat vst;
    TEST_ASSERT(vfs_stat(path, &vst) != 0,
                "FAT32 file is gone after the last handle closes");
    TEST_ASSERT_EQ((uint64_t)(uint32_t)ob_file_delete_pending(path), 0u,
                   "FAT32 pending path cleared after the unlink");
    vfs_unlink(path);
}

/* Registration */
void test_register_vfs(void)
{
    test_suite_register_cat("VFS: file roundtrip", test_vfs_file_roundtrip, TEST_CAT_FS);
    test_suite_register_cat("VFS: open nonexistent", test_vfs_open_nonexistent, TEST_CAT_FS);
    test_suite_register_cat("VFS: mkdir+rmdir", test_vfs_mkdir_rmdir, TEST_CAT_FS);
    test_suite_register_cat("VFS: drive letter range", test_vfs_drive_constants, TEST_CAT_FS);
    test_suite_register_cat("VFS: O_TRUNC shrinks (IXFS, no stale tail)",
        test_vfs_o_trunc_ixfs_shrinks, TEST_CAT_FS);
    test_suite_register_cat("VFS: O_TRUNC without O_WRITE rejected",
        test_vfs_o_trunc_no_write_rejected, TEST_CAT_FS);
    test_suite_register_cat("VFS: O_TRUNC on directory silently masked",
        test_vfs_o_trunc_directory_silently_masked, TEST_CAT_FS);
    test_suite_register_cat("VFS: READ + O_TRUNC on directory preserves dir",
        test_vfs_o_trunc_directory_read_only_masked, TEST_CAT_FS);
    test_suite_register_cat("VFS: O_TRUNC + write on FAT32 lowercase-LFN name",
        test_vfs_o_trunc_fat32_lowercase_lfn, TEST_CAT_FS);
    test_suite_register_cat("VFS: rename REPLACE_EXISTING rejected by IXFS",
        test_vfs_rename_replace_ixfs_rejects, TEST_CAT_FS);
    test_suite_register_cat("VFS: legacy vfs_rename routes via _ex shim",
        test_vfs_rename_legacy_no_flag_ixfs, TEST_CAT_FS);
    test_suite_register_cat("VFS: rename REPLACE_EXISTING flag bit",
        test_vfs_rename_replace_flag_bit, TEST_CAT_FS);
    test_suite_register_cat("VFS: delete-on-close defers unlink (IXFS)",
        test_vfs_delete_on_close_ixfs, TEST_CAT_FS);
    test_suite_register_cat("VFS: delclose dir via rmdir",
        test_vfs_delete_on_close_directory, TEST_CAT_FS);
    test_suite_register_cat("VFS: close order + rmdir",
        test_vfs_close_holds_node_and_dispatches, TEST_CAT_FS);
    test_suite_register_cat("VFS: close_as own slot",
        test_vfs_close_as_releases_own_share_slot, TEST_CAT_FS);
    test_suite_register_cat("NT: delete-pending status + last-close unlink",
        test_nt_delete_pending_status, TEST_CAT_FS);
    test_suite_register_cat("NT: disposition after rename fails closed",
        test_nt_disposition_after_rename, TEST_CAT_FS);
    test_suite_register_cat("NT: delete-on-close path registry (FAT32)",
        test_nt_delete_pending_fat32, TEST_CAT_FS);
}

#pragma clang attribute pop

#endif /* KERNEL_TESTS */
