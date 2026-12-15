/* ============================================================================
 * ob_file.c -- File object type: callbacks, handle-based open/read
 *
 * ObpFileType with VFS node wrapper and pipe support.
 * ============================================================================ */

#include "kernel/ob/ob_file.h"
#include "kernel/ob/ob.h"
#include "kernel/fs/vfs.h"
#include "kernel/ipc/pipe.h"
#include "kernel/sched/task.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"   /* kmalloc / kfree for FILE_OBJECT.path */
#include "kernel/sched/spinlock.h"

/* --- Deferred delete-on-close registry ----------------------------------
 * NT delete-on-close is a property of the FILE NAME, not of the transient
 * VFS node. FAT32 rebuilds its per-volume directory cache (and resets the
 * node fields) whenever another directory is walked, and neither FAT32 nor
 * IXFS finddir maintains a stable parent pointer -- so node->delete_on_close
 * cannot be trusted to survive from open to last close. The canonical path
 * stored on the FILE_OBJECT is stable, so the pending set lives here and the
 * deferred unlink is path-based.
 *
 * s_pending_lock guards the slot table. Path copies are allocated before the
 * lock is taken and freed after it is dropped, so the critical sections never
 * allocate. The deferred unlink runs outside the lock: it takes filesystem
 * volume locks and must not nest inside this one.
 */
#define OB_MAX_PENDING_DELETES 16
static char *s_pending_deletes[OB_MAX_PENDING_DELETES];
static DEFINE_SPINLOCK(s_pending_lock);

/* Case-insensitive ASCII compare with '/' folded to '\\', matching the
 * Win32/FAT32 path identity used by the VFS. */
static int ob_path_equal(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    while (*a && *b) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'a' && ca <= 'z')
            ca = (char)(ca - 32);
        if (cb >= 'a' && cb <= 'z')
            cb = (char)(cb - 32);
        if (ca == '/')
            ca = '\\';
        if (cb == '/')
            cb = '\\';
        if (ca != cb)
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Mark a path delete-pending. Returns 0 on success (already-marked is
 * success), -1 on invalid input or a full table. */
int ob_file_mark_delete_pending(const char *path)
{
    uint64_t irqf;
    uint32_t i;
    uint32_t len;
    char *copy;

    if (!path || !path[0])
        return -1;

    len = 0;
    while (path[len])
        len++;
    if (len >= VFS_MAX_PATH)
        return -1;

    /* Allocate before taking the lock: the critical section must not call
     * into the heap. */
    copy = (char *)kmalloc(len + 1);
    if (!copy)
        return -1;
    for (i = 0; i < len; i++)
        copy[i] = path[i];
    copy[len] = '\0';

    spin_lock_irqsave(&s_pending_lock, &irqf);
    for (i = 0; i < OB_MAX_PENDING_DELETES; i++) {
        if (s_pending_deletes[i] && ob_path_equal(s_pending_deletes[i], path)) {
            spin_unlock_irqrestore(&s_pending_lock, irqf);
            kfree(copy);
            return 0;
        }
    }
    for (i = 0; i < OB_MAX_PENDING_DELETES; i++) {
        if (!s_pending_deletes[i])
            break;
    }
    if (i == OB_MAX_PENDING_DELETES) {
        spin_unlock_irqrestore(&s_pending_lock, irqf);
        kfree(copy);
        return -1;
    }
    s_pending_deletes[i] = copy;
    spin_unlock_irqrestore(&s_pending_lock, irqf);
    return 0;
}

