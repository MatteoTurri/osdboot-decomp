/* The device "pfs" of ioman: the operations on files and directories. */
#include <kernel.h>
#include <stdio.h>
#include <sysclib.h>
#include <thsemap.h>
#include "pfs.h"

static char __ps2_libinfo__[16] = "PsIIpfs     2349";     /* unused, but part of the layout */
ModuleInfo Module = { "pfs", PFS_VERSION };
BlockGeometry geometry = { BLOCK_SIZE, 1, BLOCK_SIZE * 8 };
pfs_config_t pfsConfig = { 1, 2 };

#define CREATE_ONLY 0x10000    /* in the mode of openFile(): fail if the name exists */
#define TRANSFER_ERROR 0x10000    /* set in some errors of a transfer: negative ones have the bit already */

/* The last sector of a file moved in part. */
typedef struct {
	u_short dirty;          /* still to be written */
	u_short sub;            /* its place: the partition and the sector */
	u_int sector;
	u_char data[SECTOR_SIZE];
} pfs_unaligned_io_t;

/* An open file or directory. */
typedef struct {
	iop_file_t *handle;     /* NULL when free */
	pfs_cache_t *inode;
	u_int attr_offset;      /* of the next PIOCATTRREAD */
	union {
		u64 file;
		u_int directory;
	} offset;
	pfs_blockpos_t pos;     /* the same place, in the segments */
	pfs_unaligned_io_t buffer;
} pfs_file_slot_t;

static pfs_file_slot_t *pfsFileSlots;
static int pfsFioSema;

/* After an error of the cache most operations return it, until umount(). */
static int pfsFioCheckForLastError(pfs_mount_t *mount, int result)
{
	return mount->error ? mount->error : result;
}

/* Takes the semaphore, and gives it back if the file is not open. */
static int pfsFioCheckFileSlot(pfs_file_slot_t *file)
{
	WaitSema(pfsFioSema);
	if (!file->inode) {
		SignalSema(pfsFioSema);
		return -EBADF;
	}
	return 0;
}

/* Takes the semaphore, and gives it back if nothing is mounted on unit. */
static pfs_mount_t *pfsFioGetMountedUnit(u_int unit)
{
	pfs_mount_t *mount;

	WaitSema(pfsFioSema);
	mount = pfsGetMountedUnit(unit);
	if (!mount)
		SignalSema(pfsFioSema);
	return mount;
}

/*
 * Of the mode only the bits of execution of a file count. Reading is always allowed, and so is writing
 * unless the mount is read only.
 */
int pfsCheckAccess(pfs_cache_t *entry, int requested)
{
	u_short mode = entry->u.inode->mode;

	if ((entry->pfsMount->flags & SCE_MT_RDONLY) && (requested & ACCESS_WRITE))
		return -EROFS;
	if ((mode & FIO_S_IFMT) == FIO_S_IFDIR || (mode & (FIO_S_IXUSR | FIO_S_IXGRP | FIO_S_IXOTH)))
		mode = ACCESS_ALL;
	else
		mode = ACCESS_READ | ACCESS_WRITE;
	if ((mode & requested & ACCESS_ALL) == requested)
		return 0;
	return -EACCES;
}

static inline int clearAttributes(pfs_cache_t *inode)
{
	int error;
	pfs_cache_t *data =
	    pfsCacheGetData(inode->pfsMount, inode->sub, inode->block + 1, PFS_CACHE_FLAG_NOLOAD, &error);

	if (data) {
		memset(data->u.data, 0, BLOCK_SIZE);
		data->u.aentry->length = BLOCK_SIZE;
		pfsCacheMarkDirty(data);
		pfsCacheFree(data);
	}
	return error;
}

static inline int createDirectory(pfs_cache_t *inode, pfs_cache_t *parent)
{
	int error;
	pfs_blockinfo_t *run = &inode->u.inode->data[FIRST_DATA_SEGMENT];
	pfs_cache_t *data = pfsCacheGetData(inode->pfsMount, run->sub, run->number << inode->pfsMount->block_shift,
	    PFS_CACHE_FLAG_NOLOAD, &error);

	if (data) {
		pfsFillSelfAndParentDentries(data, &inode->u.inode->self, &parent->u.inode->self);
		pfsCacheMarkDirty(data);
		pfsCacheFree(data);
	}
	return error;
}

static inline int openAccess(int flags)
{
	static const char access[8] = { 0, ACCESS_READ, ACCESS_WRITE, ACCESS_READ | ACCESS_WRITE };
	int rights = access[flags & O_RDWR];

	if (flags & O_TRUNC)
		rights |= ACCESS_WRITE;
	return (flags & O_DIROPEN) ? rights | ACCESS_READ : rights;
}

/*
 * Opens a file or a directory, or makes a file, a directory or a link. file is the slot to open it in; for
 * symlink(), the target of the link instead, and NULL for mkdir().
 */
