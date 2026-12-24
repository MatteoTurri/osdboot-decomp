/*
 * The cache of the metadata. Blocks are held by reference: one without references is still valid, but goes
 * on the free list, from which the buffers are taken for other blocks, the least recently used first.
 */
#include <stdio.h>
#include <sysclib.h>
#include "pfs.h"

static pfs_cache_t *pfsCacheBuf;    /* the head of the free list, then the buffers */
static u_int pfsCacheNumBuffers;

/*
 * Reads or writes a block, and checks a descriptor that is read. The first error is recorded on the
 * disk and in the mount, which then transfers no more blocks.
 */
static int pfsCacheTransfer(pfs_cache_t *entry, int mode)
{
	pfs_mount_t *mount = entry->pfsMount;
	int result;

	if (!mount->error) {
		result = mount->device->transfer(mount->fd, entry->u.data, entry->sub,
		    entry->block << geometry.sector_shift, 1 << geometry.sector_shift, mode);
		if (!result && mode == ATA_DIR_READ) {
			if ((entry->state.fields.flags & PFS_CACHE_FLAG_SEGD)
			    && entry->u.descriptor->magic != PFS_SEGD_MAGIC)
				result = -EIO;
			if ((entry->state.fields.flags & PFS_CACHE_FLAG_SEGI)
			    && entry->u.descriptor->magic != PFS_SEGI_MAGIC)
				result = -EIO;
			if (entry->state.fields.flags & (PFS_CACHE_FLAG_SEGD | PFS_CACHE_FLAG_SEGI)) {
				if (entry->u.descriptor->checksum != pfsInodeCheckSum(entry->u.words))
					result = -EIO;
			}
		}
		if (result) {
			printf("pfs: error: disk error partition %d, block %d, err %d\n", entry->sub, entry->block,
			    result);
			mount->device->mark_error(mount->fd);
			pfsFsckStat(mount, entry->u.data, PFS_FSCK_STAT_WRITE_ERROR, PFS_MODE_SET_FLAG);
			mount->error = result;
		}
	}
	entry->state.fields.flags &= ~PFS_CACHE_FLAG_DIRTY;    /* NOTE: bug: the change is lost if the write failed */
	return mount->error;
}

/* Writes the changed blocks of a mount: first all of them to the log, then each to its place. */
void pfsCacheFlushAllDirty(pfs_mount_t *mount)
{
	u_int i;

	pfsJournalWrite(mount, pfsCacheBuf + 1, pfsCacheNumBuffers);
	for (i = 1; i < pfsCacheNumBuffers + 1; i++) {
		if (pfsCacheBuf[i].pfsMount == mount && (pfsCacheBuf[i].state.fields.flags & PFS_CACHE_FLAG_DIRTY))
			pfsCacheTransfer(&pfsCacheBuf[i], ATA_DIR_WRITE);
	}
	pfsJournalReset(mount);    /* NOTE: bug: the log, still good, is cleared even if a write failed */
}

void pfsCacheClose(pfs_mount_t *mount)
{
	u_int i;

	pfsCacheFlushAllDirty(mount);
	for (i = 1; i < pfsCacheNumBuffers + 1; i++)
		if (pfsCacheBuf[i].pfsMount == mount)
			pfsCacheBuf[i].pfsMount = NULL;
}

/* Drops the changes to the blocks from start to end, excluded, whose zones are now free. */
void pfsCacheMarkClean(pfs_mount_t *mount, u_int sub, u_int start, u_int end)
{
	u_int i;

	for (i = 1; i < pfsCacheNumBuffers + 1; i++) {
		pfs_cache_t *entry = &pfsCacheBuf[i];

		if (entry->pfsMount == mount && entry->sub == sub && entry->block >= start && entry->block < end)
			entry->state.fields.flags &= ~PFS_CACHE_FLAG_DIRTY;
	}
}

/* Whether the free list is empty: every buffer is in use. */
#define EMPTY(list) ((list)->link.prev == &(list)->link && (list)->link.prev->next == (list)->link.prev)

