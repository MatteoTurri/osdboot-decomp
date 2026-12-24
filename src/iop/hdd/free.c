/*
 * Free space: a removed partition becomes a free one, "__empty", merged with the free partitions around it as
 * long as the result is still a partition of a valid size and place, and free space at the end of the disk is
 * taken off the list.
 */

#include <sysclib.h>
#include "hdd.h"

/* Makes a header for a free partition, not yet written. */
apa_cache_t *apaRemovePartition(int device, u_int start, u_int next, u_int prev, u_int length)
{
	apa_cache_t *clink;
	int err;

	if ((clink = apaCacheGetHeader(device, start, APA_IO_WRITE, &err)) == NULL) {
		return NULL;
	}
	memset(clink->header, 0, sizeof(apa_header_t));
	clink->header->magic = APA_MAGIC;
	clink->header->start = start;
	clink->header->next = next;
	clink->header->prev = prev;
	clink->header->nsector = length;
	strcpy(clink->header->id, APA_EMPTY_ID);
	apaGetTime(&clink->header->date);
	clink->flags |= CACHE_FLAG_DIRTY;
	return clink;
}

/* Turns the partition of clink into a free one, keeping its place in the list. */
void apaMakeEmpty(apa_cache_t *clink)
{
	u_int start, next, prev, length;

	start = clink->header->start;
	next = clink->header->next;
	prev = clink->header->prev;
	length = clink->header->nsector;
	memset(clink->header, 0, sizeof(apa_header_t));
	clink->header->magic = APA_MAGIC;
	clink->header->start = start;
	clink->header->next = next;
	clink->header->prev = prev;
	clink->header->nsector = length;
	apaGetTime(&clink->header->date);
	strcpy(clink->header->id, APA_EMPTY_ID);
	clink->flags |= CACHE_FLAG_DIRTY;
}

/* Merges the partition of clink, being removed, into the free ones before it; returns the result. */
static apa_cache_t *apaDeleteFixPrev(apa_cache_t *clink, int *err)
{
	apa_cache_t *clink2;
	int device = clink->device;
	u_int length = clink->header->nsector;
	u_int saved_length = length;
	u_int next = clink->header->next;
	u_int merged;

	while (clink->header->start != APA_SECTOR_MBR) {
		if ((clink2 = apaCacheGetHeader(device, clink->header->prev, APA_IO_READ, err)) == NULL) {
			apaCacheFree(clink);
			return NULL;
		}
		merged = clink2->header->nsector + length;
		if (clink2->header->fstype != APA_TYPE_FREE || clink2->header->start % merged != 0
		    || ((merged - 1) & merged) != 0) {
			apaCacheFree(clink2);
			break;
		}
		length = merged;
		apaCacheFree(clink);
		clink = clink2;
	}
	if (length != saved_length) {
		if ((clink2 = apaCacheGetHeader(device, next, APA_IO_READ, err)) == NULL) {
			apaCacheFree(clink);
			return NULL;
		}
		clink->header->nsector = length;
		clink->header->next = clink->header->start + length;
		apaSetPrev(clink2, clink->header->start);
		clink->flags |= CACHE_FLAG_DIRTY;
		apaCacheFlushAllDirty(device);
		apaCacheFree(clink2);
	}
	return clink;
}

/* Merges the free partitions after the one of clink, if any, into it, which becomes free; returns it. */
static apa_cache_t *apaDeleteFixNext(apa_cache_t *clink, int *err)
{
	apa_cache_t *clink2;
	apa_header_t *header;
	int device = clink->device;
	u_int length = clink->header->nsector;
	u_int saved_length = length;
	u_int next = clink->header->next;
	u_int merged;

	while (next != 0) {
		if ((clink2 = apaCacheGetHeader(device, next, APA_IO_READ, err)) == NULL) {
			apaCacheFree(clink);
			return NULL;
		}
		header = clink2->header;
		merged = header->nsector + length;
		if (header->fstype != APA_TYPE_FREE || clink->header->start % merged != 0
		    || ((merged - 1) & merged) != 0) {
			apaCacheFree(clink2);
			break;
		}
		length = merged;
		next = header->next;
		apaCacheFree(clink2);
	}
	if (length != saved_length) {
		if ((clink2 = apaCacheGetHeader(device, next, APA_IO_READ, err)) == NULL) {
			apaCacheFree(clink);
			return NULL;
		}
		clink->header->nsector = length;
		clink->header->next = next;
		apaMakeEmpty(clink);
		apaSetPrev(clink2, clink->header->start);
		apaCacheFlushAllDirty(device);
		apaCacheFree(clink2);
	}
	return clink;
}

/* Removes the partition of clink, which it frees. */
int apaDelete(apa_cache_t *clink)
{
	apa_cache_t *clink_mbr;
	int err = 0;
	int device = clink->device;
	u_int start, length;
	int i;

	if (clink->header->start == APA_SECTOR_MBR) {
		apaCacheFree(clink);
		return -EACCES;
	}
	if (clink->header->next == 0) {
		/* The last one: it and the free partitions before it go off the end of the list. */
		if ((clink_mbr = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_READ, &err)) == NULL) {
			apaCacheFree(clink);
			return err;
		}
		do {
			apaCacheFree(clink);
			if ((clink = apaCacheGetHeader(device, clink->header->prev, APA_IO_READ, &err)) == NULL) {
				return err;     /* NOTE: bug: the buffer of clink_mbr is lost */
			}
			apaSetNext(clink, 0);
			apaSetPrev(clink_mbr, clink->header->start);
			apaCacheFlushAllDirty(device);
		} while (clink->header->fstype == APA_TYPE_FREE);
		apaCacheFree(clink_mbr);
	} else {
		start = clink->header->start;
		length = clink->header->nsector;
		for (i = 0; i < 2; i++) {      /* twice: a merge on one side can allow one on the other */
			if ((clink = apaDeleteFixPrev(clink, &err)) == NULL) {
				return err;
			}
			if ((clink = apaDeleteFixNext(clink, &err)) == NULL) {
				return err;
			}
		}
		if (start == clink->header->start && length == clink->header->nsector) {
			/* Nothing to merge with. */
			apaMakeEmpty(clink);
			apaCacheFlushAllDirty(device);
		}
	}
	apaCacheFree(clink);
	return err;
}