static int openFile(pfs_mount_t *mount, pfs_file_slot_t *file, const char *path, int flags, int mode)
{
	char name[NAME_MAX + 1];
	int error = 0;
	pfs_cache_t *dir, *inode, *data;

	dir = pfsInodeGetParent(mount, NULL, path, name, &error);
	if (!dir)
		return error;
	inode = pfsInodeGetFileInDir(dir, name, &error);
	if (inode) {
		u_short requested = openAccess(flags);
		int depth = 0;

		if ((mode & CREATE_ONLY) || (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
			error = -EEXIST;
			goto done;
		}
		while (INODE_TYPE(inode) == FIO_S_IFLNK) {
			if (depth++ >= MAX_LINKS) {
				error = -ELOOP;
				goto done;
			}
			dir = pfsInodeGetParent(mount, dir, LINK_PATH(inode), name, &error);
			pfsCacheFree(inode); /* NOTE: bug: if !dir the end releases it again, even if others use it */
			if (!dir)
				goto done;
			inode = pfsInodeGetFileInDir(dir, name, &error);
			if (!inode)
				goto done;
		}
		if (!(flags & O_DIROPEN)) {
			if (INODE_TYPE(inode) == FIO_S_IFDIR)
				error = -EISDIR;
		} else if (INODE_TYPE(inode) != FIO_S_IFDIR) {
			error = -ENOTDIR;
		}
		if (error)
			goto done;
		error = pfsCheckAccess(inode, requested);
		if (error)
			goto done;
		if (flags & O_TRUNC) {
			error = clearAttributes(inode);
			if (error)
				goto done;
			inode->u.inode->size = 0;
			inode->u.inode->attr &= ~PFS_FIO_ATTR_CLOSED;
			pfsCacheMarkDirty(inode);
			pfsFreeZones(inode);
		}
	} else if ((flags & O_CREAT) && error == -ENOENT) {
		error = pfsCheckAccess(dir, ACCESS_WRITE);
		if (error)
			goto done;
		inode = pfsInodeCreate(dir, mode, mount->uid, mount->gid, &error);
		if (!inode)
			goto done;
		if ((mode & FIO_S_IFMT) == FIO_S_IFLNK) {
			/* NOTE: bug: a target over 903 characters overwrites the metadata. */
			strcpy(LINK_PATH(inode), (const char *)file);
			file = NULL;
		}
		if ((mode & FIO_S_IFMT) == FIO_S_IFDIR)
			error = createDirectory(inode, dir);
		else
			error = clearAttributes(inode);
		if (error)
			goto done;
		/* NOTE: bug: if there is no room for the entry the zones of the inode stay allocated. */
		data = pfsDirAddEntry(dir, name, &inode->u.inode->self, mode, &error);
		if (data) {
			pfsInodeSetTimeParent(dir, data);
			pfsCacheFree(data);
		}
	}
done:
	pfsCacheFree(dir);
	if (!error && file && inode) {
		file->inode = inode;
		if (flags & O_APPEND)
			file->offset.file = inode->u.inode->size;
		else
			file->offset.file = 0;
		error = pfsBlockInitPos(file->inode, &file->pos, file->offset.file);
		if (!error) {
			if ((flags & O_WRONLY) && (inode->u.inode->attr & PFS_FIO_ATTR_CLOSED)) {
				inode->u.inode->attr &= ~PFS_FIO_ATTR_CLOSED;
				pfsCacheMarkDirty(inode);
				if (mount->flags & SCE_MT_ROBUST)
					pfsCacheFlushAllDirty(mount);
			}
			error = pfsFioCheckForLastError(mount, error);
			if (!error)
				return 0;
		}
		file->inode = NULL;
	}
	pfsCacheFree(inode);
	return pfsFioCheckForLastError(mount, error);
}

static void pfsFioCloseFileSlot(pfs_file_slot_t *file)
{
	pfs_mount_t *mount = file->inode->pfsMount;

	if (file->handle->mode & O_WRONLY) {
		if (file->buffer.dirty)
			mount->device->transfer(mount->fd, file->buffer.data, file->buffer.sub, file->buffer.sector, 1,
			    ATA_DIR_WRITE); /* NOTE: bug: an error is not reported, and the data is lost */
		pfsInodeSetTime(file->inode);
		file->inode->u.inode->attr |= PFS_FIO_ATTR_CLOSED;
		if (mount->flags & SCE_MT_ROBUST)
			pfsCacheFlushAllDirty(mount);
	}
	pfsCacheFree(file->pos.entry);
	pfsCacheFree(file->inode);
	memset(file, 0, sizeof(pfs_file_slot_t));
}

static inline u_int fileSector(pfs_mount_t *mount, pfs_blockpos_t *pos, pfs_blockinfo_t *run)
{
	return ((run->number + pos->zone) << mount->sector_shift) + pos->offset / SECTOR_SIZE;
}

/*
 * Moves a part of the sector at the position through the buffer of the file, or a whole one if ptr is not
 * aligned. Returns the bytes moved.
 */
static int fileTransferRemainder(pfs_file_slot_t *file, u_char *ptr, u_int size, int mode)
{
	pfs_mount_t *mount = file->inode->pfsMount;
	pfs_blockpos_t *pos = &file->pos;
	pfs_unaligned_io_t *buffer = &file->buffer;
	pfs_blockinfo_t *run = pfsBlockGetCurrent(pos);
	u_int sector = fileSector(mount, pos, run);
	u_int offset = pos->offset % SECTOR_SIZE;
	u_int length;
	int error;

	if (buffer->sector != sector || buffer->sub != run->sub) {
		if (file->buffer.dirty) {
			error = mount->device->transfer(mount->fd, file->buffer.data, buffer->sub, buffer->sector, 1,
			    ATA_DIR_WRITE);
			if (error)
				return error;
			file->buffer.dirty = 0;
		}
		buffer->sub = run->sub; /* NOTE: bug: a second try after a failed read takes the old bytes */
		buffer->sector = sector;
		if (offset || file->offset.file != file->inode->u.inode->size) {
			error = mount->device->transfer(mount->fd, buffer->data, buffer->sub, buffer->sector, 1,
			    ATA_DIR_READ);
			if (error)
				return error | TRANSFER_ERROR;
		}
	}
	{
		u_char *data = buffer->data;
		void *src, *dst;
		u_int count = size;

		length = SECTOR_SIZE - offset;
		if (mode == ATA_DIR_READ) {
			dst = ptr;
			src = data + offset;
		} else {
			dst = data + offset;
			src = ptr;
		}
		length = length > count ? count : length;
		memcpy(dst, src, length);
		size = length;
	}
	if (mode == ATA_DIR_WRITE) {
		if (mount->flags & SCE_MT_ROBUST) {
			error = mount->device->transfer(mount->fd, buffer->data, buffer->sub, buffer->sector, 1,
			    ATA_DIR_WRITE);
			if (error)
				return error;
		} else {
			buffer->dirty = 1;
		}
	}
	return size;
}

/*
 * The bytes from pos to the end of its segment.
 * NOTE: bug: in 32 bits: when exactly 4 GB are left the result is 0, and the transfer skips them.
 */
#define SEGMENT_LEFT(run, pos, mount) (((run)->count - (pos)->zone) * (mount)->zone_size - (pos)->offset)

#define PTR_ALIGN_MASK 3 /* the drive moves data only to and from whole words */

/*
 * Reads or writes at the position of a file. Whole sectors go straight between ptr and the drive. A write
 * past the last segment extends it if it can, or else adds segments.
 */
static int fileTransfer(pfs_file_slot_t *file, u_char *ptr, u_int size, int mode)
{
	int result = 0;
	pfs_mount_t *mount = file->inode->pfsMount;
	pfs_blockpos_t *pos = &file->pos;
	u_int requested = size;
	pfs_blockinfo_t *run = pfsBlockGetCurrent(pos);
	u64 left;

	if (mode == ATA_DIR_WRITE && pos->segment == file->inode->u.inode->segments - 1) {
		left = SEGMENT_LEFT(run, pos, mount);
		if (left < size)
			pfsBlockExpandSegment(file->inode, pos, ZONES_FOR(size - left, mount->zone_size));
	}
	while (size) {
		run = pfsBlockGetCurrent(pos);
		left = SEGMENT_LEFT(run, pos, mount);
		if (!left) {
			if (pos->segment == file->inode->u.inode->segments - 1) {
				/* NOTE: bug: the length of the message passes for that of the data. */
				if (mode == ATA_DIR_READ)
					return printf("pfs: panic: this is a bug\n");
				result = pfsBlockAllocNewSegment(file->inode, pos, ZONES_FOR(size, mount->zone_size));
				if (result < 0)
					break;
			} else {
				result = pfsBlockSeekNextSegment(file->inode, pos);
				if (result)
					return result;
			}
			run = pfsBlockGetCurrent(pos);
			left = SEGMENT_LEFT(run, pos, mount);
		}
		if (!left)
			return printf("pfs: panic: there is no zone.\n");
		if (pos->offset % SECTOR_SIZE || size < SECTOR_SIZE || ((u_int)ptr & PTR_ALIGN_MASK)) {
			result = fileTransferRemainder(file, ptr, size, mode);
			if (result < 0)
				break;
		} else {
			u_int count, sector;
			int available = left / SECTOR_SIZE;

			count = (size / SECTOR_SIZE) < available ? (size / SECTOR_SIZE) : available;
			sector = fileSector(mount, pos, run);
			/* NOTE: bug: the buffer may hold a newer copy of a sector, or write an old one later. */
			result = mount->device->transfer(mount->fd, ptr, run->sub, sector, count, mode);
			if (result < 0) {
				result |= TRANSFER_ERROR;
				break;
			}
			result = count * SECTOR_SIZE;
		}
		size -= result;
		file->offset.file += result;
		ptr += result;
		if (file->offset.file > file->inode->u.inode->size) {
			file->inode->u.inode->size = file->offset.file;
			pfsCacheMarkDirty(file->inode);
		}
		pos->zone += pfsBlockSyncPos(pos, result);
	}
	return result < 0 ? result : requested;
}

static long long _seek(pfs_file_slot_t *file, long long offset, int whence, int flags)
{
	u64 base, target;
	int error;

	if (flags & O_DIROPEN)
		return -EISDIR;
	switch (whence) {
	case SEEK_SET:
		base = 0;
		break;
	case SEEK_CUR:
		base = file->offset.file;
		break;
	case SEEK_END:
		base = file->inode->u.inode->size;
		break;
	default:
		return -EINVAL;
	}
	target = base + offset;
	if ((offset < 0 && target > base) || (offset > 0 && target < base) || target > file->inode->u.inode->size)
		return -EINVAL;
	pfsCacheFree(file->pos.entry);
	error = pfsBlockInitPos(file->inode, &file->pos, target);
	if (!error) {
		file->offset.file = target;
	} else {
		file->offset.file = 0;
		pfsBlockInitPos(file->inode, &file->pos, 0);
	}
	return error ? (long long)error : target;
}

static void fioStatFiller(pfs_cache_t *entry, struct stat *stat)
{
	stat->st_mode = entry->u.inode->mode;
	stat->st_attr = entry->u.inode->attr;
	stat->st_size = entry->u.inode->size;
	stat->st_hisize = entry->u.inode->size >> 32;
	memcpy(stat->st_ctime, &entry->u.inode->ctime, sizeof(pfs_datetime_t));
	memcpy(stat->st_atime, &entry->u.inode->atime, sizeof(pfs_datetime_t));
	memcpy(stat->st_mtime, &entry->u.inode->mtime, sizeof(pfs_datetime_t));
	stat->st_private[0] = entry->u.inode->uid;
	stat->st_private[1] = entry->u.inode->gid;
	stat->st_private[2] = entry->u.inode->allocated_zones;
	stat->st_private[3] = entry->u.inode->segments;
	stat->st_private[4] = 0;
	stat->st_private[5] = 0;
}

/* Removes the entry name of dir and frees the zones of its inode. Releases dir and inode. */
static int pfsInodeRemove(pfs_cache_t *dir, pfs_cache_t *inode, const char *name)
{
	int error = 0;
	pfs_cache_t *data = pfsDirRemoveEntry(dir, name);

	if (data) {
		pfsInodeSetTimeParent(dir, data);
		pfsCacheFree(data);
	} else {
		error = -ENOENT;
	}
	pfsCacheFree(dir);
	if (!error) {
		/* A freed inode is not to be written. */
		inode->state.fields.flags &= ~PFS_CACHE_FLAG_DIRTY;
		pfsBitmapFreeInodeBlocks(inode);
		if (dir->pfsMount->flags & SCE_MT_ROBUST)
			pfsCacheFlushAllDirty(dir->pfsMount);
	}
	pfsCacheFree(inode);
	return error;
}

#define SAME_BLOCK(a, b) ((a).number == (b).number && (a).sub == (b).sub)

static int _remove(pfs_mount_t *mount, const char *path, int directory)
{
	char name[NAME_MAX + 1];
	int error = 0;
	pfs_cache_t *dir = pfsInodeGetParent(mount, NULL, path, name, &error);
	pfs_cache_t *inode;

	if (!dir)
		return error;
	inode = pfsInodeGetFileInDir(dir, name, &error);
	if (inode) {
		if (directory) {
			if (INODE_TYPE(inode) != FIO_S_IFDIR)
				error = -ENOTDIR;
			else if (!pfsCheckDirForFiles(inode))
				error = -ENOTEMPTY;
			else if (SAME_BLOCK(inode->u.inode->self, mount->root)
			    || SAME_BLOCK(inode->u.inode->self, mount->current))
				error = -EBUSY;
		} else if (INODE_TYPE(inode) == FIO_S_IFDIR) {
			error = -EISDIR;
		}
		if (!error) {
			/* NOTE: bug: a file of user 0 is removed even if the mount is read only. */
			if (inode->u.inode->uid)
				error = pfsCheckAccess(inode, ACCESS_WRITE);
			if (inode->state.fields.nused > 1)
				error = -EBUSY;
			if (!error)
				return pfsInodeRemove(dir, inode, name);
		}
		pfsCacheFree(inode);
	}
	pfsCacheFree(dir);
	return pfsFioCheckForLastError(mount, error);
}

/* Writes the changed sectors in the buffers of the open files, of every mount. */
static void _sync(void)
{
	u_int i;

	for (i = 0; i < pfsConfig.maxOpen; i++) {
		if (pfsFileSlots[i].buffer.dirty) {
			pfs_file_slot_t *file = &pfsFileSlots[i];
			pfs_unaligned_io_t *buffer = &file->buffer;
			pfs_mount_t *mount = file->inode->pfsMount;

			mount->device->transfer(mount->fd, file->buffer.data, buffer->sub, buffer->sector, 1,
			    ATA_DIR_WRITE);
			pfsFileSlots[i].buffer.dirty = 0; /* NOTE: bug: even if the write failed: the data is lost */
		}
	}
}

static void pfsFioDevctlCloseAll(void)
{
	u_int i;

	for (i = 0; i < pfsConfig.maxOpen; i++)
		if (pfsFileSlots[i].handle)
			pfsFioCloseFileSlot(&pfsFileSlots[i]);
	for (i = 0; i < pfsConfig.maxMount; i++) {
		pfs_mount_t *mount = pfsGetMountedUnit(i);

		if (mount)
			pfsCacheFlushAllDirty(mount);
	}
}

static int pfsFioInit(iop_device_t *dev)
{
	struct SemaParam param;

	param.attr = SA_THPRI;
	param.initCount = 1;
	param.maxCount = 1;
	param.option = 0;
	pfsFioSema = CreateSema(&param);
	return 0;
}

static int pfsFioDeinit(iop_device_t *dev)
{
	pfsFioDevctlCloseAll();
	DeleteSema(pfsFioSema);
	return 0;
}

/* The argument of format(). */
typedef struct {
	u_int zone_size;        /* in bytes */
	u_int option;           /* FORMAT_OPTION_FILL: fill is given */
	u_int fill;             /* for pfsFormat() */
} FormatArgs;

#define FORMAT_OPTION_FILL (('-' << 8) | 'f') /* -f */

static int pfsFioFormat(iop_file_t *f, const char *name, const char *path, void *arg, int length)
{
	FormatArgs *params = arg;
	u_int fill = 0;
	pfs_block_device_t *device;
	int fd, result;

	if (length == sizeof(FormatArgs) && params->option == FORMAT_OPTION_FILL)
		fill = params->fill;
	device = pfsGetBlockDeviceTable(path);
	if (!device)
		return -ENXIO;
	WaitSema(pfsFioSema);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		result = fd;
	} else {
		result = pfsFormat(device, fd, params->zone_size, fill);
		close(fd);
	}
	SignalSema(pfsFioSema);
	return result;
}

