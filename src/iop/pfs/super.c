/* The superblock, the format of a partition and the mounted file systems. */
#include <stdio.h>
#include <sysclib.h>
#include "pfs.h"

/* In bytes. */
#define MIN_ZONE 2048
#define MAX_ZONE (128 * 1024)
#define LOG_SIZE (128 * 1024) /* the list and MAX_BUFFERS blocks */

#define ROOT_MODE (FIO_S_IFDIR | 0777)

typedef struct {
	u_int magic; /* PFS_SUPER_MAGIC */
	u_int version; /* PFS_FORMAT_VERSION */
	u_int driver; /* the PFS_VERSION that made it */
	u_int status; /* PFS_FSCK_STAT_* */
	u_int zone_size; /* in bytes */
	u_int sub_count; /* the sub-partitions formatted so far */
	pfs_blockinfo_t log;
	pfs_blockinfo_t root; /* the inode of the root */
} pfs_super_block_t;

static pfs_mount_t *pfsMountBuf;

/* Sets, clears or tests the bits of mask in the status of the superblock, read into data. */
int pfsFsckStat(pfs_mount_t *mount, void *data, u_int mask, int operation)
{
	pfs_super_block_t *super = data;

	if (!mount->device->transfer(mount->fd, super, 0, PFS_SUPER_SECTOR, 1, ATA_DIR_READ)) {
		switch (operation) {
		case PFS_MODE_SET_FLAG:
			super->status |= mask;
			break;
		case PFS_MODE_REMOVE_FLAG:
			super->status &= ~mask;
			break;
		default:
			return (super->status & mask) != 0;
		}
		mount->device->transfer(mount->fd, super, 0, PFS_SUPER_SECTOR, 1, ATA_DIR_WRITE);
		mount->device->flush(mount->fd);
	}
	return 0;
}

static int pfsCheckZoneSize(u_int size)
{
	if ((size & (size - 1)) || size < MIN_ZONE || size > MAX_ZONE) {
		printf("pfs: error: invalid zone size\n");
		return 0;
	}
	return 1;
}

static inline int format_root(pfs_block_device_t *device, int fd, pfs_super_block_t *super, u_int shift)
{
	int error;
	pfs_cache_t *entry = pfsCacheAllocClean(&error);

	if (entry) {
		pfsFillSelfAndParentDentries(entry, &super->root, &super->root);
		error = device->transfer(fd, entry->u.data, 0, (super->root.number + 1) << shift,
		    1 << geometry.sector_shift, ATA_DIR_WRITE);
		if (!error) {
			pfsInodeFill(entry, &super->root, ROOT_MODE, 0, 0);
			entry->u.inode->data[FIRST_DATA_SEGMENT].sub = 0;
			entry->u.inode->data[FIRST_DATA_SEGMENT].number = super->root.number + 1;
			entry->u.inode->data[FIRST_DATA_SEGMENT].count = 1;
			entry->u.inode->checksum = pfsInodeCheckSum(entry->u.words);
			error = device->transfer(fd, entry->u.data, 0, super->root.number << shift,
			    1 << geometry.sector_shift, ATA_DIR_WRITE);
		}
		pfsCacheFree(entry);
	}
	return error;
}

/* Makes an empty file system. The superblock is written last. For fill see pfsFormatSub(). */
int pfsFormat(pfs_block_device_t *device, int fd, u_int zone_size, u_int fill)
{
	u_int subs = device->sub_count(fd);
	u_int sectors = device->size(fd, 0);
	u_int shift, i;
	pfs_cache_t *entry;
	pfs_super_block_t *super;
	int error;

	if (!pfsCheckZoneSize(zone_size))
		return -EINVAL;
	shift = pfsGetScale(zone_size, SECTOR_SIZE);
	entry = pfsCacheAllocClean(&error);
	if (!entry)
		return error;
	super = entry->u.data;
	memset(super, 0, geometry.block_size);
	super->magic = PFS_SUPER_MAGIC;
	super->version = PFS_FORMAT_VERSION;
	super->driver = PFS_VERSION;
	super->zone_size = zone_size;
	super->sub_count = subs;
	{
		u_int zones = pfsGetBitmapSizeBlocks(shift, sectors);
		u_int base = PFS_SUPER_SECTOR >> shift;

		zones += 1; /* the zone of the superblock */
		super->log.number = base + zones;
	}
	super->log.count = LOG_SIZE / zone_size ? LOG_SIZE / zone_size : 1;    /* redundant as written */
	super->root.number = super->log.number + super->log.count;
	super->root.count = 1;
	error = pfsJournalResetThis(device, fd, super->log.number << shift);
	if (error < 0)
		goto out;
	error = format_root(device, fd, super, shift);
	if (error < 0)
		goto out;
	for (i = 0; i < subs + 1; i++) {
		/* Reserve the superblock, log and the two zones of the root directory. */
		int reserved = 1;
		if (!i) {
			u_int root_zones = super->log.count + 3;
			reserved = (PFS_SUPER_SECTOR >> shift) + root_zones;
		}

		error = pfsFormatSub(device, fd, i, reserved, shift, fill);
		if (error < 0)
			break;
	}
	if (!error) {
		error = device->transfer(fd, super, 0, PFS_SUPER_BACKUP_SECTOR, 1, ATA_DIR_WRITE);
		if (!error)
			error = device->transfer(fd, super, 0, PFS_SUPER_SECTOR, 1, ATA_DIR_WRITE);
	}
out:
	pfsCacheFree(entry);
	device->flush(fd);
	return error;
}

