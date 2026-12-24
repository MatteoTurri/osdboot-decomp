/*
 * Directories and paths. The entries of a directory are records that fill its sectors: the last one of a
 * sector has the free space in its length, and none goes over two sectors. A removed entry leaves its
 * space to the record before it; the first of a sector stays, empty.
 */
#include <stdio.h>
#include <sysclib.h>
#include "pfs.h"

typedef struct {
	u_int number; /* the zone of the inode; 0 in an empty record */
	u_char sub; /* the partition of the inode */
	u_char len; /* of the name; 0 in an empty record */
	u_short alloc; /* file type in the upper four bits, record size in the lower twelve */
	char name[0]; /* without a terminator */
} pfs_dentry_t;

/* What pfsGetDentry() looks for. */
#define DIR_FIND 0 /* the entry name */
#define DIR_SPACE 1 /* a record with room for name */
#define DIR_NONEMPTY 2 /* an entry besides "." and ".." */

#define DIR_LENGTH_MASK 0x0fff
#define DIR_LENGTH(e) ((e)->alloc & DIR_LENGTH_MASK)
#define DIR_USED(n) RECORD_SIZE(sizeof(pfs_dentry_t) + (n))
/* The second word of the record of a directory, without its partition. */
#define DIR_HEADER(n, size) (((FIO_S_IFDIR | (size)) << 16) | ((n) << 8))

static int pfsSymbolicLinks = 0; /* links being followed, one inside the other */

static inline int is_child_entry(pfs_dentry_t *entry)
{
	if (entry->len && strcmp(entry->name, ".") && strcmp(entry->name, ".."))
		return 1;
	return 0;
}

static inline int same_name(pfs_dentry_t *entry, const char *name, u_int len)
{
	if (len != entry->len)
		return 0;
	return !memcmp(name, entry->name, entry->len);
}

/* Finds a record of a directory: returns its block, with a reference, and its place in out and offset. */
static pfs_cache_t *pfsGetDentry(pfs_cache_t *dir, const char *name, pfs_dentry_t **out, u_int *offset, int operation)
{
	pfs_blockpos_t pos;
	int result;
	pfs_cache_t *data;
	pfs_dentry_t *entry;
	u_char *end;
	u_int len = 0, needed = 0;

	if (name) {
		len = strlen(name);
		needed = DIR_USED(len);
	}
	*offset = 0;
	pos.entry = pfsCacheUsedAdd(dir);
	pos.segment = FIRST_DATA_SEGMENT;
	pos.zone = 0;
	pos.offset = 0;
	data = pfsGetDentriesChunk(&pos, &result);
	if (!data) {
		pfsCacheFree(pos.entry);
		return NULL;
	}
	entry = data->u.data;
	end = (u_char *)entry;
	while (*offset < dir->u.inode->size) {
		if (end >= data->u.bytes + geometry.block_size) {
			if (pfsInodeSync(&pos, geometry.block_size, dir->u.inode->segments))
				break;
			pfsCacheFree(data);
			data = pfsGetDentriesChunk(&pos, &result);
			if (!data)
				break;
			entry = data->u.data;
		}
		end = (u_char *)entry + SECTOR_SIZE;
		while ((u_char *)entry < end) {
			u_int length = DIR_LENGTH(entry);
			u_int used;

			if (length & RECORD_ALIGN_MASK) {
				printf("pfs: error: dentry allocated length/4 != 0\n");
				goto done;
			}
			used = DIR_USED(entry->len);
			if (length < used) {
				printf("pfs: error: dentry is too small\n");
				goto done;
			}
			if ((u_char *)entry + length > end) {
				printf("pfs: error: dentry across sectors\n");
				goto done;
			}
			switch (operation) {
			case DIR_FIND:
				result = same_name(entry, name, len);
				break;
			case DIR_SPACE:
				result = (!entry->number && length >= needed) || length - used >= needed;
				break;
			case DIR_NONEMPTY:
				result = is_child_entry(entry);
				break;
			default:
				goto done;
			}
			if (result) {
				*out = entry;
				pfsCacheFree(pos.entry);
				return data;
			}
			entry = (pfs_dentry_t *)((u_char *)entry + length);
			*offset += length;
		}
	}
done:
	pfsCacheFree(data);
	pfsCacheFree(pos.entry);
	return NULL;
}

void pfsFillSelfAndParentDentries(pfs_cache_t *entry, pfs_blockinfo_t *self, pfs_blockinfo_t *parent)
{
	/* Each of "." and ".." fits in one word after the fixed part of its record. */
	struct {
		u_int number;
		u_int header;
		u_int name;
	} *records = (void *)entry->u.words;

	memset(records, 0, geometry.block_size);
	records[0].number = self->number;
	records[0].header = self->sub | DIR_HEADER(1, DIR_USED(1));
	records[0].name = '.';
	records[1].number = parent->number;
	records[1].header = parent->sub | DIR_HEADER(2, SECTOR_SIZE - DIR_USED(1));
	records[1].name = '.' | ('.' << 8);
}