/* Fails if inode is dir or a directory above it: a directory cannot be moved inside itself. */
static inline int checkAncestor(pfs_cache_t *dir, pfs_cache_t *inode)
{
	int error = 0;
	pfs_cache_t *current = pfsCacheUsedAdd(dir);

	do {
		pfs_cache_t *parent;

		if (current == inode) {
			error = -EINVAL;
			break;
		}
		parent = pfsInodeGetFileInDir(current, "..", &error);
		pfsCacheFree(current);
		if (parent == current)
			break;
		current = parent;
	} while (current);
	pfsCacheFree(current);
	return error;
}

static inline int _rename(pfs_mount_t *mount, const char *old_path, const char *new_path)
{
	char old_name[NAME_MAX + 1], new_name[NAME_MAX + 1];
	int error = 0;
	pfs_cache_t *inode = NULL, *new_dir = NULL, *target = NULL;
	pfs_cache_t *removed = NULL, *added = NULL, *parent = NULL, *replaced = NULL;
	pfs_cache_t *old_dir = pfsInodeGetParent(mount, NULL, old_path, old_name, &error);
	int directory, same;

	if (!old_dir)
		return error;
	if (old_dir->state.fields.nused != 1) {
		error = -EBUSY;
		goto done;
	}
	inode = pfsInodeGetFileInDir(old_dir, old_name, &error);
	if (!inode)
		goto done;
	new_dir = pfsInodeGetParent(mount, NULL, new_path, new_name, &error);
	if (!new_dir)
		goto done;
	directory = INODE_TYPE(inode) == FIO_S_IFDIR;
	same = old_dir == new_dir;
	if (new_dir->state.fields.nused != 1 && !(same && new_dir->state.fields.nused == 2)) {
		error = -EBUSY;
		goto done;
	}
	target = pfsInodeGetFileInDir(new_dir, new_name, &error);
	if (target) {
		if (directory && INODE_TYPE(target) != FIO_S_IFDIR)
			error = -ENOTDIR;
		else if (directory && !pfsCheckDirForFiles(target))
			error = -ENOTEMPTY;
		else if (!directory && INODE_TYPE(target) == FIO_S_IFDIR)
			error = -EISDIR;
		else if (target->state.fields.nused > 1)
			error = -EBUSY; /* NOTE: bug: also for a file renamed to its own name, tested too late */
		else if (inode == target)
			goto done;
	} else if (error == -ENOENT) {
		error = 0;
	}
	if (error)
		goto done;
	if (directory && !same)
		error = checkAncestor(new_dir, inode);
	if (error)
		goto discard;
	if (!strcmp(old_name, ".") || !strcmp(old_name, "..") || !strcmp(new_name, ".") || !strcmp(new_name, "..")) {
		error = -EINVAL;
	} else {
		error = pfsCheckAccess(old_dir, ACCESS_WRITE | ACCESS_EXEC);
		if (!error)
			error = pfsCheckAccess(new_dir, ACCESS_WRITE | ACCESS_EXEC);
	}
	if (error)
		goto discard;
	if (target) {
		replaced = pfsDirRemoveEntry(new_dir, new_name);
		if (!replaced)
			error = -ENOENT;
	}
	if (error)
		goto discard;
	removed = pfsDirRemoveEntry(old_dir, old_name);
	if (!removed) {
		error = -ENOENT;
	} else {
		added = pfsDirAddEntry(new_dir, new_name, &inode->u.inode->self, inode->u.inode->mode, &error);
		if (added && directory && !same)
			parent = pfsSetDentryParent(inode, &new_dir->u.inode->self, &error);
	}
	if (!error) {
		if (same) {
			if (removed != added)
				pfsCacheMarkDirty(removed);
		} else {
			pfsInodeSetTimeParent(old_dir, removed);
		}
		pfsInodeSetTimeParent(new_dir, added);
		if (parent) {
			pfsInodeSetTimeParent(inode, parent);
			pfsCacheFree(parent);
		}
		if (target) {
			target->state.fields.flags &= ~PFS_CACHE_FLAG_DIRTY;
			pfsBitmapFreeInodeBlocks(target);
		}
		if (mount->flags & SCE_MT_ROBUST)
			pfsCacheFlushAllDirty(mount);
		goto release;
	}
discard:
	/*
	 * The changed blocks leave the cache, to be read again from the disk.
	 * NOTE: bug: earlier changes not written yet are lost.
	 */
	if (replaced)
		replaced->pfsMount = NULL;
	if (removed)
		removed->pfsMount = NULL;
	if (added)
		added->pfsMount = NULL;
	if (target)
		target->pfsMount = NULL;
	old_dir->pfsMount = NULL;
	new_dir->pfsMount = NULL;
release:
	if (removed)
		pfsCacheFree(removed);
	if (added)
		pfsCacheFree(added);
	if (replaced)
		pfsCacheFree(replaced);
done:
	if (target)
		pfsCacheFree(target);
	pfsCacheFree(inode);
	pfsCacheFree(old_dir);
	pfsCacheFree(new_dir);
	return error;
}

