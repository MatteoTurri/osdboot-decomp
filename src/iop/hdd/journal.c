/*
 * The journal: before the changed headers of a drive are written in their places, they are written to sectors
 * of their own with the list of their places, so that an update cut short is completed when the driver starts
 * again.
 */

#include <stdio.h>
#include <sysclib.h>
#include "hdd.h"

#define APA_JOURNAL_MAGIC       0x4150414c  /* "LAPA" on the disk */

/* The list of the journal, one sector. */
typedef struct {
	u_int magic;                    /* APA_JOURNAL_MAGIC */
	int num;                        /* the headers in the journal */
	u_int sectors[APA_SECTOR_SIZE / 4 - 2];     /* the places of the headers */
} apa_journal_t;

static apa_journal_t journalBuf;

/* Writes the list of the journal, between two flushes of the drive's cache. */
int apaJournalFlush(int device)
{
	if (sceAtaFlushCache(device) || apaAtaIO(device, &journalBuf, APA_SECTOR_JOURNAL, 1, ATA_DIR_WRITE)
	    || sceAtaFlushCache(device)) {
		return -EIO;
	}
	return 0;
}

int apaJournalReset(int device)
{
	memset(&journalBuf, 0, sizeof(journalBuf));
	journalBuf.magic = APA_JOURNAL_MAGIC;
	return apaJournalFlush(device);
}

/* Writes the header of clink to the journal and adds its place to the list. */
int apaJournalWrite(apa_cache_t *clink)
{
	clink->header->sum = apaCheckSum(clink->header);
	if (apaAtaIO(clink->device, clink->header, APA_SECTOR_JOURNAL_DATA + journalBuf.num * APA_HEADER_NSECTOR,
	        APA_HEADER_NSECTOR, ATA_DIR_WRITE)) {
		return -EIO;
	}
	journalBuf.sectors[journalBuf.num++] = clink->sector;
	return 0;
}

/* Writes in their places the headers a journal of device still lists, then clears it. */
int apaJournalRestore(int device)
{
	apa_cache_t *clink;
	int i;

	printf("hdd: checking log...\n");
	if (apaAtaIO(device, &journalBuf, APA_SECTOR_JOURNAL, 1, ATA_DIR_READ) == 0
	    && journalBuf.magic == APA_JOURNAL_MAGIC) {
		if (journalBuf.num == 0) {
			return 0;
		}
		clink = apaCacheAlloc();
		for (i = 0; i < journalBuf.num; i++) {
			if (apaAtaIO(device, clink->header, APA_SECTOR_JOURNAL_DATA + i * APA_HEADER_NSECTOR,
			        APA_HEADER_NSECTOR, ATA_DIR_READ)) {
				break;
			}
			if (apaAtaIO(device, clink->header, journalBuf.sectors[i], APA_HEADER_NSECTOR, ATA_DIR_WRITE)) {
				break;
			}
		}
		apaCacheFree(clink);
	}
	return apaJournalReset(device);    /* NOTE: bug: clears the journal even if a read or a write failed */
}
