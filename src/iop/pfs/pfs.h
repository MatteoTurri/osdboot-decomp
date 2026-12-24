/*
 * PFS, the file system inside an APA partition and its sub-partitions. Its units:
 *
 *   sector   512 bytes, the unit of the drive
 *   block    1 KB, the unit of the metadata and of the cache
 *   zone     2 to 128 KB, a power of two chosen by format(), the unit of allocation
 *   segment  a run of zones of one partition
 *
 * In the main partition the zones after the reserved area are the superblock, the bitmap, the log, the
 * inode of the root and its first entries. In a sub-partition the first zone is not used and the bitmap
 * follows it.
 */
#ifndef PFS_H
#define PFS_H

#include <types.h>
#include <errno.h>
#include <ioman.h>
#include <atad.h>
#include <hddio.h>

#define PFS_VERSION         0x0201

#define SECTOR_SIZE         APA_SECTOR_SIZE
#define BLOCK_SIZE          1024
#define MAX_BUFFERS         127         /* the most blocks of the cache: the log has room for as many */

/* The superblock, after the reserved area of the main partition, and its copy. */
#define PFS_SUPER_SECTOR        APA_MAIN_RESERVED
#define PFS_SUPER_BACKUP_SECTOR (PFS_SUPER_SECTOR + 1)

/* The magic numbers, as text from the high byte down: on the disk the letters are reversed. */
#define PFS_SUPER_MAGIC     0x50465300  /* "PFS" */
#define PFS_JOURNAL_MAGIC   0x5046534c  /* "PFSL" */
#define PFS_SEGD_MAGIC      0x53454744  /* "SEGD": the direct segment descriptor, the inode */
#define PFS_SEGI_MAGIC      0x53454749  /* "SEGI": an indirect one */
#define PFS_FORMAT_VERSION  3

#define PFS_INODE_MAX_BLOCKS    114     /* the segments in an inode */
#define INDIRECT_COUNT          123     /* the segments in an indirect descriptor */
#define FIRST_DATA_SEGMENT      1       /* segment 0 of a descriptor is the descriptor itself */
#define INITIAL_RUN_ZONES       2       /* an inode and the zone after it, normally for the entries of a directory */

/* The flags of pfs_cache_t: the state of the block, then what it holds. */
#define PFS_CACHE_FLAG_DIRTY        0x01
#define PFS_CACHE_FLAG_NOLOAD       0x02    /* to pfsCacheGetData(): do not read the block */
#define PFS_CACHE_FLAG_MASKSTATUS   0x0f
#define PFS_CACHE_FLAG_SEGD         0x10
#define PFS_CACHE_FLAG_SEGI         0x20
#define PFS_CACHE_FLAG_BITMAP       0x40
#define PFS_CACHE_FLAG_MASKTYPE     0xf0

/*
 * A flag of pfs_mount_t, besides the SCE_MT_* of mount(). With SCE_MT_ROBUST the changes are written at the
 * end of most calls; without it they wait for sync(), umount(), PDIOC_CLOSEALL or the reuse of a changed
 * buffer.
 */
#define PFS_MOUNT_BUSY      0x8000      /* the unit is mounted */

/* The status word of the superblock. */
#define PFS_FSCK_STAT_WRITE_ERROR   0x01    /* a block could not be read or written, or is not valid */
#define PFS_FSCK_STAT_ERRORS_FIXED  0x02    /* never set here; devctl() reads and clears it */

/* What pfsFsckStat() does with it. */
#define PFS_MODE_SET_FLAG       0
#define PFS_MODE_REMOVE_FLAG    1
#define PFS_MODE_CHECK_FLAG     2

#define MODE_PERMS          0x0fff      /* the mode without the type of the file */

/* The accesses pfsCheckAccess() is asked for. */
#define ACCESS_EXEC         1
#define ACCESS_WRITE        2
#define ACCESS_READ         4
#define ACCESS_ALL          (ACCESS_READ | ACCESS_WRITE | ACCESS_EXEC)

#define INODE_TYPE(entry)   ((entry)->u.inode->mode & FIO_S_IFMT)
/* A symbolic link keeps its target in the inode, in place of the segments after the first. */
#define LINK_PATH(entry)    ((char *)&(entry)->u.inode->data[FIRST_DATA_SEGMENT])

/* The preallocate of pfsAllocZones(). */
#define EXPAND_IF_NEEDED    0           /* only if the zones of the file are not enough */
#define EXPAND_PREALLOCATE  1

