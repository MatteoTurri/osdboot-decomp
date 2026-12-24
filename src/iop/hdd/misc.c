/* The date, the i.LINK ID that unlocks the drive, memory, and the sectors of the partition table. */

#include <intrman.h>
#include <kerror.h>
#include <sysmem.h>
#include <cdvdman.h>
#include <bcd.h>
#include <stdio.h>
#include <sysclib.h>
#include "hdd.h"

/* The last date read from the clock; until then, a fixed one. */
static apa_time_t apa_time = { 0, 7, 6, 5, 4, 3, 2000 };

int apaGetTime(apa_time_t *tm)
{
	sceCdCLOCK clock;

	if (sceCdReadClock(&clock) && !clock.stat) {
		apa_time.sec = BCD2DEC(clock.second);
		apa_time.min = BCD2DEC(clock.minute);
		apa_time.hour = BCD2DEC(clock.hour);
		apa_time.day = BCD2DEC(clock.day);
		apa_time.month = BCD2DEC(clock.month);
		apa_time.year = BCD2DEC(clock.year) + 2000;
	}
	*tm = apa_time;
	return 0;
}

/* The i.LINK ID of the console, zero padded to the 32 bytes of an ATA password. */
int apaGetIlinkID(char *idbuf)
{
	u_int stat = 0;

	memset(idbuf, 0, ATA_PASSWORD_SIZE);
	if (sceCdRI((u_char *)idbuf, &stat) == 0 || stat) {
		printf("hdd: error: cannot get ilink id\n");
		return -EIO;
	}
	return 0;
}

/* Unlocks the drive, locked with the i.LINK ID of the console. */
int apaUnlock(int device)
{
	char id[ATA_PASSWORD_SIZE];
	int rv;

	if ((rv = apaGetIlinkID(id)) == 0) {
		rv = sceAtaSecurityUnLock(device, id);
	}
	return rv;
}

void *apaAllocMem(int size)
{
	int intrstat;
	void *mem;

	intrstat = CpuDisableIntr();
	if ((mem = AllocSysMemory(ALLOC_FIRST, size, NULL)) == NULL) {
		printf("hdd: error: out of memory\n");
	}
	if (intrstat == KE_OK) {
		CpuEnableIntr();
	}
	return mem;
}

/* The sum of the words of a header after the first, which holds it. */
u_int apaCheckSum(apa_header_t *header)
{
	u_int *ptr = (u_int *)header;
	u_int sum = 0;
	u_int i;

	for (i = 1; i < sizeof(apa_header_t) / 4; i++) {
		sum += ptr[i];
	}
	return sum;
}

int apaReadHeader(int device, apa_header_t *header, u_int lba)
{
	if (apaAtaIO(device, header, lba, APA_HEADER_NSECTOR, ATA_DIR_READ)) {
		return -EIO;
	}
	if (header->magic != APA_MAGIC) {
		return -EIO;
	}
	if (header->sum != apaCheckSum(header)) {
		return -EIO;
	}
	if (lba == APA_SECTOR_MBR && strncmp(header->mbr.magic, APA_MBR_MAGIC, sizeof(header->mbr.magic))) {
		printf("hdd: error: invalid partition table or version newer than I know.\n");
		return -EIO;
	}
	return 0;
}

int apaWriteHeader(int device, apa_header_t *header, u_int lba)
{
	return apaAtaIO(device, header, lba, APA_HEADER_NSECTOR, ATA_DIR_WRITE);
}

/*
 * Reads the version of the partition table into format; 1 if the table is valid and the two error sectors
 * hold nothing besides the sector each records.
 */
int apaGetFormat(int device, int *format)
{
	apa_cache_t *clink;
	u_int *ptr;
	u_int i;
	int rv;

	clink = apaCacheAlloc();
	*format = 0;
	if ((rv = apaReadHeader(device, clink->header, APA_SECTOR_MBR)) == 0) {
		*format = clink->header->mbr.version;
		rv = apaAtaIO(device, clink->header, APA_SECTOR_SECTOR_ERROR, 2, ATA_DIR_READ);
		if (rv == 0) {
			ptr = (u_int *)clink->header;
			for (i = 0; i < sizeof(apa_header_t) / 4; i++) {
				if (i % (APA_SECTOR_SIZE / 4) != 0 && ptr[i]) {
					rv = 1;
				}
			}
		}
	}
	apaCacheFree(clink);
	return rv == 0;
}

/* Writes a sector at lba that holds the number sector and zeros, through buf. */
void apaSetSectorValue(int device, void *buf, u_int lba, u_int sector)
{
	memset(buf, 0, APA_SECTOR_SIZE);
	*(u_int *)buf = sector;
	sceAtaDmaTransfer(device, buf, lba, 1, ATA_DIR_WRITE);
	sceAtaFlushCache(device);
}

/* The largest size of a partition: a 64th of the drive, rounded up to a power of two. */
u_int apaGetPartitionMax(u_int totalLBA)
{
	int i;

	for (i = 31; i != 0; i--) {
		if ((1 << i) & (totalLBA >> 6)) {
			break;
		}
	}
	if ((1 << i) < (totalLBA >> 6)) {
		i++;
	}
	return 1 << i;
}