void pfsInodeSetTimeParent(pfs_cache_t *dir, pfs_cache_t *data)
{
	pfsInodeSetTime(dir);
	pfsCacheMarkDirty(data);
}

pfs_cache_t *pfsSetDentryParent(pfs_cache_t *dir, pfs_blockinfo_t *parent, int *error)
{
	u_int offset;
	pfs_cache_t *data = pfsGetDentriesAtPos(dir, 0, &offset, error);

	if (data) {
		pfs_dentry_t *entry = (pfs_dentry_t *)(data->u.bytes + DIR_USED(1));

		entry->number = parent->number;
		entry->sub = parent->sub;
		return data;
	}
	return NULL;
}

static pfs_cache_t *pfsFillDentry(pfs_cache_t *data, pfs_dentry_t *entry, const char *name, pfs_blockinfo_t *run,
    u_int size, u_short mode)
{
	entry->number = run->number;
	entry->sub = run->sub;
	entry->len = strlen(name);
	entry->alloc = size | (mode & FIO_S_IFMT);
	memcpy(entry->name, name, entry->len);
	return data;
}

/*
 * Adds an entry in the free space of a record, or in a new sector. Returns the block changed, which the
 * caller marks dirty.
 */
pfs_cache_t *pfsDirAddEntry(pfs_cache_t *dir, const char *name, pfs_blockinfo_t *run, u_short mode, int *error)
{
	pfs_dentry_t *entry;
	u_int offset, within;
	pfs_cache_t *data = pfsGetDentry(dir, name, &entry, &offset, DIR_SPACE);

	if (data) {
		u_int length = DIR_LENGTH(entry);
		u_int space = length;

		if (entry->len)
			space -= DIR_USED(entry->len);
		entry->alloc = (entry->alloc & FIO_S_IFMT) | (length - space);
		entry = (pfs_dentry_t *)((u_char *)entry + DIR_LENGTH(entry));
		return pfsFillDentry(data, entry, name, run, space, mode);
	}
	*error = pfsAllocZones(dir, SECTOR_SIZE, EXPAND_IF_NEEDED);
	if (*error >= 0) {
		data = pfsGetDentriesAtPos(dir, dir->u.inode->size, &within, error);
		if (data) {
			dir->u.inode->size += SECTOR_SIZE;
			entry = (pfs_dentry_t *)(data->u.bytes + within);
			return pfsFillDentry(data, entry, name, run, SECTOR_SIZE, mode);
		}
	}
	return NULL;
}

/* Removes an entry; the last sector goes too if it was its only one. Returns the block as pfsDirAddEntry(). */
pfs_cache_t *pfsDirRemoveEntry(pfs_cache_t *dir, const char *name)
{
	pfs_dentry_t *entry;
	u_int offset;
	int walked = 0;
	pfs_dentry_t *prev = NULL;
	pfs_cache_t *data = pfsGetDentry(dir, name, &entry, &offset, DIR_FIND);

	if (data) {
		int sector = ((u_char *)entry - data->u.bytes) / SECTOR_SIZE;
		pfs_dentry_t *record = (pfs_dentry_t *)(data->u.bytes + sector * SECTOR_SIZE);

		while (walked < SECTOR_SIZE) {
			u_int length = DIR_LENGTH(record);

			if (record == entry) {
				if (prev) {
					prev->alloc =
					    (prev->alloc & FIO_S_IFMT) | (DIR_LENGTH(prev) + DIR_LENGTH(record));
				} else {
					record->number = 0;
					record->len = 0;
					if (dir->u.inode->size && offset + length >= dir->u.inode->size)
						dir->u.inode->size -= length;
				}
				return data;
			}
			walked += length;
			prev = record;
			record = (pfs_dentry_t *)((u_char *)record + length);
		}
	}
	return NULL;
}

static inline pfs_cache_t *find_child_entry(pfs_cache_t *dir, pfs_dentry_t **entry, u_int *offset)
{
	return pfsGetDentry(dir, NULL, entry, offset, DIR_NONEMPTY);
}

/* Returns 1 if the directory is empty. */
int pfsCheckDirForFiles(pfs_cache_t *dir)
{
	pfs_dentry_t *entry;
	u_int offset;
	pfs_cache_t *data = find_child_entry(dir, &entry, &offset);

	if (data) {
		pfsCacheFree(data);
		return 0;
	}
	return 1;
}

/* The inode of name in dir: dir itself for an empty name, and for ".." in the root. */
pfs_cache_t *pfsInodeGetFileInDir(pfs_cache_t *dir, const char *name, int *error)
{
	pfs_dentry_t *entry;
	u_int offset;
	pfs_cache_t *data, *inode;
	pfs_mount_t *mount;

	if (!*name)
		return pfsCacheUsedAdd(dir);
	mount = dir->pfsMount;
	if (dir->block == (mount->root.number << mount->block_shift) && dir->sub == mount->root.sub
	    && !strcmp(name, ".."))
		return pfsCacheUsedAdd(dir);
	*error = pfsCheckAccess(dir, ACCESS_EXEC);
	if (*error >= 0) {
		data = pfsGetDentry(dir, name, &entry, &offset, DIR_FIND);
		if (data) {
			/* A released block stays valid until the next one is taken. */
			pfsCacheFree(data);
			inode = pfsInodeGetData(dir->pfsMount, entry->sub, entry->number, error);
			if (inode)
				return inode;
		} else {
			*error = -ENOENT;
		}
	}
	return NULL;
}

