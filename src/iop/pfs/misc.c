/* Real-time clock and IOP memory. */
#include <intrman.h>
#include <kerror.h>
#include <sysmem.h>
#include <cdvdman.h>
#include <bcd.h>
#include <stdio.h>
#include <sysclib.h>
#include <ctype.h>
#include "pfs.h"

/* The last date read from the clock; until then, a fixed one. */
static pfs_datetime_t pfsTime = { 0, 7, 6, 5, 4, 3, 2000 };

int pfsGetTime(pfs_datetime_t *tm)
{
	sceCdCLOCK clock;

	if (sceCdReadClock(&clock) && !clock.stat) {
		pfsTime.sec = BCD2DEC(clock.second);
		pfsTime.min = BCD2DEC(clock.minute);
		pfsTime.hour = BCD2DEC(clock.hour);
		pfsTime.day = BCD2DEC(clock.day);
		pfsTime.month = BCD2DEC(clock.month);
		pfsTime.year = BCD2DEC(clock.year) + 2000;
	}
	*tm = pfsTime;
	return 0;
}

void *pfsAllocMem(int size)
{
	int state = CpuDisableIntr();
	void *ptr = AllocSysMemory(ALLOC_FIRST, size, NULL);

	if (state == KE_OK)
		CpuEnableIntr();
	return ptr;
}

/* Unused. */
void pfsFreeMem(void *ptr)
{
	int state = CpuDisableIntr();

	FreeSysMemory(ptr);
	if (state == KE_OK)
		CpuEnableIntr();
}

#define ROW_BYTES 16

void pfsPrintBitmap(u_char *data)
{
	char hex[ROW_BYTES * 3 + 1], text[ROW_BYTES + 1];
	int row, col;

	text[ROW_BYTES] = 0;
	for (row = 0; row < SECTOR_SIZE / ROW_BYTES; row++) {
		char *dest;
		memset(hex, 0, sizeof(hex));
		dest = hex;
		for (col = 0; col < ROW_BYTES; col++) {
			u_char *byte = data + (col + row * ROW_BYTES);
			sprintf(dest, "%02x ", *byte);
			dest += 3;
			text[col] = *byte < 128 && (look_ctype_table(*byte) & (_P | _N | _U | _L)) ? *byte : '.';
		}
		printf("%s%s\n", hex, text);
	}
}

/* The shift from unit to size, a power of two times it. */
u_int pfsGetScale(u_int size, u_int unit)
{
	u_int shift = 0;

	while (size != (unit << shift))
		shift++;
	return shift;
}
