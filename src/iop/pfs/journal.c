/*
 * The log of the metadata, in the main partition: a block with the list of the changed blocks, then a copy
 * of the whole cache. An update cut short is completed from it at the next mount.
 */
#include <stdio.h>
#include <sysclib.h>
#include "pfs.h"

#define LOG_SECTOR(m) ((m)->log.number << (m)->sector_shift)
#define BLOCK_SECTORS (BLOCK_SIZE / SECTOR_SIZE)

typedef struct {
	u_int sector; /* the place of the block, in partition sub */
	u_short sub;
	u_short offset; /* of its copy, in sectors from the start of the log */
} pfs_journal_entry_t;

typedef struct {
	u_int magic; /* PFS_JOURNAL_MAGIC */
	u_short count;
	u_short checksum; /* of the entries */
	pfs_journal_entry_t entries[MAX_BUFFERS];
} pfs_journal_t;

static pfs_journal_t pfsJournalBuf;

static u_short pfsJournalChecksum(pfs_journal_t *log)
{
	u_int *words = (u_int *)log;
	u_int i, sum = 0;

	for (i = 2; i < sizeof(pfs_journal_t) / sizeof(*words); i++)
		sum += words[i];
	return sum;
}

static int pfsJournalFlush(pfs_mount_t *mount)
{
	int result;

	mount->device->flush(mount->fd);
	pfsJournalBuf.checksum = pfsJournalChecksum(&pfsJournalBuf);
	result = mount->device->transfer(mount->fd, &pfsJournalBuf, 0, LOG_SECTOR(mount), BLOCK_SECTORS, ATA_DIR_WRITE);
	mount->device->flush(mount->fd);
	return result;
}

int pfsJournalReset(pfs_mount_t *mount)
{
	int result;

	memset(&pfsJournalBuf, 0, sizeof(pfsJournalBuf));
	pfsJournalBuf.magic = PFS_JOURNAL_MAGIC;
	mount->device->flush(mount->fd);
	result = mount->device->transfer(mount->fd, &pfsJournalBuf, 0, LOG_SECTOR(mount), BLOCK_SECTORS, ATA_DIR_WRITE);
	mount->device->flush(mount->fd);
	return result;
}

/* Writes the log of the dirty blocks of a mount; entries are the count buffers of the cache. */
void pfsJournalWrite(pfs_mount_t *mount, pfs_cache_t *entries, u_int count)
{
	u_int i;

	for (i = 0; i < count; i++) {
		pfs_cache_t *entry = &entries[i];

		if ((entry->state.fields.flags & PFS_CACHE_FLAG_DIRTY) && entry->pfsMount == mount) {
			if (entry->state.word & (PFS_CACHE_FLAG_SEGD | PFS_CACHE_FLAG_SEGI))
				entry->u.descriptor->checksum = pfsInodeCheckSum(entry->u.words);
			pfsJournalBuf.entries[pfsJournalBuf.count].sector = entry->block << geometry.sector_shift;
			pfsJournalBuf.entries[pfsJournalBuf.count].sub = entry->sub;
			pfsJournalBuf.entries[pfsJournalBuf.count].offset = (i + 1) * BLOCK_SECTORS;
			pfsJournalBuf.count++;
		}
	}
	/* The data area is a single copy of the cache, including the clean blocks. */
	if (mount->device->transfer(mount->fd, entries->u.data, 0, LOG_SECTOR(mount) + BLOCK_SECTORS,
	        count * BLOCK_SECTORS, ATA_DIR_WRITE)
	    >= 0)
		pfsJournalFlush(mount);
}

/* Writes to their places the blocks that a valid log lists, then clears it. */
int pfsJournalRestore(pfs_mount_t *mount)
{
	int error;
	pfs_cache_t *entry;
	u_int i;

	if (mount->device->transfer(mount->fd, &pfsJournalBuf, 0, LOG_SECTOR(mount), BLOCK_SECTORS, ATA_DIR_READ)
	    || pfsJournalBuf.magic != PFS_JOURNAL_MAGIC
	    || pfsJournalBuf.checksum != pfsJournalChecksum(&pfsJournalBuf)) {
		printf("pfs: cannot read/invalid log.\n");
	} else if (pfsJournalBuf.count) {
		entry = pfsCacheAllocClean(&error);
		if (!entry)
			return error;
		/* NOTE: bug: count is never checked: a wrong one goes past the list. */
		for (i = 0; i < pfsJournalBuf.count; i++) {
			printf("pfs: log overwrite %d:%08x\n", pfsJournalBuf.entries[i].sub,
			    pfsJournalBuf.entries[i].sector);
			if (!mount->device->transfer(mount->fd, entry->u.data, 0,
			        LOG_SECTOR(mount) + pfsJournalBuf.entries[i].offset, BLOCK_SECTORS, ATA_DIR_READ))
				mount->device->transfer(mount->fd, entry->u.data, pfsJournalBuf.entries[i].sub,
				    pfsJournalBuf.entries[i].sector, BLOCK_SECTORS, ATA_DIR_WRITE);
		}
		pfsCacheFree(entry);
	}
	return pfsJournalReset(mount);    /* NOTE: bug: clears the log even if a write failed */
}

/* Writes an empty log, at sector, in a partition being formatted. */
int pfsJournalResetThis(pfs_block_device_t *device, int fd, u_int sector)
{
	memset(&pfsJournalBuf, 0, sizeof(pfsJournalBuf));
	pfsJournalBuf.magic = PFS_JOURNAL_MAGIC;
	return device->transfer(fd, &pfsJournalBuf, 0, sector, BLOCK_SECTORS, ATA_DIR_WRITE);
}