/* Copies the first component of path to name; returns the rest, from the next component on. */
static const char *pfsSplitPath(const char *path, char *name, int *error)
{
	int i = 0, len = 0;

	while (path[i] == '/')
		i++;
	while (i < PATH_MAX && path[i] != '/' && path[i]) {
		if (len < NAME_MAX)    /* NOTE: bug: a longer name is cut, and may be that of another file */
			name[len++] = path[i];
		i++;
	}
	if (len <= NAME_MAX)    /* redundant as written */
		name[len] = 0;
	while (path[i] == '/' && i < PATH_MAX)
		i++;
	if (i >= PATH_MAX) {
		*error = -ENAMETOOLONG;
		return NULL;
	}
	return path + i;
}

/*
 * Relative targets start in the directory containing the link.
 * pfsInodeGetFile() takes ownership of that directory reference.
 */
static inline pfs_cache_t *follow_link(pfs_mount_t *mount, pfs_cache_t *base, pfs_cache_t *link, int *error)
{
	pfs_cache_t *target;

	pfsSymbolicLinks++;
	target = pfsInodeGetFile(mount, base, LINK_PATH(link), error);
	pfsSymbolicLinks--;
	return target;
}

/*
 * The directory of the last component of path, which goes to name. Links on the way are followed. A relative
 * path starts from base, whose reference is taken over, or from the current directory if base is NULL.
 */
pfs_cache_t *pfsInodeGetParent(pfs_mount_t *mount, pfs_cache_t *base, const char *path, char *name, int *error)
{
	pfs_cache_t *next, *parent;

	if (!*path) {
		*error = -ENOENT;
		if (base)
			pfsCacheFree(base);
		return NULL;
	}
	if (*path == '/') {
		if (base)
			pfsCacheFree(base);
		base = pfsInodeGetData(mount, mount->root.sub, mount->root.number, error);
	} else if (!base) {
		base = pfsInodeGetData(mount, mount->current.sub, mount->current.number, error);
	}

	if (!base)
		return NULL;
	do {
		path = pfsSplitPath(path, name, error);
		if (!path) {
			parent = NULL;    /* NOTE: bug: the reference to base is lost, and it stays busy */
		} else if (!*path) {
			if (INODE_TYPE(base) == FIO_S_IFDIR) {
				parent = base;
			} else {
				pfsCacheFree(base);
				*error = -ENOTDIR;
				parent = NULL;
			}
		} else {
			next = pfsInodeGetFileInDir(base, name, error);
			if (next && INODE_TYPE(next) == FIO_S_IFLNK) {
				pfs_cache_t *target;

				if (pfsSymbolicLinks < MAX_LINKS)
					goto follow;
				*error = -ELOOP;
				pfsCacheFree(base);
failed_link:
				pfsCacheFree(next);
				return NULL;

follow:
				target = follow_link(mount, base, next, error);
				if (!target)
					goto failed_link;
				/* The common release below now applies to the link itself. */
				base = next;
				next = target;
			}
			pfsCacheFree(base);
			continue;
		}
		return parent;
	} while ((base = next) != NULL);
	return NULL;
}

pfs_cache_t *pfsInodeGetFile(pfs_mount_t *mount, pfs_cache_t *base, const char *path, int *error)
{
	char name[NAME_MAX + 1];
	pfs_cache_t *parent = pfsInodeGetParent(mount, base, path, name, error);
	pfs_cache_t *inode;

	if (!parent)
		return NULL;
	inode = pfsInodeGetFileInDir(parent, name, error);
	pfsCacheFree(parent);
	return inode;
}

/*
 * Reads the entry at pos, or the first one after it that is not empty, and moves pos and offset past it.
 * Returns the length of the name, 0 at the end.
 */
int pfsGetNextDentry(pfs_cache_t *dir, pfs_blockpos_t *pos, u_int *offset, char *name, pfs_blockinfo_t *run)
{
	int error;
	int len = 0;

	while (!len && *offset < dir->u.inode->size) {
		pfs_cache_t *data = pfsGetDentriesChunk(pos, &error);
		pfs_dentry_t *entry;

		if (!data)
			break;
		entry = (pfs_dentry_t *)(data->u.bytes + pos->offset % geometry.block_size);
		len = entry->len;
		memcpy(name, entry->name, len);
		name[len] = 0;
		run->sub = entry->sub;
		run->number = entry->number;
		pfsCacheFree(data);
		*offset += DIR_LENGTH(entry);
		if (pfsInodeSync(pos, DIR_LENGTH(entry), dir->u.inode->segments))
			break;
	}
	return len;
}
