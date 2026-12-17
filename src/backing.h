/**
 * The big memory region of the client.
 *
 * With `arenaFile` set in the config, one file is mapped and everything large
 * (per-slot arenas, scratch, connection arenas, job rings, transport buffers)
 * is carved out of that single mapping: under memory pressure the kernel can
 * write the dirty pages back to the file and drop them, instead of OOM-killing
 * the process. On OpenWRT there is no swap, so this is the only way to evict.
 *
 * Without the setting the region is not created and callers fall back to their
 * own allocations (plain memory). `backing_alloc` returns NULL in that case.
 */
#ifndef CDSHNC_BACKING_H
#define CDSHNC_BACKING_H

#include <stddef.h>

/**
 * `path` is the file to map; empty — memory mode, returns 0 and does nothing.
 * On POSIX the file is unlinked right after mmap (the inode lives while the
 * mapping is there), on Windows the file is opened with DELETE_ON_CLOSE.
 * Returns -1 with a message when the file could not be prepared; the caller
 * may continue in memory mode.
 */
int backing_init(const char *path, size_t total, char *err, size_t errsz);
int backing_enabled(void);
/** A 16-aligned slice of the region, or NULL when memory mode / out of space. */
void *backing_alloc(size_t size);
size_t backing_size(void);
const char *backing_path(void);

#endif
