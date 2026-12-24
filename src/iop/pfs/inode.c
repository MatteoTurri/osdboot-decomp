/*
 * The inodes, and the zones of the files. The segments of a file are numbered through all its descriptors.
 * The first segment of each descriptor is the zone of the descriptor itself, and holds no data.
 */
#include <stdio.h>
#include <sysclib.h>
#include "pfs.h"

/* The first word is the checksum itself, for both direct and indirect descriptors. */
u_int pfsInodeCheckSum(const u_int *words)
{
	u_int sum = 0, i;

	for (i = 1; i < BLOCK_SIZE / sizeof(*words); i++)
		sum += words[i];
	return sum;
}

/* The inode in the zone number of partition sub. */
pfs_cache_t *pfsInodeGetData(pfs_mount_t *mount, u_int sub, u_int number, int *error)
{
	return pfsCacheGetData(mount, sub, number << mount->block_shift, PFS_CACHE_FLAG_SEGD, error);
}

void pfsInodeSetTime(pfs_cache_t *entry)
{
	pfsGetTime(&entry->u.inode->mtime);
	entry->u.inode->atime = entry->u.inode->mtime;
	pfsCacheMarkDirty(entry);
}

/* Releases a descriptor and returns the next one of the file. */
static pfs_cache_t *SdGetNext(pfs_cache_t *entry, int *error)
{
	pfsCacheFree(entry);
	if (!entry->u.descriptor->next.number) {
		printf("pfs: error: %s(), there is no next segment descriptor\n", __FUNCTION__);
		*error = -EINVAL;
		return NULL;
	}
	return pfsCacheGetData(entry->pfsMount, entry->u.descriptor->next.sub,
	    entry->u.descriptor->next.number << entry->pfsMount->block_shift, PFS_CACHE_FLAG_SEGI, error);
}

/* The index in its descriptor of a segment of the file; 0 is the descriptor itself. */
u_int pfsFixIndex(u_int segment)
{
	if (segment < PFS_INODE_MAX_BLOCKS)
		return segment;
	return (segment - PFS_INODE_MAX_BLOCKS) % INDIRECT_COUNT;
}

/* Moves pos, at the end of a segment, to the start of the next one with data. */
int pfsBlockSeekNextSegment(pfs_cache_t *entry, pfs_blockpos_t *pos)
{
	int error = 0;

	if (pos->offset)
		return printf("pfs: panic: this is a bug.\n");
	if (!pfsFixIndex(pos->segment + 1)) {
		pfs_cache_t *next = pfsCacheUsedAdd(pos->entry);
		next = SdGetNext(next, &error);

		if (!next)
			return error;
		pfsCacheFree(pos->entry);
		pos->entry = next;
		pos->segment++;
		if (pos->segment == entry->u.inode->segments - 1)
			return -EINVAL;
	}
	pos->zone = 0;
	pos->segment++;
	return error;
}

/* Adds distance to the offset of pos, and returns the whole zones that are left to move. */
u_int pfsBlockSyncPos(pfs_blockpos_t *pos, u64 distance)
{
	pfs_mount_t *mount = pos->entry->pfsMount;
	u_int zones = distance / mount->zone_size;

	pos->offset += distance % mount->zone_size;
	if (pos->offset >= mount->zone_size) {
		pos->offset -= mount->zone_size;
		zones++;
	}
	return zones;
}

/* Moves pos on by distance bytes, in a file of that many segments. */
int pfsInodeSync(pfs_blockpos_t *pos, u64 distance, u_int segments)
{
	int error = 0;
	u_int remaining = pfsBlockSyncPos(pos, distance);

	while (remaining) {
		u_int index = pfsFixIndex(pos->segment);
		pfs_blockinfo_t *run = &pos->entry->u.descriptor->data[index];

		if (remaining + pos->zone < run->count) {
			pos->zone += remaining;
			break;
		}
		remaining -= run->count - pos->zone;
		if (pos->segment + 1 == segments) {
			pos->zone = run->count;
			if (remaining || pos->offset) {
				printf("pfs: panic: fp exceeds file.\n");
				return -EINVAL;
			}
		} else {
			pos->zone = 0;
			pos->segment++;
		}
		if (!pfsFixIndex(pos->segment)) {
			pos->entry = SdGetNext(pos->entry, &error);
			if (!pos->entry)
				break;
			remaining++; /* the zone of the descriptor is passed too */
		}
	}
	return error;
}

/*
 * Sets pos at distance bytes from the start of a file, with a new reference to its descriptor. In an empty
 * file it is at the end of the zone of the inode, so that the first write goes on to the next segment, made if
 * there is none.
 */