static inline pfs_file_slot_t *getFreeFileSlot(void)
{
	u_int i;

	for (i = 0; i < pfsConfig.maxOpen; i++)
		if (!pfsFileSlots[i].handle)
			return &pfsFileSlots[i];
	printf("pfs: error: there is no free file slot\n");
	return NULL;
}

static int pfsFioOpen(iop_file_t *f, const char *path, int flags, int mode)
{
	int result = 0;
	pfs_mount_t *mount;
	pfs_file_slot_t *file;

	if (!path)
		return -ENOENT;
	mount = pfsFioGetMountedUnit(f->unit);
	if (!mount)
		return -ENODEV;
	file = getFreeFileSlot();
	if (!file) {
		result = -EMFILE;
	} else {
		result = openFile(mount, file, path, f->mode, (mode & MODE_PERMS) | FIO_S_IFREG);
		if (!result) {
			file->handle = f;
			f->privdata = file;
		}
	}
	SignalSema(pfsFioSema);
	return result;
}

static int pfsFioClose(iop_file_t *f)
{
	pfs_file_slot_t *file = f->privdata;
	int result = pfsFioCheckFileSlot(file);

	if (!result) {
		pfsFioCloseFileSlot(file);
		SignalSema(pfsFioSema);
	}
	return result;
}