/* Adds to the file system the sub-partitions made after it, up to subs. */
static int pfsUpdateSuperBlock(pfs_mount_t *mount, pfs_super_block_t *super, u_int subs)
{
	u_int shift = pfsGetScale(super->zone_size, SECTOR_SIZE);
	int error;
	u_int i;

	for (i = super->sub_count + 1; i < subs + 1; i++) {
		error = pfsFormatSub(mount->device, mount->fd, i, 1, shift, 0);
		if (error < 0)
			return error;
	}
	super->sub_count = subs;
	error = mount->device->transfer(mount->fd, super, 0, PFS_SUPER_SECTOR, 1, ATA_DIR_WRITE);
	if (!error)
		error = mount->device->transfer(mount->fd, super, 0, PFS_SUPER_BACKUP_SECTOR, 1, ATA_DIR_WRITE);
	mount->device->flush(mount->fd);
	return error;
}

static int pfsMountSuperBlock(pfs_mount_t *mount)
{
	u_int subs = mount->device->sub_count(mount->fd);
	int error;
	pfs_cache_t *entry = pfsCacheAllocClean(&error);
	pfs_super_block_t *super;
	u_int i;

	if (!entry)
		return error;
	super = entry->u.data;
	error = mount->device->transfer(mount->fd, super, 0, PFS_SUPER_SECTOR, 1, ATA_DIR_READ);
	if (error)
		goto out;
	if (super->magic != PFS_SUPER_MAGIC || super->version > PFS_FORMAT_VERSION) {
		printf("pfs: error: invalid magic/version\n");
		pfsCacheFree(entry);
		return -EIO;
	}
	if (!pfsCheckZoneSize(super->zone_size))
		error = -EIO;
	if ((super->status & PFS_FSCK_STAT_WRITE_ERROR) && (mount->flags & SCE_MT_ERRCHECK))
		error = -EIO;
	if (super->sub_count > subs) {
		printf("pfs: error: filesystem larger than partition\n");
		error = -EIO;
	}
	if (!error && super->sub_count < subs)
		error = pfsUpdateSuperBlock(mount, super, subs);
	if (!error) {
		mount->zone_size = super->zone_size;
		mount->sector_shift = pfsGetScale(mount->zone_size, SECTOR_SIZE);
		mount->block_shift = pfsGetScale(mount->zone_size, geometry.block_size);
		mount->sub_count = super->sub_count;
		mount->root = super->root;
		mount->log = super->log;
		mount->current = super->root;
		mount->zones = 0;
		mount->uid = 0;
		mount->gid = 0;
		pfsJournalRestore(mount);    /* NOTE: bug: mounts a file system left half updated on an error */
		for (i = 0; i < mount->sub_count + 1; i++) {
			mount->zones += mount->device->size(mount->fd, i) >> mount->sector_shift;
			mount->free_by_sub[i] = pfsBitmapCalcFreeZones(mount, i);
			mount->free_zones += mount->free_by_sub[i];
		}
	}
out:
	pfsCacheFree(entry);
	return error;
}

int pfsMountDevice(pfs_block_device_t *device, int fd, u_int unit, u_int flags)
{
	u_int i;
	int error;

	if (unit >= pfsConfig.maxMount)
		return -EMFILE;
	if (pfsMountBuf[unit].flags & PFS_MOUNT_BUSY)
		return -EBUSY;
	for (i = 0; i < pfsConfig.maxMount; i++)
		if ((pfsMountBuf[i].flags & PFS_MOUNT_BUSY) && pfsMountBuf[i].device == device
		    && pfsMountBuf[i].fd == fd)
			return -EBUSY;

	pfsMountBuf[unit].device = device;
	pfsMountBuf[unit].fd = fd;
	pfsMountBuf[unit].flags = flags;
	error = pfsMountSuperBlock(&pfsMountBuf[unit]);
	if (error < 0)
		return error;
	pfsMountBuf[unit].flags |= PFS_MOUNT_BUSY;
	return 0;
}

void pfsClearMount(pfs_mount_t *mount)
{
	memset(mount, 0, sizeof(*mount));
}

pfs_mount_t *pfsGetMountedUnit(u_int unit)
{
	if (unit >= pfsConfig.maxMount)
		return NULL;
	if (pfsMountBuf[unit].flags & PFS_MOUNT_BUSY)
		return &pfsMountBuf[unit];
	return NULL;
}

int pfsAllocMountBuffer(u_int count)
{
	pfsMountBuf = pfsAllocMem(count * sizeof(pfs_mount_t));
	if (!pfsMountBuf)
		return -ENOMEM;
	memset(pfsMountBuf, 0, count * sizeof(pfs_mount_t));
	return 0;
}
