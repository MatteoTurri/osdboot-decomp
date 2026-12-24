/*
 * What the parts of the HDD driver share: the APA partition table, its cache and the open files.
 *
 * The disk is divided into partitions, one after the other. The size of each is a power of two, from 128 MB
 * up, and its start a multiple of its size. A partition begins with its header, two sectors, and the headers
 * form a list in the order of the disk. The first one, at sector 0, is "__mbr" and holds the MBR too. A main
 * partition can grow with up to 64 sub-partitions, which are partitions of the list as well.
 */

#ifndef HDD_H
#define HDD_H

#include <types.h>
#include <ioman.h>
#include <errno.h>
#include <atad.h>
#include <hddio.h>

typedef unsigned long long u64;

#define HDD_VERSION         0x0201

#define HDD_MAX_DEVICES     2

#define APA_MAGIC           0x00415041  /* "APA" */
#define APA_MBR_VERSION     2
#define APA_MBR_MAGIC       "Sony Computer Entertainment Inc."

#define APA_IDMAX           32          /* an id that fills them has no terminator */
#define APA_PASSMAX         8
#define APA_NAMEMAX         128

#define APA_HEADER_NSECTOR  2           /* the sectors of a header */

#define APA_EMPTY_ID        "__empty"   /* the id of a free partition */
#define APA_MBR_ID          "__mbr"
#define APA_MBR_PASSWORD    "sce_mbr"
#define APA_TMP_ID          "_tmp"      /* the partition devctl() swaps names with */

#define APA_SECTOR_MBR      0           /* the header of the first partition */

/* The reserved sectors of "__mbr". The first word of the two error sectors is a sector number, or 0. */
#define APA_SECTOR_SECTOR_ERROR 6       /* the last header that could not be read */
#define APA_SECTOR_PART_ERROR   7       /* the start of the partition marked as damaged */
#define APA_SECTOR_JOURNAL      8       /* the list of the journal */
#define APA_SECTOR_JOURNAL_DATA 10      /* the headers of the journal, APA_HEADER_NSECTOR each */

#define APA_MIN_PARTSIZE    0x40000     /* 128 MB, in sectors */

/* The fstype of a partition. */
#define APA_TYPE_FREE       0x0000      /* free space, "__empty" */
#define APA_TYPE_MBR        0x0001
#define APA_TYPE_EXT2SWAP   0x0082
#define APA_TYPE_EXT2       0x0083
#define APA_TYPE_PFS        0x0100
#define APA_TYPE_CFS        0x0101

/* The flag of a partition. */
#define APA_FLAG_SUB        0x0001      /* a sub-partition */

/* A date of the real-time clock, in binary. */
typedef struct {
	u_char unused_00; /* unused, but part of the layout */
	u_char sec;
	u_char min;
	u_char hour;
	u_char day;
	u_char month;
	u_short year;
} apa_time_t;

/* The place and the size of a partition, in sectors. */
typedef struct {
	u_int start;
	u_int nsector;
} apa_sub_t;

/* The header of a partition. */
typedef struct {
	u_int sum;                      /* apaCheckSum() of the rest */
	u_int magic;                    /* APA_MAGIC */
	u_int next;                     /* the start of the next partition; 0 for the last */
	u_int prev;                     /* the start of the previous partition; for the first, the last */
	char id[APA_IDMAX];
	/* The first 8 bytes of the id encrypted with each password: rpwd for reading, fpwd for all access. */
	char rpwd[APA_PASSMAX];
	char fpwd[APA_PASSMAX];
	u_int start;                    /* the sector of this header */
	u_int nsector;                  /* the size of the partition, in sectors */
	u_short fstype;                 /* APA_TYPE_* */
	u_short flag;                   /* APA_FLAG_* */
	u_int nsub;                     /* a main partition: the number of its sub-partitions */
	apa_time_t date;
	u_int main;                     /* a sub-partition: the start of its main partition */
	u_int number;                   /* a sub-partition: its number, from 1 */
	u_int modver;                   /* the version of the driver that wrote the header */
	u_int rsvd[7];
	char name[APA_NAMEMAX];
	struct {
		char magic[32];             /* APA_MBR_MAGIC */
		u_int version;              /* APA_MBR_VERSION */
		u_int nsector;              /* always 0 */
		apa_time_t date;            /* of the format */
		u_int osd_start;            /* the sectors of the OSD: the first one */
		u_int osd_count;            /* and how many */
		char rsvd[200];
	} mbr;                          /* in the header of the first partition only */
	apa_sub_t subs[APA_MAXSUB];     /* in the header of a main partition */
} apa_header_t;

/* What the name of a partition gives when it is opened, made or removed. */
typedef struct {
	char id[APA_IDMAX];
	u_char fpwd[APA_PASSMAX];       /* encrypted as in the header */
	u_char rpwd[APA_PASSMAX];
	u_int size;                     /* in sectors */
	u_short type;                   /* APA_TYPE_* */
	u_short flags;                  /* APA_FLAG_* */
	u_int main;                     /* as in the header, for a sub-partition */
	u_int number;
	char unused_40[0x78];           /* unused, but part of the layout */
} apa_params_t;