static int pfsFioRead(iop_file_t *f, void *ptr, int size)
{
	pfs_file_slot_t *file = f->privdata;
	u_int count = size;
	int result = pfsFioCheckFileSlot(file);

	if (!result) {
		u64 end = file->inode->u.inode->size;
		if (file->offset.file + count > end)
			count = end - file->offset.file;
		if (!count)
			result = 0; /* redundant as written */
		else
			result = fileTransfer(file, ptr, count, ATA_DIR_READ);
		result = pfsFioCheckForLastError(file->inode->pfsMount, result);
		SignalSema(pfsFioSema);
	}
	return result;
}

static int pfsFioWrite(iop_file_t *f, void *ptr, int size)
{
	pfs_file_slot_t *file = f->privdata;
	u_int count = size;
	int result = pfsFioCheckFileSlot(file);

	if (!result) {
		pfs_mount_t *mount = file->inode->pfsMount;

		if (file->offset.file + count < file->offset.file)
			result = -EINVAL;
		else
			result = fileTransfer(file, ptr, count, ATA_DIR_WRITE);
		if (mount->flags & SCE_MT_ROBUST)
			pfsCacheFlushAllDirty(mount);
		result = pfsFioCheckForLastError(mount, result);
		SignalSema(pfsFioSema);
	}
	return result;
}