/* Takes the first buffer of the free list. If it holds a change, all those of its mount are written. */
static pfs_cache_t *pfsCacheAlloc(pfs_mount_t *mount, u_int sub, u_int block, int flags, int *error)
{
	pfs_cache_t *entry;

	if (EMPTY(pfsCacheBuf)) {
		printf("pfs: error: free buffer list is empty\n");
		*error = -ENOMEM;
		return NULL;
	}
	entry = (pfs_cache_t *)pfsCacheBuf->link.next;
	if (!entry)
		printf("pfs: panic: null pointer allocated\n");
	if (entry->pfsMount && (entry->state.fields.flags & PFS_CACHE_FLAG_DIRTY))
		pfsCacheFlushAllDirty(entry->pfsMount);
	entry->pfsMount = mount;
	entry->sub = sub;
	entry->block = block;
	entry->state.fields.flags = flags & PFS_CACHE_FLAG_MASKTYPE;
	entry->state.fields.nused = 1;
	return (pfs_cache_t *)list_remove(&entry->link);
}

static inline pfs_cache_t *pfsCacheFind(pfs_mount_t *mount, u_int sub, u_int block, int flags)
{
	u_int i;

	for (i = 1; i < pfsCacheNumBuffers + 1; i++) {
		pfs_cache_t *entry = &pfsCacheBuf[i];

		if (entry->pfsMount && entry->pfsMount == mount && entry->block == block && entry->sub == sub) {
			entry->state.fields.flags =
			    (flags & PFS_CACHE_FLAG_MASKTYPE) | (entry->state.fields.flags & PFS_CACHE_FLAG_MASKSTATUS);
			return entry;
		}
	}
	return NULL;
}

/*
 * Returns a block of partition sub with a new reference. It is read from the disk unless it is in the cache
 * or flags has PFS_CACHE_FLAG_NOLOAD. Its type becomes the one in flags.
 */
pfs_cache_t *pfsCacheGetData(pfs_mount_t *mount, u_int sub, u_int block, int flags, int *error)
{
	pfs_cache_t *entry;

	*error = 0;
	entry = pfsCacheFind(mount, sub, block, flags);
	if (entry) {
		if (!entry->state.fields.nused)
			entry = (pfs_cache_t *)list_remove(&entry->link);
		entry->state.fields.nused++;
	} else {
		entry = pfsCacheAlloc(mount, sub, block, flags, error);
		if (entry && !(flags & PFS_CACHE_FLAG_NOLOAD)) {
			if ((*error = pfsCacheTransfer(entry, ATA_DIR_READ)) < 0) {
				entry->pfsMount = NULL;
				pfsCacheFree(entry);
				entry = NULL;
			}
		}
	}
	return entry;
}

/* Drops a reference. A buffer that holds no block goes to the head of the free list, to be used first. */
void pfsCacheFree(pfs_cache_t *entry)
{
	if (!entry) {
		printf("pfs: warning: null buffer returned\n");
		return;
	}
	if (!entry->state.fields.nused) {
		printf("pfs: error: unused cache returned\n");
		return;
	}
	entry->state.fields.nused--;
	if (entry->pfsMount) {
		if (!entry->state.fields.nused)
			list_insert(pfsCacheBuf->link.prev, &entry->link);
	} else if (entry->state.fields.nused) {
		printf("pfs: warning: invalidated buffer is in use\n");
	} else {
		list_insert(&pfsCacheBuf->link, &entry->link);
	}
}

pfs_cache_t *pfsCacheUsedAdd(pfs_cache_t *entry)
{
	entry->state.fields.nused++;
	return entry;
}

/* Takes a buffer that is not a block of the cache, for direct transfers; pfsCacheFree() gives it back. */
pfs_cache_t *pfsCacheAllocClean(int *error)
{
	*error = 0;
	return pfsCacheAlloc(NULL, 0, 0, 0, error);
}

int pfsCacheIsFull(void)
{
	return EMPTY(pfsCacheBuf);
}

int pfsCacheInit(u_int count, int size)
{
	u_char *data;
	u_int i;

	if (count > MAX_BUFFERS) {
		printf("pfs: error: number of buffers larger than 127.\n");
		return -EINVAL;
	}
	data = pfsAllocMem(size * count);
	if (!data || !(pfsCacheBuf = pfsAllocMem((count + 1) * sizeof(pfs_cache_t))))
		return -ENOMEM;
	pfsCacheNumBuffers = count;
	memset(pfsCacheBuf, 0, (count + 1) * sizeof(pfs_cache_t));
	pfsCacheBuf->link.prev = pfsCacheBuf->link.next = &pfsCacheBuf->link;
	for (i = 1; i < count + 1; i++) {
		pfsCacheBuf[i].u.data = data;
		list_insert(pfsCacheBuf->link.prev, &pfsCacheBuf[i].link);
		data += size;
	}
	return 0;
}