int pfsBlockInitPos(pfs_cache_t *entry, pfs_blockpos_t *pos, u64 distance)
{
	pos->entry = pfsCacheUsedAdd(entry);
	pos->offset = 0;
	if (entry->u.inode->size) {
		pos->segment = FIRST_DATA_SEGMENT;
		pos->zone = 0;
	} else {
		pos->segment = 0;
		pos->zone = 1;
	}
	return pfsInodeSync(pos, distance, entry->u.inode->segments);
}

/* The block of a directory at pos. */
pfs_cache_t *pfsGetDentriesChunk(pfs_blockpos_t *pos, int *error)
{
	pfs_mount_t *mount = pos->entry->pfsMount;
	pfs_blockinfo_t *run = &pos->entry->u.descriptor->data[pfsFixIndex(pos->segment)];

	return pfsCacheGetData(mount, run->sub,
	    ((run->number + pos->zone) << mount->block_shift) + pos->offset / geometry.block_size, 0, error);
}

pfs_cache_t *pfsGetDentriesAtPos(pfs_cache_t *entry, u64 distance, u_int *offset, int *error)
{
	pfs_blockpos_t pos;
	pfs_cache_t *data;

	*error = pfsBlockInitPos(entry, &pos, distance);
	if (*error)
		return NULL;
	*offset = pos.offset % geometry.block_size;
	data = pfsGetDentriesChunk(&pos, error);
	pfsCacheFree(pos.entry);
	return data;
}

void pfsInodeFill(pfs_cache_t *entry, pfs_blockinfo_t *run, int mode, int uid, int gid)
{
	memset(entry->u.data, 0, geometry.block_size);
	entry->u.inode->magic = PFS_SEGD_MAGIC;
	entry->u.inode->self = *run;
	entry->u.inode->last = *run;
	entry->u.inode->mode = mode;
	entry->u.inode->uid = uid;
	entry->u.inode->gid = gid;
	if ((mode & FIO_S_IFMT) == FIO_S_IFDIR) {
		entry->u.inode->attr = ATTR_PROTECTED;
		entry->u.inode->size = SECTOR_SIZE;
		entry->u.inode->allocated_zones = INITIAL_RUN_ZONES;
		entry->u.inode->segments = 2;
	} else {
		entry->u.inode->size = 0;
		entry->u.inode->allocated_zones = 1;
		entry->u.inode->segments = 1;
	}
	pfsGetTime(&entry->u.inode->ctime);
	entry->u.inode->atime = entry->u.inode->mtime = entry->u.inode->ctime;
	entry->u.inode->descriptors = 1;
	entry->u.inode->data[0] = *run;
	entry->u.inode->alloc_sub = run->sub;
	pfsCacheMarkDirty(entry);
}

#define FREE_PERCENT(free, total) ((u_int)((u64)(free) * 100 / (total)))
#define FREE_MARGIN 10 /* in percent */

static u_int pfsGetMaxIndex(pfs_mount_t *mount)
{
	u_int best = 0, sub = 0, selected = 0;

	for (; sub < mount->sub_count + 1; sub++) {
		u_int zones = mount->device->size(mount->fd, sub) >> mount->sector_shift;
		u_int percent = FREE_PERCENT(mount->free_by_sub[sub], zones);

		if (percent > best) {
			best = percent;
			selected = sub;
		}
	}
	return selected;
}

/*
 * Makes an inode, that of a file near its directory. The directories go to each partition in turn, but one
 * with much less free space than the average leaves the place to the one with the most.
 */
pfs_cache_t *pfsInodeCreate(pfs_cache_t *dir, u_short mode, u_short uid, u_short gid, int *error)
{
	pfs_blockinfo_t run;
	pfs_mount_t *mount = dir->pfsMount;
	pfs_cache_t *entry;

	if ((mode & FIO_S_IFMT) == FIO_S_IFDIR) {
		u_int average, local, zones;

		dir->u.inode->alloc_sub =
		    dir->u.inode->alloc_sub + 1 > mount->sub_count ? 0 : dir->u.inode->alloc_sub + 1;
		run.sub = dir->u.inode->alloc_sub;
		run.number = 0;
		average = FREE_PERCENT(mount->free_zones, mount->zones);
		zones = mount->device->size(mount->fd, run.sub) >> mount->sector_shift;
		local = FREE_PERCENT(mount->free_by_sub[run.sub], zones);
		if (local < average && average - local > FREE_MARGIN)
			run.sub = pfsGetMaxIndex(mount);
	} else {
		run = dir->u.inode->self;
	}
	run.count = 1;
	*error = pfsBitmapSearchFreeZone(mount, &run, INITIAL_RUN_ZONES);
	if (*error < 0)
		return NULL;
	entry = pfsCacheGetData(mount, run.sub, run.number << mount->block_shift,
	    PFS_CACHE_FLAG_SEGD | PFS_CACHE_FLAG_NOLOAD,
	    error);    /* NOTE: bug: without a free buffer the zone stays allocated */
	if (entry) {
		pfsInodeFill(entry, &run, mode, uid, gid);
		if ((mode & FIO_S_IFMT) == FIO_S_IFDIR) {
			pfs_blockinfo_t allocated = run;

			*error = pfsBitmapSearchFreeZone(mount, &run, 0);
			if (*error < 0) {
				pfsCacheFree(entry);
				/* NOTE: bug: the inode stays dirty, and may be written over new data of the zone. */
				pfsBitmapFreeBlockSegment(mount, &allocated);
				return NULL;
			}
			entry->u.inode->data[FIRST_DATA_SEGMENT] = run;
		}
	}
	return entry;
}