static int pfsFioLseek(iop_file_t *f, int offset, int whence)
{
	pfs_file_slot_t *file = f->privdata;
	int result = pfsFioCheckFileSlot(file);

	if (!result) {
		result = _seek(file, offset, whence, f->mode);
		SignalSema(pfsFioSema);
	}
	return result;
}

static long long pfsFioLseek64(iop_file_t *f, long long offset, int whence)
{
	pfs_file_slot_t *file = f->privdata;
	long long result = pfsFioCheckFileSlot(file);

	if (!result) {
		result = _seek(file, offset, whence, f->mode);
		SignalSema(pfsFioSema);
	}
	return result;
}

/* Writes the inode with a wrong checksum, so that reading it from the disk fails until it is written again. */
static int ioctl2InvalidateInode(pfs_cache_t *inode)
{
	inode->u.inode->checksum++;
	return inode->pfsMount->device->transfer(inode->pfsMount->fd, inode->u.data, inode->sub,
	    inode->block << geometry.sector_shift, 1 << geometry.sector_shift, ATA_DIR_WRITE);
}

static int pfsFioIoctl2(iop_file_t *f, int cmd, void *arg, u_int arglen, void *buf, u_int buflen)
{
	pfs_file_slot_t *file = f->privdata;
	pfs_mount_t *mount;
	int result;

	if ((f->mode & O_DIROPEN) && cmd != PIOCATTRREAD)
		return -EISDIR;
	if (!(f->mode & O_WRONLY) && cmd != PIOCATTRLOOKUP && cmd != PIOCATTRREAD && cmd != PIOCINVINODE)
		return -EACCES;
	result = pfsFioCheckFileSlot(file);
	if (result < 0)
		return result;
	mount = file->inode->pfsMount;
	switch (cmd) {
	case PIOCALLOC:
		result = pfsAllocZones(file->inode, *(u_int *)arg, EXPAND_PREALLOCATE);
		break;
	case PIOCFREE:
		pfsFreeZones(file->inode);
		break;
	case PIOCATTRADD:
	case PIOCATTRDEL:
	case PIOCATTRLOOKUP:
	case PIOCATTRREAD:
		result = ioctl2Attr(file->inode, cmd, arg, buf, &file->attr_offset);
		break;
	case PIOCINVINODE:
		result = ioctl2InvalidateInode(file->inode);
		break;
	default:
		result = -EINVAL;
	}
	if (mount->flags & SCE_MT_ROBUST)
		pfsCacheFlushAllDirty(mount);
	result = pfsFioCheckForLastError(mount, result);
	SignalSema(pfsFioSema);
	return result;
}

static int pfsFioDread(iop_file_t *f, void *buf)
{
	pfs_file_slot_t *file = f->privdata;
	struct dirent *dirent = buf;
	pfs_blockinfo_t run;
	int error;
	int result = pfsFioCheckFileSlot(file);
	pfs_mount_t *mount;

	if (result < 0)
		return result;
	mount = file->inode->pfsMount;
	if (INODE_TYPE(file->inode) != FIO_S_IFDIR) {
		result = -ENOTDIR;
	} else {
		/* Directory iteration advances only the low word of the file offset. */
		result = pfsGetNextDentry(file->inode, &file->pos, &file->offset.directory, dirent->d_name, &run);
		if (result > 0) {
			pfs_cache_t *inode = pfsInodeGetData(mount, run.sub, run.number, &error);

			if (inode) {
				fioStatFiller(inode, &dirent->d_stat);
				pfsCacheFree(inode);
			}
			if (error)
				result = error;
		}
	}
	result = pfsFioCheckForLastError(mount, result);
	SignalSema(pfsFioSema);
	return result;
}

static int pfsFioRemove(iop_file_t *f, const char *path)
{
	pfs_mount_t *mount = pfsFioGetMountedUnit(f->unit);
	int result;

	if (!mount)
		return -ENODEV;
	result = _remove(mount, path, 0);
	SignalSema(pfsFioSema);
	return result;
}

static int pfsFioRmdir(iop_file_t *f, const char *path)
{
	pfs_mount_t *mount;
	int result;

	if (path[strlen(path)] == '.') /* NOTE: bug: tests the terminator: "." gives another error */
		return -EINVAL;
	mount = pfsFioGetMountedUnit(f->unit);
	if (!mount)
		return -ENODEV;
	result = _remove(mount, path, 1);
	SignalSema(pfsFioSema);
	return result;
}

static int pfsFioMkdir(iop_file_t *f, const char *path, int mode)
{
	pfs_mount_t *mount;
	int result;

	mode = (mode & MODE_PERMS) | FIO_S_IFDIR | CREATE_ONLY;
	mount = pfsFioGetMountedUnit(f->unit);
	if (!mount)
		return -ENODEV;
	result = openFile(mount, NULL, path, O_CREAT | O_WRONLY, mode);
	SignalSema(pfsFioSema);
	return result;
}

static int pfsFioGetstat(iop_file_t *f, const char *path, void *stat)
{
	int error = 0;
	pfs_mount_t *mount = pfsFioGetMountedUnit(f->unit);
	pfs_cache_t *inode;

	if (!mount)
		return -ENODEV;
	inode = pfsInodeGetFile(mount, NULL, path, &error);
	if (inode) {
		fioStatFiller(inode, stat);
		pfsCacheFree(inode);
	}
	SignalSema(pfsFioSema);
	return pfsFioCheckForLastError(mount, error);
}