/* Clear the pending marker for `path` (no-op when absent). */
void ob_file_clear_delete_pending(const char *path)
{
    uint64_t irqf;
    char *dead;
    uint32_t i;

    if (!path)
        return;

    spin_lock_irqsave(&s_pending_lock, &irqf);
    dead = NULL;
    for (i = 0; i < OB_MAX_PENDING_DELETES; i++) {
        if (s_pending_deletes[i] && ob_path_equal(s_pending_deletes[i], path)) {
            dead = s_pending_deletes[i];
            s_pending_deletes[i] = NULL;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pending_lock, irqf);

    /* Free outside the lock so the heap never runs under IRQs-off. */
    if (dead)
        kfree(dead);
}

/* 1 when `path` is marked delete-pending, 0 otherwise. */
int ob_file_delete_pending(const char *path)
{
    uint64_t irqf;
    uint32_t i;
    int found = 0;

    if (!path)
        return 0;

    spin_lock_irqsave(&s_pending_lock, &irqf);
    for (i = 0; i < OB_MAX_PENDING_DELETES; i++) {
        if (s_pending_deletes[i] && ob_path_equal(s_pending_deletes[i], path)) {
            found = 1;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pending_lock, irqf);
    return found;
}

/* --- Callbacks ----------------------------------------------------------- */

/*
 * ob_file_close_body -- release the VFS node / pipe end and, when this was
 * the last open of a delete-pending path, perform the deferred unlink by
 * canonical path (independent of VFS node lifetime).
 */
static void ob_file_close_body(FILE_OBJECT *fo)
{
    if (fo->pipe_id >= 0) {
        pipe_close(fo->pipe_id, fo->pipe_end);
        fo->pipe_id = -1;
    } else if (fo->vfs_node) {
        struct vfs_node *node = fo->vfs_node;
        int last_open = (node->ref_count <= 1);

        /* Close the handle with its own open flags so the VFS releases the
         * slot this handle created, not the node's last opener's. */
        vfs_close_as(node, fo->access);
        fo->vfs_node = NULL;

        if (last_open && fo->path && ob_file_delete_pending(fo->path)) {
            /* A directory goes through rmdir (empty only): FAT32's unlink
             * refuses it. Pick the type from a path lookup done AFTER the
             * close: a FAT32 directory-cache rebuild can recycle the closed
             * node's slot, so its type is no longer trustworthy here. */
            struct vfs_stat st;
            int is_dir = (vfs_stat(fo->path, &st) == 0) &&
                         (st.type & VFS_DIRECTORY);
            int rc = is_dir ? vfs_rmdir(fo->path) : vfs_unlink(fo->path);
            /* Clear even when the delete fails: a pending name with no
             * remaining handle can never be closed again, so keeping the
             * marker would wedge every future open with DELETE_PENDING. */
            ob_file_clear_delete_pending(fo->path);
            if (rc != 0)
                klog(LOG_WARN, "ob",
                     "delete-on-close unlink failed: %s", fo->path);
        }
    }
}

/*
 * file_on_close -- called when the last handle to the file is closed.
 * Closes the underlying VFS node or pipe end and completes delete-on-close.
 */
static void file_on_close(void *body, uint32_t handle_count)
{
    FILE_OBJECT *fo = (FILE_OBJECT *)body;

    (void)handle_count;
    ob_file_close_body(fo);
}

/*
 * file_on_delete -- safety net when ref_count hits 0.
 * If the resource was never closed via on_close, close it here.
 */
static void file_on_delete(void *body)
{
    FILE_OBJECT *fo = (FILE_OBJECT *)body;

    ob_file_close_body(fo);
    if (fo->path) {
        kfree(fo->path);
        fo->path = NULL;
    }
}

/* --- Type registration --------------------------------------------------- */

void ob_file_type_init(void)
{
    extern const OBJECT_TYPE *ObpFileType;

    ObpFileType = ob_create_type(&(OBJECT_TYPE){
        .name      = "File",
        .body_size = sizeof(FILE_OBJECT),
        .on_close  = file_on_close,
        .on_delete = file_on_delete,
        .on_open   = NULL,
        .on_parse  = NULL,   /* full on_parse dispatch lands with NT path parsing */
    });

    if (!ObpFileType)
        klog(LOG_ERROR, "ob", "Failed to register ObpFileType");
}

/* --- Handle-based file operations ---------------------------------------- */

HANDLE ob_create_file_handle(const char *path, uint32_t access)
{
    struct vfs_node *node;
    FILE_OBJECT *fo;
    HANDLE h;
    char kpath[VFS_MAX_PATH];
    uint32_t plen = 0;

    if (!path)
        return INVALID_HANDLE_VALUE;

    /* Snapshot the path ONCE into a bounded kernel buffer and use that same
     * snapshot for BOTH the VFS lookup and fo->path. A legacy SYS_OPENFILE
     * caller passes a raw user pointer; reading it twice (vfs_open, then the
     * fo->path copy) let a sibling thread mutate the buffer between reads so
     * fo->path could name a different (allowed) file than fo->vfs_node actually
     * opened -- an unveil provenance forge. The bound also caps the allocation
     * (an unbounded user path could otherwise exhaust the heap). Overlong ->
     * reject (VFS rejects overlong components anyway). */
    while (path[plen]) {
        if (plen >= VFS_MAX_PATH - 1)
            return INVALID_HANDLE_VALUE;
        kpath[plen] = path[plen];
        plen++;
    }
    kpath[plen] = '\0';

    node = vfs_open(kpath, access);
    if (!node)
        return INVALID_HANDLE_VALUE;

    fo = (FILE_OBJECT *)ob_alloc_object(ObpFileType);
    if (!fo) {
        /* The caller never received this open: a delete-on-close request on
         * it must not delete the file. vfs_open's mark is the only record at
         * this point, so withdraw it before closing. */
        if (access & VFS_O_DELETE_ON_CLOSE)
            node->delete_on_close = 0;
        vfs_close_as(node, access);
        return INVALID_HANDLE_VALUE;
    }

    fo->vfs_node = node;
    fo->access   = access;
    fo->offset   = 0;
    fo->pipe_id  = -1;
    fo->pipe_end = 0;
    fo->path_stale = 0;
    /* Retain the canonical open path (exact-length allocation, not an inline
     * VFS_MAX_PATH array -- that would charge every file object + pipe endpoint
     * 512 bytes on the shared kernel heap) for later unveil re-checks. NULL on
     * alloc failure -> setinfo unveil re-checks fail closed for a restricted
     * task, which is safe. The bounded snapshot above is the SAME bytes vfs_open
     * saw. */
    {
        fo->path = (char *)kmalloc(plen + 1);
        if (fo->path) {
            uint32_t i = 0;
            for (; i < plen; i++)
                fo->path[i] = kpath[i];
            fo->path[i] = '\0';
        }
    }

    h = ObpAllocateHandle(&task_current()->handle_table, fo, access, 0);
    if (h == INVALID_HANDLE_VALUE) {
        /* No handle was delivered. Withdraw this open's delete-on-close
         * before the creation ref drops and on_delete closes the node --
         * otherwise a failed open would delete the file it never opened. */
        if (access & VFS_O_DELETE_ON_CLOSE)
            node->delete_on_close = 0;
        ObDereferenceObject(fo);
        return INVALID_HANDLE_VALUE;
    }

    /* Drop the creation ref -- the handle holds its own */
    ObDereferenceObject(fo);
    return h;
}

int64_t ob_file_read(HANDLE_TABLE *ht, HANDLE h, void *buf, uint32_t size)
{
    HANDLE_TABLE_ENTRY *entry;
    OBJECT_HEADER *hdr;
    FILE_OBJECT *fo;
    int bytes;

    if (!ht || !buf || size == 0)
        return -1;

    entry = ObpLookupHandle(ht, h);
    if (!entry)
        return -1;

    hdr = OB_HEADER_FROM_BODY(entry->object);
    if (hdr->type != ObpFileType)
        return -1;

    fo = (FILE_OBJECT *)entry->object;

    /* Pipe read path -- only the read-end handle is allowed to read.
     * Reject writes on a write-end or mis-tagged handle with -1 rather
     * than blocking on an empty ring / corrupting ring state. Codex
     * adversarial 2026-04-21 H1. */
    if (fo->pipe_id >= 0) {
        int64_t pbytes;
        if (fo->pipe_end != PIPE_READ)
            return -1;
        pbytes = (int64_t)pipe_read(fo->pipe_id, buf, size);
        /* A pipe read is a read: it belongs in the SAME counters as a file
         * read, or a pipe-heavy process reports zero I/O and every per-job
         * aggregate built on these counters is wrong for that workload. */
        if (pbytes > 0)
            task_acct_note_read_io(task_current(), (uint64_t)pbytes);
        return pbytes;
    }

    /* VFS read path -- require VFS_O_READ in the handle's access mask.
     * A handle opened WRITE-only has no business reading the file. */
    if (!fo->vfs_node)
        return -1;
    if (!(fo->access & VFS_O_READ))
        return -1;

    bytes = vfs_read(fo->vfs_node, (uint32_t)fo->offset, size, (uint8_t *)buf);
    if (bytes > 0) {
        fo->offset += (uint64_t)bytes;
        task_acct_note_read_io(task_current(), (uint64_t)bytes);
    }

    return (int64_t)bytes;
}

int64_t ob_file_write(HANDLE_TABLE *ht, HANDLE h, const void *buf, uint32_t size)
{
    HANDLE_TABLE_ENTRY *entry;
    OBJECT_HEADER *hdr;
    FILE_OBJECT *fo;
    int64_t bytes;

    if (!ht || !buf || size == 0)
        return -1;

    entry = ObpLookupHandle(ht, h);
    if (!entry)
        return -1;

    hdr = OB_HEADER_FROM_BODY(entry->object);
    if (hdr->type != ObpFileType)
        return -1;

    fo = (FILE_OBJECT *)entry->object;

    /* Pipe write path -- only the write-end handle is allowed to write.
     * Writing to a read-end handle would corrupt the ring's readable
     * semaphore count and let a malicious caller forge data into a
     * pipe it should only be able to drain. */
    if (fo->pipe_id >= 0) {
        int64_t pbytes;
        if (fo->pipe_end != PIPE_WRITE)
            return -1;
        pbytes = (int64_t)pipe_write(fo->pipe_id, buf, size);
        if (pbytes > 0)
            task_acct_note_write_io(task_current(), (uint64_t)pbytes);
        return pbytes;
    }

    /* VFS write path -- require VFS_O_WRITE in the handle's access
     * mask. Without this gate, sys_writehandle could mutate a file
     * opened with VFS_O_READ only, turning a read-only handle into a
     * write handle. */
    if (!fo->vfs_node)
        return -1;
    if (!(fo->access & VFS_O_WRITE))
        return -1;

    bytes = (int64_t)vfs_write(fo->vfs_node, (uint32_t)fo->offset, size,
                               (const uint8_t *)buf);
    /* Advance the file offset on a positive write so repeated
     * sys_writehandle calls stream instead of overwriting byte 0.
     * Mirrors ob_file_read's post-read offset bump and the NT-path
     * NtWriteFile semantics. */
    if (bytes > 0) {
        fo->offset += (uint64_t)bytes;
        task_acct_note_write_io(task_current(), (uint64_t)bytes);
    }

    return bytes;
}

/* --- Pipe handle creation ------------------------------------------------ */

int ob_create_pipe_handles(HANDLE_TABLE *ht, HANDLE handles[2])
{
    int pipe_fds[2];
    FILE_OBJECT *fo_read, *fo_write;

    if (!ht || !handles)
        return -1;

    if (pipe_create(pipe_fds) < 0)
        return -1;

    /* Create read-end file object */
    fo_read = (FILE_OBJECT *)ob_alloc_object(ObpFileType);
    if (!fo_read) {
        pipe_close(pipe_fds[0], PIPE_READ);
        pipe_close(pipe_fds[0], PIPE_WRITE);
        return -1;
    }
    fo_read->vfs_node = NULL;
    fo_read->access   = 0;
    fo_read->offset   = 0;
    fo_read->pipe_id  = pipe_fds[0];
    fo_read->pipe_end = PIPE_READ;
    fo_read->path     = NULL;   /* pipes carry no path (ob_alloc does not zero) */
    fo_read->path_stale = 0;

    /* Create write-end file object */
    fo_write = (FILE_OBJECT *)ob_alloc_object(ObpFileType);
    if (!fo_write) {
        ObDereferenceObject(fo_read);  /* triggers pipe_close(read) */
        pipe_close(pipe_fds[1], PIPE_WRITE);
        return -1;
    }
    fo_write->vfs_node = NULL;
    fo_write->access   = 0;
    fo_write->offset   = 0;
    fo_write->pipe_id  = pipe_fds[1];
    fo_write->pipe_end = PIPE_WRITE;
    fo_write->path     = NULL;   /* pipes carry no path (ob_alloc does not zero) */
    fo_write->path_stale = 0;

    /* Allocate handles */
    handles[0] = ObpAllocateHandle(ht, fo_read, 0, 0);
    handles[1] = ObpAllocateHandle(ht, fo_write, 0, 0);

    /* Drop creation refs */
    ObDereferenceObject(fo_read);
    ObDereferenceObject(fo_write);

    if (handles[0] == INVALID_HANDLE_VALUE || handles[1] == INVALID_HANDLE_VALUE) {
        if (handles[0] != INVALID_HANDLE_VALUE)
            ObpFreeHandle(ht, handles[0]);
        if (handles[1] != INVALID_HANDLE_VALUE)
            ObpFreeHandle(ht, handles[1]);
        return -1;
    }

    return 0;
}
