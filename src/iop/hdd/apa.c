/* Walking the partition list, and the free space of a drive. */

#include <stdio.h>
#include "hdd.h"

/*
 * Frees clink and returns the header of the next partition, NULL after the last one. If its link to the one
 * before is wrong it is corrected on the disk.
 */
apa_cache_t *apaGetNextHeader(apa_cache_t *clink, int *err)
{
	u_int start = clink->header->start;

	apaCacheFree(clink);
	if (clink->header->next != 0) {
		if ((clink = apaCacheGetHeader(clink->device, clink->header->next, APA_IO_READ, err)) != NULL) {
			if (start != clink->header->prev) {
				printf("hdd: warning: Invalid partition information. start != prev\n");
				apaSetPrev(clink, start);
				apaCacheFlushAllDirty(clink->device);
			}
			return clink;
		}
	}
	return NULL;
}

/* 1 GB: free sizes from here up are added, smaller ones kept as bits. */
#define APA_FREE_SUM_MIN    0x200000

/*
 * Adds a free partition of sectors to free: from 1 GB up its size is added; a smaller size is set as its
 * bit, or, if that bit is already set, the bits of all smaller sizes.
 */
static void apaCalculateFree(u_int *free, u_int sectors)
{
	if (sectors >= APA_FREE_SUM_MIN) {
		*free += sectors;
	} else if ((*free & sectors) == 0) {
		*free |= sectors;
	} else {
		for (sectors /= 2; sectors >= APA_MIN_PARTSIZE; sectors /= 2) {
			*free |= sectors;
		}
	}
}

/*
 * Estimates the space for new partitions on a drive: the free partitions, and the end of the disk after the
 * last one.
 */
int apaGetFreeSectors(int device, u_int *free, hdd_device_t *deviceinfo)
{
	apa_cache_t *clink;
	apa_header_t *header;
	u_int sectors = 0;
	u_int partMax;
	int err;

	clink = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_READ, &err);
	*free = 0;
	while (clink != NULL) {
		header = clink->header;
		if (header->fstype == APA_TYPE_FREE) {
			apaCalculateFree(free, header->nsector);
		}
		sectors += header->nsector;
		clink = apaGetNextHeader(clink, &err);
	}
	if (err == 0) {
		do {
			for (partMax = deviceinfo[device].partitionMaxSize; partMax >= APA_MIN_PARTSIZE; partMax /= 2) {
				if (sectors % partMax == 0 && sectors + partMax < deviceinfo[device].totalLBA) {
					apaCalculateFree(free, partMax);
					sectors += partMax;
					break;
				}
			}
		} while (partMax >= APA_MIN_PARTSIZE);
		printf("hdd: total = %08x sectors, installable = %08x sectors.\n", sectors, *free);
	}
	return err;
}