#define MAX_RUN             0xffff      /* the most zones of a segment */
#define ZONES_FOR(bytes, unit) ((((bytes) + ((unit) - 1)) & ~((unit) - 1)) / (unit))

/* Directory entries and extended attributes are aligned to four bytes. */
#define RECORD_ALIGN_MASK   3
#define RECORD_SIZE(n)      (((n) + RECORD_ALIGN_MASK) & ~RECORD_ALIGN_MASK)

#define NAME_MAX            255
#define PATH_MAX            1024
#define MAX_LINKS           4           /* the most symbolic links that lead to one another */

/* The attr of an inode, st_attr. */
#define PFS_FIO_ATTR_SUBDIR 0x0020
#define PFS_FIO_ATTR_CLOSED 0x0080      /* off while a file is open for writing */
/* New directories receive both bits. chstat() preserves them on all inodes. */
#define ATTR_PROTECTED      (PFS_FIO_ATTR_CLOSED | PFS_FIO_ATTR_SUBDIR)

/* ioctl2() */
#define PIOCALLOC           0x7001
#define PIOCFREE            0x7002
#define PIOCATTRADD         0x7003
#define PIOCATTRDEL         0x7004
#define PIOCATTRLOOKUP      0x7005
#define PIOCATTRREAD        0x7006
#define PIOCINVINODE        0x7032      /* writes the inode with a bad checksum */

/* devctl() */
#define PDIOC_ZONESZ        0x5001
#define PDIOC_ZONEFREE      0x5002
#define PDIOC_CLOSEALL      0x5003
#define PDIOC_GETFSCKSTAT   0x5004
#define PDIOC_CLRFSCKSTAT   0x5005
#define PDIOC_SETUID        0x5032      /* the owner of the files made from now on */
#define PDIOC_SETGID        0x5033
#define PDIOC_SHOWBITMAP    0x00ff

typedef unsigned long long u64;

/* A date of the real-time clock, in binary. */
typedef struct {
	u_char unused_00; /* unused, but part of the layout */
	u_char sec, min, hour, day, month;
	u_short year;
} pfs_datetime_t;

/* A segment. */
typedef struct {
	u_int number;          /* its first zone, from the start of the partition */
	u_short sub, count;    /* the partition, 0 for the main one, and the number of zones */
} pfs_blockinfo_t;

/*
 * A segment descriptor, in the first block of a zone of its own. The first one of a file is its inode,
 * the next ones, linked in a list, are indirect. Both kinds start alike.
 */
typedef struct {
	u_int checksum;                 /* pfsInodeCheckSum() */
	u_int magic;                    /* PFS_SEGI_MAGIC */
	pfs_blockinfo_t owner;          /* the inode */
	pfs_blockinfo_t next;           /* the next descriptor; in the last one 0, or old after pfsFreeZones() */
	pfs_blockinfo_t previous;
	pfs_blockinfo_t reserved_link;
	pfs_blockinfo_t data[0];        /* INDIRECT_COUNT of them, the first for the descriptor itself */
} pfs_segdesc_t;

typedef struct {
	u_int checksum;                 /* pfsInodeCheckSum() */
	u_int magic;                    /* PFS_SEGD_MAGIC */
	pfs_blockinfo_t self;
	pfs_blockinfo_t next;           /* the first indirect descriptor; without any 0, or an old one */
	pfs_blockinfo_t last;           /* the last descriptor, the inode itself without others */
	pfs_blockinfo_t reserved_link;
	pfs_blockinfo_t data[PFS_INODE_MAX_BLOCKS];     /* the first for the inode itself */
	u_short mode;                   /* FIO_S_* */
	u_short attr;                   /* PFS_FIO_ATTR_* */
	u_short uid, gid;
	pfs_datetime_t atime, ctime, mtime;
	u64 size;                       /* in bytes */
	u_int allocated_zones;          /* with those of the descriptors */
	u_int segments;                 /* in all the descriptors, with their own */
	u_int descriptors;              /* the inode and the indirect ones */
	u_int alloc_sub;                /* a directory: the round-robin cursor for the ones made in it */
	u_int reserved[4];
} pfs_inode_t;

/* The driver of the partitions under the file system. */
typedef struct {
	const char *name;
	/* Moves count sectors of partition sub; mode is ATA_DIR_*. */
	int (*transfer)(int fd, void *buf, u_int sub, u_int sector, u_int count, int mode);
	int (*sub_count)(int fd);
	u_int (*size)(int fd, u_int sub);       /* in sectors */
	int (*mark_error)(int fd);              /* marks the partition as damaged */
	int (*flush)(int fd);
} pfs_block_device_t;