static int pfsFioChstat(iop_file_t *f, const char *path, void *buf, u_int mask)
{
	struct stat *stat = buf;
	u_int changes = mask;
	int error = 0;
	pfs_mount_t *mount = pfsFioGetMountedUnit(f->unit);
	pfs_cache_t *inode;

	if (!mount)
		return -ENODEV;
	inode = pfsInodeGetFile(mount, NULL, path, &error);
	if (inode) {
		error = pfsCheckAccess(inode, ACCESS_WRITE);
		if (!error) {
			pfsCacheMarkDirty(inode);
			if ((changes & FIO_CST_MODE) && INODE_TYPE(inode) != FIO_S_IFLNK)
				inode->u.inode->mode = (stat->st_mode & MODE_PERMS) | INODE_TYPE(inode);
			if (changes & FIO_CST_ATTR)
				inode->u.inode->attr =
				    (inode->u.inode->attr & ATTR_PROTECTED) | (stat->st_attr & ~ATTR_PROTECTED);
			if (changes & FIO_CST_SIZE)
				error = -EACCES;
			if (changes & FIO_CST_CT)
				memcpy(&inode->u.inode->ctime, stat->st_ctime, sizeof(pfs_datetime_t));
			if (changes & FIO_CST_AT)
				memcpy(&inode->u.inode->atime, stat->st_atime, sizeof(pfs_datetime_t));
			if (changes & FIO_CST_MT)
				memcpy(&inode->u.inode->mtime, stat->st_mtime, sizeof(pfs_datetime_t));
			if (changes & FIO_CST_PRVT) {
				inode->u.inode->uid = stat->st_private[0];
				inode->u.inode->gid = stat->st_private[1];
			}
			if (mount->flags & SCE_MT_ROBUST)
				pfsCacheFlushAllDirty(mount);
		}
		pfsCacheFree(inode);
	}
	SignalSema(pfsFioSema);
	return pfsFioCheckForLastError(mount, error);
}

static int pfsFioRename(iop_file_t *f, const char *old_path, const char *new_path)
{
	pfs_mount_t *mount = pfsFioGetMountedUnit(f->unit);
	int result;

	if (!mount)
		return -ENODEV;
	result = _rename(mount, old_path, new_path);
	SignalSema(pfsFioSema);
	return pfsFioCheckForLastError(mount, result);
}

static int pfsFioChdir(iop_file_t *f, const char *path)
{
	int error = 0;
	pfs_mount_t *mount = pfsFioGetMountedUnit(f->unit);
	pfs_cache_t *inode;

	if (!mount)
		return -ENODEV;
	inode = pfsInodeGetFile(mount, NULL, path, &error);
	if (inode) {
		if (INODE_TYPE(inode) != FIO_S_IFDIR) {
			error = -ENOTDIR;
		} else {
			error = pfsCheckAccess(inode, ACCESS_EXEC);
			if (!error)
				mount->current = inode->u.inode->self;
		}
		pfsCacheFree(inode);
	}
	SignalSema(pfsFioSema);
	return pfsFioCheckForLastError(mount, error);
}

static int pfsFioSync(iop_file_t *f, const char *dev, int flag)
{
	pfs_mount_t *mount = pfsFioGetMountedUnit(f->unit);

	if (mount) {
		_sync();
		pfsCacheFlushAllDirty(mount);
		SignalSema(pfsFioSema);
		return pfsFioCheckForLastError(mount, 0);
	}
	return -ENODEV;
}

static int pfsFioMount(iop_file_t *f, const char *name, const char *path, int flags, void *arg, int arglen)
{
	pfs_block_device_t *device = pfsGetBlockDeviceTable(path);
	int fd, result;

	if (!device)
		return -ENXIO;
	WaitSema(pfsFioSema);
	fd = open(path, flags & SCE_MT_RDONLY ? O_RDONLY : O_RDWR);
	if (fd < 0) {
		result = fd;
	} else {
		result = pfsMountDevice(device, fd, f->unit, flags);
		if (result < 0)
			close(fd);
	}
	SignalSema(pfsFioSema);
	return result;
}

static inline int mountBusy(pfs_mount_t *mount)
{
	u_int i;

	for (i = 0; i < pfsConfig.maxOpen; i++)
		if (pfsFileSlots[i].inode && pfsFileSlots[i].inode->pfsMount == mount)
			return 1;
	return 0;
}

static int pfsFioUmount(iop_file_t *f, const char *name)
{
	int result = 0;
	pfs_mount_t *mount = pfsFioGetMountedUnit(f->unit);

	if (!mount)
		return -ENODEV;
	if (mountBusy(mount)) {
		result = -EBUSY;
	} else {
		pfsCacheClose(mount);
		close(mount->fd);
		pfsClearMount(mount);
	}
	SignalSema(pfsFioSema);
	return result;
}

static int devctlFsckStat(pfs_mount_t *mount, int operation)
{
	int error;
	pfs_cache_t *entry = pfsCacheAllocClean(&error);

	if (entry) {
		error = pfsFsckStat(mount, entry->u.data, PFS_FSCK_STAT_ERRORS_FIXED, operation);
		pfsCacheFree(entry);
	}
	return error;
}

static int pfsFioDevctl(iop_file_t *f, const char *name, int cmd, void *arg, u_int arglen, void *buf, u_int buflen)
{
	int result = 0;
	pfs_mount_t *mount = pfsFioGetMountedUnit(f->unit);

	if (!mount)
		return -ENODEV;
	switch (cmd) {
	case PDIOC_ZONESZ:
		result = mount->zone_size;
		break;
	case PDIOC_ZONEFREE:
		result = mount->free_zones;
		break;
	case PDIOC_CLOSEALL:
		pfsFioDevctlCloseAll();
		break;
	case PDIOC_GETFSCKSTAT:
		result = devctlFsckStat(mount, PFS_MODE_CHECK_FLAG);
		break;
	case PDIOC_CLRFSCKSTAT:
		result = devctlFsckStat(mount, PFS_MODE_REMOVE_FLAG);
		break;
	case PDIOC_SETUID:
		mount->uid = *(u_short *)arg;
		break;
	case PDIOC_SETGID:
		mount->gid = *(u_short *)arg;
		break;
	case PDIOC_SHOWBITMAP:
		zshow(mount);
		break;
	default:
		result = -EINVAL;
	}
	SignalSema(pfsFioSema);
	return result;
}

