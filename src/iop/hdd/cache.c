/*
 * The cache of the headers of the partitions. Free buffers are listed in order of last use, oldest first.
 * A flush of all dirty headers uses the journal. Formatting writes the MBR directly.
 */

#include <stdio.h>
#include <sysclib.h>
#include "hdd.h"

static apa_cache_t *cacheBuf;       /* the head of the free list, then the buffers */
static u_int cacheSize;

/* Reads or writes the header of clink; a header that cannot be read is recorded on the drive. */
int apaCacheTransfer(apa_cache_t *clink, int dir)
{
	int err;

	if (dir) {
		err = apaWriteHeader(clink->device, clink->header, clink->sector);
	} else {
		err = apaReadHeader(clink->device, clink->header, clink->sector);
	}
	if (err) {
		printf("hdd: error: disk err %d on device %d, sector %d, type %d\n", err, clink->device, clink->sector,
		    dir);
		if (!dir) {
			apaSetSectorValue(clink->device, clink->header, APA_SECTOR_SECTOR_ERROR, clink->sector);
		}
	}
	clink->flags &= ~CACHE_FLAG_DIRTY;    /* NOTE: bug: the change is lost if the write failed */
	return err;
}

void apaCacheFlushDirty(apa_cache_t *clink)
{
	if (clink->flags & CACHE_FLAG_DIRTY) {
		apaCacheTransfer(clink, APA_IO_WRITE);
	}
}

/* Writes the changed headers of a drive: first to the journal, then to their places. */
void apaCacheFlushAllDirty(int device)
{
	u_int i;

	for (i = 1; i < cacheSize + 1; i++) {
		if ((cacheBuf[i].flags & CACHE_FLAG_DIRTY) && cacheBuf[i].device == device) {
			apaJournalWrite(&cacheBuf[i]);
		}
	}
	apaJournalFlush(device);
	for (i = 1; i < cacheSize + 1; i++) {
		if ((cacheBuf[i].flags & CACHE_FLAG_DIRTY) && cacheBuf[i].device == device) {
			apaCacheTransfer(&cacheBuf[i], APA_IO_WRITE);
		}
	}
	apaJournalReset(device);    /* NOTE: bug: the journal, still good, is cleared even if a write failed */
}

static inline apa_cache_t *apaCacheFind(int device, u_int sector)
{
	u_int i;

	for (i = 1; i < cacheSize + 1; i++) {
		if (cacheBuf[i].sector == sector && cacheBuf[i].device == device) {
			return &cacheBuf[i];
		}
	}
	return NULL;
}

/* Takes the least recently used free buffer for the header at sector of device. */
static inline apa_cache_t *apaCacheGet(int device, u_int sector)
{
	apa_cache_t *clink;

	/* No free buffer. */
	if (cacheBuf->link.prev == &cacheBuf->link && cacheBuf->link.prev->next == cacheBuf->link.prev) {
		printf("hdd: error: free buffer empty\n");
		return NULL;
	}
	clink = (apa_cache_t *)cacheBuf->link.next;
	if (clink->flags & CACHE_FLAG_DIRTY) {
		printf("hdd: error: dirty buffer allocated\n");
	}
	clink->flags = 0;
	clink->nused = 1;
	clink->device = device;
	clink->sector = sector;
	return (apa_cache_t *)list_remove(&clink->link);
}

/* Returns the header at sector of device, read from the drive unless mode is APA_IO_WRITE. */
apa_cache_t *apaCacheGetHeader(int device, u_int sector, int mode, int *err)
{
	apa_cache_t *clink;

	*err = 0;
	if ((clink = apaCacheFind(device, sector)) != NULL) {
		if (clink->nused == 0) {
			clink = (apa_cache_t *)list_remove(&clink->link);
		}
		clink->nused++;
	} else {
		clink = apaCacheGet(device, sector);
		if (clink == NULL) {
			*err = -ENOMEM;
		} else if (!mode) {
			if ((*err = apaCacheTransfer(clink, APA_IO_READ)) < 0) {
				clink->nused = 0;
				clink->device = -1;
				list_insert(&cacheBuf->link, &clink->link);
				clink = NULL;
			}
		}
	}
	return clink;
}

void apaCacheFree(apa_cache_t *clink)
{
	if (clink == NULL) {
		printf("hdd: error: null buffer returned\n");
		return;
	}
	if (clink->nused == 0) {
		printf("hdd: error: unused cache returned\n");
		return;
	}
	if (clink->flags & CACHE_FLAG_DIRTY) {
		printf("hdd: error: dirty buffer returned\n");
	}
	if (--clink->nused == 0) {
		list_insert(cacheBuf->link.prev, &clink->link);
	}
}

/* Returns a buffer for a header of no sector yet, NULL if none is free. */
apa_cache_t *apaCacheAlloc(void)
{
	return apaCacheGet(-1, -1);
}

int apaCacheInit(u_int size)
{
	apa_header_t *header;
	u_int i;

	cacheSize = size;
	if ((header = apaAllocMem(size * sizeof(apa_header_t))) == NULL
	    || (cacheBuf = apaAllocMem((size + 1) * sizeof(apa_cache_t))) == NULL) {
		return -ENOMEM;
	}
	memset(cacheBuf, 0, (size + 1) * sizeof(apa_cache_t));
	cacheBuf->link.next = &cacheBuf->link;
	cacheBuf->link.prev = &cacheBuf->link;
	for (i = 1; i < size + 1; i++) {
		cacheBuf[i].header = header++;
		cacheBuf[i].device = -1;
		list_insert(cacheBuf->link.prev, &cacheBuf[i].link);
	}
	return 0;
}