/* The status of a drive, counting down as start() finds, unlocks and checks the drive. */
#define HDD_STAT_READY          0
#define HDD_STAT_UNFORMATTED    1
#define HDD_STAT_LOCKED         2
#define HDD_STAT_NODRIVE        3

/* The state of a drive. */
typedef struct {
	u_int totalLBA;                 /* its sectors */
	u_int partitionMaxSize;         /* in sectors */
	int format;                     /* the version of the MBR */
	int status;                     /* HDD_STAT_* */
} hdd_device_t;

/* An open partition, or the list of partitions dopen() opened. */
typedef struct {
	iop_file_t *f;                  /* NULL when free */
	u_int post;                     /* the position in what read() and write() reach, in sectors */
	u_short nsub;
	u_short type;                   /* APA_TYPE_* */
	char id[APA_IDMAX];
	/*
	 * The main partition, then its sub-partitions. For dopen(), parts[0].start is the header dread()
	 * returns next.
	 */
	apa_sub_t parts[APA_MAXSUB + 1];
} hdd_file_slot_t;

/* A link of a circular list, and the head of one. */
typedef struct list {
	struct list *next;
	struct list *prev;
} list_t;

/* A header held in memory. */
typedef struct apa_cache {
	list_t link;                    /* on the list of the free ones, while unused */
	u_short flags;                  /* CACHE_FLAG_* */
	u_short nused;                  /* the users of the header; 0 while on the free list */
	int device;                     /* -1 when the buffer holds no header */
	u_int sector;
	apa_header_t *header;
} apa_cache_t;

#define CACHE_FLAG_DIRTY    0x0001

/* Moves nsectors sectors of a drive from lba; 0 or -EIO. */
static inline int apaAtaIO(int device, void *buf, u_int lba, u_int nsectors, int dir)
{
	return sceAtaDmaTransfer(device, buf, lba, nsectors, dir) ? -EIO : 0;
}

/* Sets the partition after the one of clink to the one at sector. */
static inline void apaSetNext(apa_cache_t *clink, u_int sector)
{
	clink->header->next = sector;
	clink->flags |= CACHE_FLAG_DIRTY;
}

/* Sets the partition before the one of clink to the one at sector. */
static inline void apaSetPrev(apa_cache_t *clink, u_int sector)
{
	clink->header->prev = sector;
	clink->flags |= CACHE_FLAG_DIRTY;
}

/*
 * The dir of apaCacheTransfer(), and the mode of apaCacheGetHeader(): APA_IO_WRITE takes a header about to
 * be written in full, without reading it.
 */
#define APA_IO_READ         0
#define APA_IO_WRITE        1

/* hdd.c */
extern hdd_device_t hddDevices[HDD_MAX_DEVICES];

/* list.c */
void list_insert(list_t *pos, list_t *item);
list_t *list_remove(list_t *item);
void list_foreach(list_t *head, void (*func)(list_t *));    /* unused */

/* cache.c */
int apaCacheTransfer(apa_cache_t *clink, int dir);
void apaCacheFlushDirty(apa_cache_t *clink);
void apaCacheFlushAllDirty(int device);
apa_cache_t *apaCacheGetHeader(int device, u_int sector, int mode, int *err);
void apaCacheFree(apa_cache_t *clink);
apa_cache_t *apaCacheAlloc(void);
int apaCacheInit(u_int size);

/* des.c */
void apaDesEncrypt(u64 data, void *out, u64 key);

/* journal.c */
int apaJournalFlush(int device);
int apaJournalReset(int device);
int apaJournalWrite(apa_cache_t *clink);
int apaJournalRestore(int device);

/* free.c */
apa_cache_t *apaRemovePartition(int device, u_int start, u_int next, u_int prev, u_int length);
void apaMakeEmpty(apa_cache_t *clink);
int apaDelete(apa_cache_t *clink);

/* misc.c */
int apaGetTime(apa_time_t *tm);
int apaGetIlinkID(char *idbuf);
int apaUnlock(int device);
void *apaAllocMem(int size);
u_int apaCheckSum(apa_header_t *header);
int apaReadHeader(int device, apa_header_t *header, u_int lba);
int apaWriteHeader(int device, apa_header_t *header, u_int lba);
int apaGetFormat(int device, int *format);
void apaSetSectorValue(int device, void *buf, u_int lba, u_int sector);
u_int apaGetPartitionMax(u_int totalLBA);

/* apa.c */
apa_cache_t *apaGetNextHeader(apa_cache_t *clink, int *err);
int apaGetFreeSectors(int device, u_int *free, hdd_device_t *deviceinfo);

#endif /* HDD_H */
