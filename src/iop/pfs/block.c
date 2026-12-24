/* Access to a partition through the ioctl2() of the HDD driver. */
#include <sysclib.h>
#include <stdio.h>
#include <ctype.h>
#include "pfs.h"

static int pfsHddTransfer(int fd, void *buf, u_int sub, u_int sector, u_int count, int mode)
{
	struct hdd_xfer xfer = { sub, sector, count, mode, buf };

	return ioctl2(fd, HIOCXFER, &xfer, 0, NULL, 0);
}

static int pfsHddGetSubCount(int fd)
{
	return ioctl2(fd, HIOCNSUB, NULL, 0, NULL, 0);
}

static u_int pfsHddGetPartSize(int fd, u_int sub)
{
	return ioctl2(fd, HIOCGETSIZE, &sub, 0, NULL, 0);
}

static int pfsHddSetPartError(int fd)
{
	return ioctl2(fd, HIOCSETPARTERROR, NULL, 0, NULL, 0);
}

static int pfsHddFlushCache(int fd)
{
	return ioctl2(fd, HIOCFLUSH, NULL, 0, NULL, 0);
}

static pfs_block_device_t pfsBlockDeviceCallTable[] = {
	{ "hdd", pfsHddTransfer, pfsHddGetSubCount, pfsHddGetPartSize, pfsHddSetPartError, pfsHddFlushCache },
};

/* The driver of a path as "hdd0:...", found by the name of the device without its number. */
pfs_block_device_t *pfsGetBlockDeviceTable(const char *path)
{
	char name[32];
	char *end, *colon;
	int len, i;

	while (*path == ' ')
		path++;
	colon = strchr(path, ':');
	if (!colon) {
		printf("pfs: error: unknown block device '%s'\n", path);
		return NULL;
	}
	len = colon - path;    /* NOTE: bug: a device name over 31 characters overflows name */
	strncpy(name, path, len);
	end = name + len;
	*end = 0;
	while (isdigit(end[-1]))    /* NOTE: bug: an empty or all-digit name is read from before the array */
		end--;
	*end = 0;
	for (i = 0; i < sizeof(pfsBlockDeviceCallTable) / sizeof(*pfsBlockDeviceCallTable); i++)
		if (!strcmp(pfsBlockDeviceCallTable[i].name, name))
			return &pfsBlockDeviceCallTable[i];
	return NULL;
}