static int pfsFioSymlink(iop_file_t *f, const char *target, const char *path)
{
	int mode = CREATE_ONLY | FIO_S_IFLNK | 0777;
	pfs_mount_t *mount;
	int result;

	if (!target || !path)
		return -ENOENT;
	mount = pfsFioGetMountedUnit(f->unit);
	if (!mount)
		return -ENODEV;
	result = openFile(mount, (pfs_file_slot_t *)target, path, O_CREAT | O_WRONLY, mode);
	SignalSema(pfsFioSema);
	return result;
}

static int pfsFioReadlink(iop_file_t *f, const char *path, char *buf, u_int buflen)
{
	int result = 0;
	pfs_mount_t *mount;
	pfs_cache_t *inode;

	if ((int)buflen < 0)
		return -EINVAL;
	mount = pfsFioGetMountedUnit(f->unit);
	if (!mount)
		return -ENODEV;
	inode = pfsInodeGetFile(mount, NULL, path, &result);
	if (inode) {
		if (INODE_TYPE(inode) != FIO_S_IFLNK) {
			result = -EINVAL;
		} else {
			result = strlen(LINK_PATH(inode));
			if ((int)buflen < result)
				result = buflen;
			memcpy(buf, LINK_PATH(inode), result);
		}
		pfsCacheFree(inode);
	}
	SignalSema(pfsFioSema);
	return pfsFioCheckForLastError(mount, result);
}

static int pfsFioIoctl(iop_file_t *f, int cmd, void *arg)
{
	return -1;
}

static iop_device_ops_t pfsOps = {
	pfsFioInit,
	pfsFioDeinit,
	pfsFioFormat,
	pfsFioOpen,
	pfsFioClose,
	pfsFioRead,
	pfsFioWrite,
	pfsFioLseek,
	pfsFioIoctl,
	pfsFioRemove,
	pfsFioMkdir,
	pfsFioRmdir,
	(void *)pfsFioOpen,         /* dopen */
	pfsFioClose,                /* dclose */
	pfsFioDread,
	pfsFioGetstat,
	pfsFioChstat,
	pfsFioRename,
	pfsFioChdir,
	pfsFioSync,
	pfsFioMount,
	pfsFioUmount,
	pfsFioLseek64,
	pfsFioDevctl,
	pfsFioSymlink,
	pfsFioReadlink,
	pfsFioIoctl2,
};

static iop_device_t pfsFioDev = {
	"pfs",
	IOP_DT_FS | IOP_DT_FSEXT,
	1,
	"PFS",
	&pfsOps,
};

static char *pfsFilename;       /* the name of the module, for the message of usage */

static int printPfsArgError(void)
{
	printf("pfs: error: Usage: %s [-m <maxmount>] [-o <maxopen>]\n", pfsFilename);
	return NO_RESIDENT_END;
}

/* Nothing to set up in the OSD version of the driver. */
static void pfsOsdInit(void)
{}

static inline int allocateFileSlots(void)
{
	u_int size = pfsConfig.maxOpen * sizeof(pfs_file_slot_t);

	pfsFileSlots = pfsAllocMem(size);
	if (!pfsFileSlots)
		return -ENOMEM;
	memset(pfsFileSlots, 0, size);
	return 0;
}

#define MIN_BUFFERS 8
#define MAX_SLOTS 32 /* the most -m and -o allow */

int start(int argc, char **argv)
{
	u_int buffers;
	char *slash;

	pfsOsdInit();
	buffers = MIN_BUFFERS;
	slash = strrchr(*argv, '/');
	if (!slash)
		pfsFilename = *argv;
	else
		pfsFilename = slash + 1;
	for (argc--, argv++; argc > 0 && **argv == '-'; argc--, argv++) {
		u_int value;

		if (!strcmp("-m", *argv)) {
			argc--;
			argv++;
			if (argc <= 0)
				return printPfsArgError();
			value = strtol(*argv, NULL, 10);
			pfsConfig.maxMount = (value < 1 || value > MAX_SLOTS) ? pfsConfig.maxMount : value;
		} else if (!strcmp("-o", *argv)) {
			/* NOTE: bug: the value of -o and -n is not counted: the loop goes past argv. */
			value = strtol(*++argv, NULL, 10);
			pfsConfig.maxOpen = (value < 1 || value > MAX_SLOTS) ? pfsConfig.maxOpen : value;
		} else if (!strcmp("-n", *argv)) {
			value = strtol(*++argv, NULL, 10);
			if (value > buffers)
				buffers = value;
			if (buffers > MAX_BUFFERS) {
				printf("pfs: error: number of buffers larger than 127.\n");
				return -EINVAL;
			}
		} else {
			return printPfsArgError();
		}
	}
	printf("pfs: max mount %d, max open %d, %d bufs\n", pfsConfig.maxMount, pfsConfig.maxOpen, buffers);
	if (buffers < 2 * pfsConfig.maxOpen + MIN_BUFFERS)
		printf("pfs: warning: you may need %d buffers, but I have only %d.\n",
		    2 * pfsConfig.maxOpen + MIN_BUFFERS, buffers);
	if (sizeof(pfs_inode_t) != BLOCK_SIZE)
		printf("pfs: error: invalied desc size, %d\n", sizeof(pfs_inode_t));
	if (pfsAllocMountBuffer(pfsConfig.maxMount) < 0 || allocateFileSlots() < 0
	    || pfsCacheInit(buffers, geometry.block_size) < 0)
		return NO_RESIDENT_END;
	DelDrv("pfs");
	if (AddDrv(&pfsFioDev))
		return NO_RESIDENT_END;
	printf("pfs: version %04x driver start. This is OSD VERSION !!!!!!!!!!!\n", PFS_VERSION);
	return RESIDENT_END;
}