/* A mounted file system. */
typedef struct {
	pfs_block_device_t *device;
	int fd;                 /* the partition, open on device */
	u_int flags;            /* SCE_MT_*, PFS_MOUNT_BUSY */
	u_int zones, free_zones;        /* in all the partitions */
	u_int sector_shift, block_shift; /* zone to sector and zone to cache block */
	u_int zone_size;        /* in bytes */
	u_int sub_count;        /* sub-partitions, besides the main one */
	pfs_blockinfo_t root;
	pfs_blockinfo_t log;
	pfs_blockinfo_t current;        /* the inode of the current directory */
	int error;              /* first error recorded by pfsCacheTransfer() */
	u_short uid, gid;       /* of the files made, PDIOC_SETUID and PDIOC_SETGID */
	u_int free_by_sub[APA_MAXSUB + 1];
} pfs_mount_t;

/* An extended attribute: the key, then the value, neither with a terminator. */
typedef struct {
	u_char key_len, value_len;      /* key_len is 0 in an empty record */
	u_short length;                 /* of the record, with the free bytes at its end */
	char data[0];
} pfs_aentry_t;

/* A link of a circular list, and the head of one. */
typedef struct list {
	struct list *next;
	struct list *prev;
} list_t;

/* A block of metadata held in memory. */
typedef struct pfs_cache {
	list_t link;            /* on the list of the free ones, while unused */
	union {
		struct {
			u_short flags;  /* PFS_CACHE_FLAG_* */
			u_short nused;  /* the users of the block; 0 while on the free list */
		} fields;
		u_int word;         /* both, as one word */
	} state;
	pfs_mount_t *pfsMount;  /* NULL for unassigned or temporary buffers */
	u_int sub, block;       /* the partition, and the block from its start */
	union {
		void *data;
		pfs_inode_t *inode;
		pfs_aentry_t *aentry;
		pfs_segdesc_t *descriptor;
		u_int *words;
		u_char *bytes;
	} u;
} pfs_cache_t;

static inline void pfsCacheMarkDirty(pfs_cache_t *entry)
{
	entry->state.fields.flags |= PFS_CACHE_FLAG_DIRTY;
}

/* A block in bytes, in sectors as a shift, and in the zones it covers as a part of the bitmap. */
typedef struct {
	u_int block_size, sector_shift, bits_per_block;
} BlockGeometry;

/* A position in a file. */
typedef struct {
	pfs_cache_t *entry;     /* the descriptor that holds the segment, with a reference */
	u_int segment;  /* index across all descriptors, including their own slots */
	u_int zone;     /* zone within the segment */
	u_int offset;   /* byte within the zone */
} pfs_blockpos_t;

/* The options -m and -o: file systems mounted and files open at once. */
typedef struct {
	u_int maxMount, maxOpen;
} pfs_config_t;

extern BlockGeometry geometry;
extern pfs_config_t pfsConfig;

pfs_block_device_t *pfsGetBlockDeviceTable(const char *path);

void list_insert(list_t *pos, list_t *item);
list_t *list_remove(list_t *item);
void list_foreach(list_t *head, void (*func)(list_t *));    /* unused */

int pfsGetTime(pfs_datetime_t *tm);
void *pfsAllocMem(int size);
void pfsFreeMem(void *ptr);    /* unused */
void pfsPrintBitmap(u_char *data);
u_int pfsGetScale(u_int size, u_int unit);

void pfsCacheFlushAllDirty(pfs_mount_t *mount);
void pfsCacheClose(pfs_mount_t *mount);
void pfsCacheMarkClean(pfs_mount_t *mount, u_int sub, u_int start, u_int end);
pfs_cache_t *pfsCacheGetData(pfs_mount_t *mount, u_int sub, u_int block, int flags, int *error);
void pfsCacheFree(pfs_cache_t *entry);
pfs_cache_t *pfsCacheUsedAdd(pfs_cache_t *entry);
pfs_cache_t *pfsCacheAllocClean(int *error);
int pfsCacheIsFull(void);
int pfsCacheInit(u_int count, int size);