/* Extends the segment of pos by up to count zones, as far as those after it are free; returns how many. */
u_int pfsBlockExpandSegment(pfs_cache_t *entry, pfs_blockpos_t *pos, u_int count)
{
	pfs_blockinfo_t *run;
	u_int added;

	if (!pfsFixIndex(pos->segment))
		return 0;
	run = &pos->entry->u.descriptor->data[pfsFixIndex(pos->segment)];
	added = pfsBitmapAllocateAdditionalZones(entry->pfsMount, run, count);
	if (added) {
		run->count += added;
		entry->u.inode->allocated_zones += added;
		pfsCacheMarkDirty(pos->entry);
		pfsCacheMarkDirty(entry);
	}
	return added;
}

/*
 * Adds a segment of up to count zones after the last one, where pos is, and moves pos to it. A new descriptor
 * is made if there is no room in the last one. Returns the zones added.
 */
int pfsBlockAllocNewSegment(pfs_cache_t *entry, pfs_blockpos_t *pos, u_int count)
{
	pfs_blockinfo_t run, *last;
	int error = 0;
	pfs_mount_t *mount = entry->pfsMount;
	u_int requested = count;

	if (pfsCacheIsFull())
		return -ENOMEM;
	if (!pfsFixIndex(entry->u.inode->segments)) {
		pfs_cache_t *next;

		last = &pos->entry->u.descriptor->data[pfsFixIndex(pos->segment)];
		run.sub = last->sub;
		run.number = last->number + last->count;
		run.count = 1;
		error = pfsBitmapSearchFreeZone(mount, &run, entry->u.inode->allocated_zones);
		if (error < 0)
			return error;
		next = pfsCacheGetData(mount, run.sub, run.number << mount->block_shift,
		    PFS_CACHE_FLAG_SEGI | PFS_CACHE_FLAG_NOLOAD, &error);
		memset(next->u.data, 0, BLOCK_SIZE);
		next->u.descriptor->magic = PFS_SEGI_MAGIC;
		next->u.descriptor->owner = entry->u.inode->self;
		next->u.descriptor->previous = pos->entry->u.descriptor->data[0];
		next->u.descriptor->data[0] = run;
		pfsCacheMarkDirty(next);
		entry->u.inode->allocated_zones += run.count;
		entry->u.inode->segments++;
		entry->u.inode->last = run;
		entry->u.inode->descriptors++;
		pfsCacheMarkDirty(entry);
		pos->segment++;
		pos->zone = 0;
		pos->entry->u.descriptor->next = run;
		pfsCacheMarkDirty(pos->entry);
		pfsCacheFree(pos->entry);
		pos->entry = next;
	}
	last = &pos->entry->u.descriptor->data[pfsFixIndex(pos->segment)];
	run.sub = last->sub;
	run.number = last->number + last->count;
	run.count = count;
	error = pfsBitmapSearchFreeZone(mount, &run, entry->u.inode->allocated_zones);
	if (error < 0)
		return error; /* NOTE: bug: pos may be on a new descriptor, which the next write overwrites */
	entry->u.inode->allocated_zones += run.count;
	entry->u.inode->segments++;
	pfsCacheMarkDirty(entry);
	pos->zone = 0;
	pos->segment++;
	pos->entry->u.descriptor->data[pfsFixIndex(entry->u.inode->segments - 1)] = run;
	pfsCacheMarkDirty(pos->entry);
	count -= run.count;
	if (count)
		count -= pfsBlockExpandSegment(entry, pos, count);
	return requested - count;
}

static pfs_cache_t *pfsBlockGetLastSegmentDescriptorInode(pfs_cache_t *entry, int *error)
{
	pfs_inode_t *inode = entry->u.inode;
	int direct = inode->last.sub == inode->self.sub && inode->last.number == inode->self.number;

	return pfsCacheGetData(entry->pfsMount, inode->last.sub, inode->last.number << entry->pfsMount->block_shift,
	    direct ? PFS_CACHE_FLAG_SEGD : PFS_CACHE_FLAG_SEGI, error);
}

/* Allocates zones for size more bytes at the end of a file. */
int pfsAllocZones(pfs_cache_t *entry, u_int size, int preallocate)
{
	pfs_blockpos_t pos;
	int error = 0;
	u_int unit = entry->pfsMount->zone_size;
	u_int count = ZONES_FOR(size, unit);

	if (!preallocate
	    && entry->u.inode->size + size
	        <= (u64)(entry->u.inode->allocated_zones - entry->u.inode->descriptors) * unit)
		return 0;
	pos.entry = pfsBlockGetLastSegmentDescriptorInode(entry, &error);
	if (pos.entry) {
		pos.segment = entry->u.inode->segments - 1;
		pos.offset = 0;
		pos.zone = 0;
		count -= pfsBlockExpandSegment(entry, &pos, count);
		while (count) {
			error = pfsBlockAllocNewSegment(entry, &pos, count);
			if (error < 0)
				break;
			count -= error;
			error = 0;
		}
		pfsCacheFree(pos.entry);
	}
	return error;
}

static inline void free_zone_run(pfs_mount_t *mount, pfs_blockinfo_t *run)
{
	pfsBitmapFreeBlockSegment(mount, run);
	pfsCacheMarkClean(mount, run->sub, run->number << mount->block_shift,
	    (run->number + run->count) << mount->block_shift);
}

/* Frees the zones after the end of a file. */
void pfsFreeZones(pfs_cache_t *entry)
{
	pfs_blockinfo_t tail;
	int error;
	pfs_mount_t *mount = entry->pfsMount;
	pfs_inode_t *inode = entry->u.inode;
	u_int descriptors = 1;
	u_int segments = inode->segments;
	u_int needed = inode->size / mount->zone_size + (inode->size % mount->zone_size != 0);
	u_int remaining = needed, i;
	pfs_cache_t *current;
	pfs_blockinfo_t *run;

	if (inode->allocated_zones == needed + inode->descriptors)
		return;
	tail.number = 0;
	current = pfsCacheUsedAdd(entry);
	for (i = FIRST_DATA_SEGMENT; i < segments && remaining; i++) {
		if (!pfsFixIndex(i)) {
			current = SdGetNext(current, &error);
			if (!current)
				return;
			descriptors++;
			continue;
		}
		run = &current->u.descriptor->data[pfsFixIndex(i)];
		if (remaining < run->count) {
			/* NOTE: bug: keeps as many zones as it should free: data can be lost. */
			run->count -= remaining;
			tail.sub = run->sub;
			tail.number = run->number + run->count;
			tail.count = remaining;
			pfsCacheMarkDirty(current);
			remaining = 0;
		} else {
			remaining -= run->count;
		}
	}
	entry->u.inode->segments = i;
	entry->u.inode->allocated_zones = needed + descriptors;
	entry->u.inode->descriptors = descriptors;
	entry->u.inode->last = current->u.descriptor->data[0];
	pfsCacheMarkDirty(entry);
	if (tail.number)
		pfsBitmapFreeBlockSegment(mount, &tail);
	for (; i < segments; i++) {
		if (!pfsFixIndex(i)) {
			current = SdGetNext(current, &error);
			if (!current)
				return;
		}
		run = &current->u.descriptor->data[pfsFixIndex(i)];
		free_zone_run(mount, run);
	}
	pfsCacheFree(current);
}

void pfsBitmapFreeInodeBlocks(pfs_cache_t *entry)
{
	int error;
	pfs_cache_t *current = pfsCacheUsedAdd(entry);
	pfs_mount_t *mount = current->pfsMount;
	u_int i;

	for (i = 0; i < entry->u.inode->segments; i++) {
		u_int index = pfsFixIndex(i);
		pfs_blockinfo_t *run;

		if (i && !index) {
			current = SdGetNext(current, &error);
			if (!current)
				return;
		}
		run = &current->u.descriptor->data[index];
		free_zone_run(mount, run);
	}
	pfsCacheFree(current);
}

pfs_blockinfo_t *pfsBlockGetCurrent(pfs_blockpos_t *pos)
{
	return &pos->entry->u.descriptor->data[pfsFixIndex(pos->segment)];
}