u_int pfsInodeCheckSum(const u_int *words);
void pfsInodeFill(pfs_cache_t *entry, pfs_blockinfo_t *run, int mode, int uid, int gid);
pfs_cache_t *pfsInodeGetData(pfs_mount_t *mount, u_int sub, u_int number, int *error);
void pfsInodeSetTime(pfs_cache_t *entry);
int pfsInodeSync(pfs_blockpos_t *pos, u64 distance, u_int segments);
pfs_cache_t *pfsGetDentriesChunk(pfs_blockpos_t *pos, int *error);
pfs_cache_t *pfsGetDentriesAtPos(pfs_cache_t *entry, u64 distance, u_int *offset, int *error);
int pfsAllocZones(pfs_cache_t *entry, u_int size, int preallocate);
u_int pfsFixIndex(u_int segment);
int pfsBlockSeekNextSegment(pfs_cache_t *entry, pfs_blockpos_t *pos);
int pfsBlockInitPos(pfs_cache_t *entry, pfs_blockpos_t *pos, u64 distance);
pfs_cache_t *pfsInodeCreate(pfs_cache_t *dir, u_short mode, u_short uid, u_short gid, int *error);
u_int pfsBlockExpandSegment(pfs_cache_t *entry, pfs_blockpos_t *pos, u_int count);
int pfsBlockAllocNewSegment(pfs_cache_t *entry, pfs_blockpos_t *pos, u_int count);
void pfsFreeZones(pfs_cache_t *entry);
void pfsBitmapFreeInodeBlocks(pfs_cache_t *entry);
pfs_blockinfo_t *pfsBlockGetCurrent(pfs_blockpos_t *pos);
u_int pfsBlockSyncPos(pfs_blockpos_t *pos, u64 distance);

int pfsJournalReset(pfs_mount_t *mount);
void pfsJournalWrite(pfs_mount_t *mount, pfs_cache_t *entries, u_int count);
int pfsJournalRestore(pfs_mount_t *mount);
int pfsJournalResetThis(pfs_block_device_t *device, int fd, u_int sector);

int pfsFsckStat(pfs_mount_t *mount, void *data, u_int mask, int operation);
int pfsFormat(pfs_block_device_t *device, int fd, u_int zone_size, u_int fill);
int pfsMountDevice(pfs_block_device_t *device, int fd, u_int unit, u_int flags);
void pfsClearMount(pfs_mount_t *mount);
pfs_mount_t *pfsGetMountedUnit(u_int unit);
int pfsAllocMountBuffer(u_int count);

u_int pfsBitmapCalcFreeZones(pfs_mount_t *mount, u_int sub);
u_int pfsGetBitmapSizeBlocks(u_int shift, u_int sectors);
int pfsFormatSub(pfs_block_device_t *device, int fd, u_int sub, int reserved, u_int shift, u_int fill);
int pfsBitmapSearchFreeZone(pfs_mount_t *mount, pfs_blockinfo_t *run, u_int preferred);
u_int pfsBitmapAllocateAdditionalZones(pfs_mount_t *mount, pfs_blockinfo_t *run, u_int count);
void pfsBitmapFreeBlockSegment(pfs_mount_t *mount, pfs_blockinfo_t *run);
void zshow(pfs_mount_t *mount);

void pfsFillSelfAndParentDentries(pfs_cache_t *entry, pfs_blockinfo_t *self, pfs_blockinfo_t *parent);
void pfsInodeSetTimeParent(pfs_cache_t *dir, pfs_cache_t *data);
pfs_cache_t *pfsSetDentryParent(pfs_cache_t *dir, pfs_blockinfo_t *parent, int *error);
pfs_cache_t *pfsDirAddEntry(pfs_cache_t *dir, const char *name, pfs_blockinfo_t *run, u_short mode, int *error);
pfs_cache_t *pfsDirRemoveEntry(pfs_cache_t *dir, const char *name);
int pfsCheckDirForFiles(pfs_cache_t *dir);
pfs_cache_t *pfsInodeGetFileInDir(pfs_cache_t *dir, const char *name, int *error);
pfs_cache_t *pfsInodeGetParent(pfs_mount_t *mount, pfs_cache_t *base, const char *path, char *name, int *error);
pfs_cache_t *pfsInodeGetFile(pfs_mount_t *mount, pfs_cache_t *base, const char *path, int *error);
int pfsGetNextDentry(pfs_cache_t *dir, pfs_blockpos_t *pos, u_int *offset, char *name, pfs_blockinfo_t *run);

int ioctl2Attr(pfs_cache_t *inode, int command, void *arg, void *out, u_int *offset);

int pfsCheckAccess(pfs_cache_t *entry, int requested);

#endif
