/*
 * HDD: the device "hdd" of ioman, the partitions of the APA partition table of the hard disks. A partition is
 * opened by name: "hdd0:<id>,<fpwd>,<rpwd>,<size>,<fstype>". Only creation needs the size and type. read()
 * and write() cover the main partition from 4 KB to 4 MB. ioctl2() reaches the rest of it, where the file
 * system is, and the sub-partitions.
 */

#include <kernel.h>
#include <stdio.h>
#include <sysclib.h>
#include <thsemap.h>
#include <dev9.h>
#include "hdd.h"

static char __ps2_libinfo__[16] = "PsIIhdd     2349";     /* unused, but part of the layout */

ModuleInfo Module = { "hdd", HDD_VERSION };

/* The sectors read() and write() reach: the reserved area of a main partition after its first 4 KB. */
#define HDD_DATA_START      8           /* 4 KB, from the start of the partition */
#define HDD_DATA_END        (APA_MAIN_RESERVED - HDD_DATA_START)    /* from HDD_DATA_START */

/* devctl() */
#define HDIOC_MAXSECTOR     0x4801  /* the largest size of a partition */
#define HDIOC_TOTALSECTOR   0x4802
#define HDIOC_IDLE          0x4803  /* the standby timer of the drive */
#define HDIOC_FLUSH         0x4804
#define HDIOC_SWAPTMP       0x4805  /* gives the partition "_tmp" the name of another one */
#define HDIOC_DEV9OFF       0x4806  /* saves the SMART data and turns the drive off */
#define HDIOC_STATUS        0x4807
#define HDIOC_FORMATVER     0x4808
#define HDIOC_SMARTSTAT     0x4809
#define HDIOC_FREESECTOR    0x480A  /* the space for new partitions */
#define HDIOC_GETTIME       0x6832
#define HDIOC_SETOSDMBR     0x6833  /* where the OSD is, in the MBR */
#define HDIOC_GETSECTORERROR 0x6834 /* whether a sector error is recorded */
#define HDIOC_GETERRORPARTNAME 0x6835 /* the id of the partition marked damaged, if any */
#define HDIOC_READSECTOR    0x6836
#define HDIOC_WRITESECTOR   0x6837
#define HDIOC_SCEIDENTIFY   0x6838
#define HDIOC_INSTSEC       0x6839  /* the same as HDIOC_FREESECTOR */

/* The argument of HDIOC_SETOSDMBR and of format(), in sectors. */
typedef struct {
	u_int start;
	u_int size;
} hdd_osd_mbr_t;

/* The argument of HDIOC_READSECTOR and HDIOC_WRITESECTOR, followed by the data to write. */
typedef struct {
	u_int lba;
	u_int size;                     /* in sectors */
} hdd_ata_xfer_t;

hdd_device_t hddDevices[HDD_MAX_DEVICES] = {
	{ 0, 0, 0, HDD_STAT_NODRIVE },
	{ 0, 0, 0, HDD_STAT_NODRIVE },
};

#define HDD_MAX_OPEN        32      /* the most -o allows */
#define HDD_CACHE_MIN       3       /* headers in the cache, at least */

/* The emptyBlocks of a search for free space: the start of a free partition of 1 << i sectors, or 0. */
#define EMPTY_BLOCK_SIZES   32

/* The parts[0].start of a list opened with dopen(), after its last partition. */
#define DREAD_END           ((u_int)-1)

static int maxOpen = 1;                 /* partitions open at once */
static hdd_file_slot_t *fileSlots;
static int fioSema;
static char *progname;

/* Encrypts the start of the id of a partition into password, with the 8 bytes of pwd as the key. */
static void apaEncryptPassword(const char *id, char *password, const char *pwd)
{
	apaDesEncrypt(*(u64 *)id, password, *(u64 *)pwd);
}

/* Sets both passwords of the partition in a header to pwd. */
static inline void apaSetPasswords(apa_cache_t *clink, const char *pwd)
{
	apaEncryptPassword(clink->header->id, clink->header->fpwd, pwd);
	apaEncryptPassword(clink->header->id, clink->header->rpwd, pwd);
}

/* Compares a password with the one of a partition: 0 if it is right. This version of the driver takes any. */
static int apaPassCmp(const char *password1, const char *password2)
{
	return 0;
}

static int apaCheckPartitionMax(int device, u_int size)
{
	if (hddDevices[device].partitionMaxSize < size) {
		return -EINVAL;
	}
	return 0;
}

/* The size, in sectors, of a size given in the name of a partition. */
static int fioPartitionSizeLookUp(char *str)
{
	char *sizes[] = { "128M", "256M", "512M", "1G", "2G", "4G", "8G", "16G", "32G" };
	int i;

	for (i = 0; i < (int)(sizeof(sizes) / sizeof(sizes[0])); i++) {
		if (strcmp(sizes[i], str) == 0) {
			return APA_MIN_PARTSIZE << i;
		}
	}
	printf("hdd: error: Invalid partition size, %s.\n", str);
	return -EINVAL;
}

/* Copies the next field of the name of a partition into outBuf, and moves arg to the one after it. */
static int fioInputBreaker(const char **arg, char *outBuf, u_int maxout)
{
	u_int len;
	char *p;

	if ((p = strchr(*arg, ',')) == NULL) {
		len = strlen(*arg);
		if (maxout < len) {
			return -EINVAL;
		}
		memcpy(outBuf, *arg, len);
		*arg += len;
	} else {
		len = p - *arg;
		if (maxout < len) {
			return -EINVAL;
		}
		memcpy(outBuf, *arg, len);
		*arg = p + 1;
		while (**arg == ' ') {
			(*arg)++;
		}
	}
	return 0;
}

/* The fstype of a name given in the name of a partition. */
static inline int fioPartitionTypeLookUp(char *str)
{
	struct {
		char *desc;
		u_short type;
	} types[] = {
		{ "PFS", APA_TYPE_PFS },
		{ "CFS", APA_TYPE_CFS },
		{ "EXT2", APA_TYPE_EXT2 },
		{ "EXT2SWAP", APA_TYPE_EXT2SWAP },
	};
	u_int i;

	for (i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
		if (strcmp(types[i].desc, str) == 0) {
			return types[i].type;
		}
	}
	printf("hdd: error: Invalid fstype, %s.\n", str);
	return -EINVAL;
}

/* Splits the name of a partition into params. */
static int fioGetInput(const char *arg, apa_params_t *params)
{
	char argBuf[16];
	int rv;

	if (arg == NULL) {
		return -EINVAL;
	}
	memset(params, 0, sizeof(apa_params_t));
	while (*arg == ' ') {
		arg++;
	}
	if (*arg == '\0' || *arg == ',') {
		return -EINVAL;
	}
	if ((rv = fioInputBreaker(&arg, params->id, APA_IDMAX)) != 0) {
		return rv;
	}
	if (*arg == '\0') {
		return 0;
	}
	if ((rv = fioInputBreaker(&arg, params->fpwd, APA_PASSMAX)) != 0) {
		return rv;
	}
	if (params->fpwd[0] != '\0') {
		apaEncryptPassword(params->id, params->fpwd, params->fpwd);
	}
	if (*arg == '\0') {
		return 0;
	}
	if ((rv = fioInputBreaker(&arg, params->rpwd, APA_PASSMAX)) != 0) {
		return rv;
	}
	if (params->rpwd[0] != '\0') {
		apaEncryptPassword(params->id, params->rpwd, params->rpwd);
	}
	if (*arg == '\0') {
		return 0;
	}
	memset(argBuf, 0, sizeof(argBuf));
	if ((rv = fioInputBreaker(&arg, argBuf, sizeof(argBuf))) != 0) {
		return rv;
	}
	if ((rv = fioPartitionSizeLookUp(argBuf)) < 0) {
		return rv;
	}
	params->size = rv;
	if (*arg == '\0') {
		return 0;
	}
	memset(argBuf, 0, sizeof(argBuf));
	if ((rv = fioInputBreaker(&arg, argBuf, sizeof(argBuf))) != 0) {
		return rv;
	}
	if ((rv = fioPartitionTypeLookUp(argBuf)) < 0) {
		return rv;
	}
	params->type = rv;
	return 0;
}

/*
 * A free slot for the partition of params, which must not be open already.
 * NOTE: bug: the drives are not compared: a partition open on one makes the same id busy on the other.
 */
static int getFileSlot(apa_params_t *params, hdd_file_slot_t **fileSlot)
{
	int i;

	for (i = 0; i < maxOpen; i++) {
		if (fileSlots[i].f != NULL && memcmp(fileSlots[i].id, params->id, APA_IDMAX) == 0) {
			return -EBUSY;
		}
	}
	for (i = 0; i < maxOpen; i++) {
		if (fileSlots[i].f == NULL) {
			*fileSlot = &fileSlots[i];
			return 0;
		}
	}
	return -EMFILE;
}

/* Makes the header of a new partition at start. */
static apa_cache_t *apaFillHeader(int device, apa_params_t *params, u_int start, u_int next, u_int prev, u_int length,
    int *err)
{
	apa_cache_t *clink;

	if ((clink = apaCacheGetHeader(device, start, APA_IO_WRITE, err)) == NULL) {
		return NULL;
	}
	memset(clink->header, 0, sizeof(apa_header_t));
	clink->header->magic = APA_MAGIC;
	clink->header->start = start;
	clink->header->next = next;
	clink->header->prev = prev;
	clink->header->nsector = length;
	clink->header->fstype = params->type;
	clink->header->flag = params->flags;
	clink->header->modver = HDD_VERSION;
	memcpy(clink->header->id, params->id, APA_IDMAX);
	if (params->flags & APA_FLAG_SUB) {
		clink->header->main = params->main;
		clink->header->number = params->number;
	} else if (strncmp(clink->header->id, APA_TMP_ID, APA_IDMAX) != 0) {
		memcpy(clink->header->rpwd, params->rpwd, APA_PASSMAX);
		memcpy(clink->header->fpwd, params->fpwd, APA_PASSMAX);
	}
	apaGetTime(&clink->header->date);
	clink->flags |= CACHE_FLAG_DIRTY;
	return clink;
}

/*
 * Makes the partition of params in the free partition at sector, halving it until it has the size wanted. The
 * other halves become free partitions.
 */
static apa_cache_t *apaInsertPartition(int device, apa_params_t *params, u_int sector, int *err)
{
	apa_cache_t *clink_this;
	apa_cache_t *clink_next;
	apa_cache_t *clink_empty;

	if ((clink_this = apaCacheGetHeader(device, sector, APA_IO_READ, err)) == NULL) {
		return NULL;
	}
	while (clink_this->header->nsector != params->size) {
		if ((clink_next = apaCacheGetHeader(device, clink_this->header->next, APA_IO_READ, err)) == NULL) {
			apaCacheFree(clink_this);
			return NULL;
		}
		clink_this->header->nsector /= 2;
		clink_empty = apaRemovePartition(device, clink_this->header->start + clink_this->header->nsector,
		    clink_this->header->next, clink_this->header->start, clink_this->header->nsector);
		apaSetNext(clink_this, clink_empty->header->start);
		apaSetPrev(clink_next, clink_empty->header->start);
		apaCacheFlushAllDirty(device);
		apaCacheFree(clink_empty);
		apaCacheFree(clink_next);
	}
	apaCacheFree(clink_this);
	clink_this = apaFillHeader(device, params, clink_this->header->start, clink_this->header->next,
	    clink_this->header->prev, params->size, err);
	apaCacheFlushAllDirty(device);
	return clink_this;
}

/* The header of the main partition id, NULL and -ENOENT in err if there is none. */
static apa_cache_t *apaFindPartition(int device, char *id, int *err)
{
	apa_cache_t *clink;

	clink = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_READ, err);
	while (clink != NULL) {
		if (!(clink->header->flag & APA_FLAG_SUB)) {
			if (memcmp(clink->header->id, id, APA_IDMAX) == 0) {
				return clink;
			}
		}
		clink = apaGetNextHeader(clink, err);
	}
	*err = *err ? *err : -ENOENT;
	return NULL;
}

/* Records the partition of header in emptyBlocks, if it is free and the first one of its size. */
static void apaAddEmptyBlock(apa_header_t *header, u_int *emptyBlocks)
{
	int i;

	if (header->fstype == APA_TYPE_FREE) {
		for (i = 0; i < EMPTY_BLOCK_SIZES; i++) {
			if (header->nsector == 1 << i) {
				if (emptyBlocks[i] == 0) {
					emptyBlocks[i] = header->start;
					return;
				}
			}
		}
	}
}

/*
 * Makes the partition of params in the smallest free partition large enough, or else after the last
 * partition, the one at sector, with free partitions filling the gap up to a multiple of its size.
 */
static apa_cache_t *apaAddPartitionHere(int device, apa_params_t *params, u_int *emptyBlocks, u_int sector, int *err)
{
	apa_cache_t *clink_this;
	apa_cache_t *clink_next;
	apa_cache_t *clink_new;
	u_int i;
	u_int part_end;
	u_int tmp;

	for (i = 0; i < EMPTY_BLOCK_SIZES; i++) {
		if ((1 << i) >= params->size && emptyBlocks[i] != 0) {
			return apaInsertPartition(device, params, emptyBlocks[i], err);
		}
	}
	clink_this = apaCacheGetHeader(device, sector, APA_IO_READ, err);
	part_end = clink_this->header->start + clink_this->header->nsector;
	tmp = (part_end % params->size) ? params->size - part_end % params->size : 0;
	if (part_end + params->size + tmp > hddDevices[device].totalLBA) {
		*err = -ENOSPC;
		apaCacheFree(clink_this);
		return NULL;
	}
	if ((clink_next = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_READ, err)) == NULL) {
		apaCacheFree(clink_this);
		return NULL;
	}
	while (part_end % params->size) {
		for (i = params->size / 2; i >= APA_MIN_PARTSIZE; i /= 2) {
			if (part_end % i == 0) {
				clink_new = apaRemovePartition(device, part_end, 0, clink_this->header->start, i);
				apaSetNext(clink_this, part_end);
				apaSetPrev(clink_next, clink_new->header->start);
				part_end += i;
				apaCacheFlushAllDirty(device);
				apaCacheFree(clink_this);
				clink_this = clink_new;
				break;
			}
		}
	}
	if ((clink_new = apaFillHeader(device, params, part_end, 0, clink_this->header->start, params->size, err))
	    != NULL) {
		apaSetNext(clink_this, part_end);
		apaSetPrev(clink_next, clink_new->header->start);
		apaCacheFlushAllDirty(device);
	}
	apaCacheFree(clink_this);
	apaCacheFree(clink_next);
	return clink_new;
}

/* Opens the partition of params into fileSlot, making it if flags has O_CREAT. */
static int apaOpen(int device, hdd_file_slot_t *fileSlot, apa_params_t *params, int flags)
{
	int rv;
	u_int emptyBlocks[EMPTY_BLOCK_SIZES];
	apa_cache_t *clink;
	apa_cache_t *clink2;
	u_int sector = 0;

	clink = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_READ, &rv);
	memset(emptyBlocks, 0, sizeof(emptyBlocks));
	while (clink != NULL) {
		sector = clink->sector;
		if (!(clink->header->flag & APA_FLAG_SUB)) {
			if (memcmp(clink->header->id, params->id, APA_IDMAX) == 0) {
				break;
			}
		}
		apaAddEmptyBlock(clink->header, emptyBlocks);
		clink = apaGetNextHeader(clink, &rv);
	}
	if (rv != 0) {
		return rv;
	}
	if (clink == NULL && (flags & O_CREAT)) {
		/*
		 * NOTE: bug: without a size in the name a free partition is halved down to nothing, or the driver
		 * divides by 0.
		 */
		if ((rv = apaCheckPartitionMax(device, params->size)) < 0) {
			return rv;
		}
		if ((clink = apaAddPartitionHere(device, params, emptyBlocks, sector, &rv)) != NULL) {
			/* Clear what an old partition left where read() starts and in the superblock. */
			u_int data_sector = clink->header->start + HDD_DATA_START;
			u_int fs_sector = clink->header->start + APA_MAIN_RESERVED;

			clink2 = apaCacheAlloc();
			memset(clink2->header, 0, sizeof(apa_header_t));
			apaAtaIO(device, clink2->header, data_sector, APA_HEADER_NSECTOR, ATA_DIR_WRITE);
			apaAtaIO(device, clink2->header, fs_sector, APA_HEADER_NSECTOR, ATA_DIR_WRITE);
			apaCacheFree(clink2);
		}
	} else {
		rv = -ENOENT;
	}
	if (clink != NULL) {
		fileSlot->parts[0].start = clink->header->start;
		fileSlot->parts[0].nsector = clink->header->nsector;
		memcpy(&fileSlot->parts[1], clink->header->subs, sizeof(clink->header->subs));
		fileSlot->type = clink->header->fstype;
		fileSlot->nsub = clink->header->nsub;
		memcpy(fileSlot->id, clink->header->id, APA_IDMAX);
		apaCacheFree(clink);
		if ((rv = apaPassCmp(clink->header->fpwd, params->fpwd)) == 0) {
			return 0;
		}
		/* This version never reaches the read password check. */
		if (flags & O_WRONLY) {    /* redundant as written */
			return -EACCES;
		}
		rv = apaPassCmp(clink->header->rpwd, params->rpwd);
	}
	return rv;
}

static inline int fioIsOpen(char *id)
{
	int i;

	for (i = 0; i < maxOpen; i++) {
		if (fileSlots[i].f != NULL && memcmp(fileSlots[i].id, id, APA_IDMAX) == 0) {
			return 1;
		}
	}
	return 0;
}

/* Removes the partition id and its sub-partitions, the last one first. */
static int apaRemove(int device, char *id, char *fpwd)
{
	u_int nsub;
	apa_cache_t *clink;
	apa_cache_t *clink2;
	int rv;

	if (fioIsOpen(id)) {
		return -EBUSY;
	}
	if ((clink = apaFindPartition(device, id, &rv)) != NULL) {
		if ((rv = apaPassCmp(clink->header->fpwd, fpwd)) == 0) {
			nsub = clink->header->nsub;
			clink->header->nsub = 0;
			clink->flags |= CACHE_FLAG_DIRTY;
			apaCacheFlushAllDirty(device);
			/*
			 * NOTE: bug: after an error the sub-partitions not removed stay in the list, but belong to no
			 * partition.
			 */
			while (nsub--) {
				if ((clink2 = apaCacheGetHeader(device, clink->header->subs[nsub].start, APA_IO_READ,
				         &rv))
				    != NULL) {
					if ((rv = apaDelete(clink2)) != 0) {
						break;
					}
				}
			}
			if (rv == 0) {
				return apaDelete(clink);
			}
		}
		apaCacheFree(clink);
	}
	return rv;
}

/* Adds a sub-partition of the size given in argp to the open partition. */
static int ioctl2AddSub(hdd_file_slot_t *fileSlot, char *argp)
{
	int rv;
	int device = fileSlot->f->unit;
	apa_params_t params;
	u_int emptyBlocks[EMPTY_BLOCK_SIZES];
	apa_cache_t *clink;
	u_int sector = 0;
	u_int length;
	u_int number;

	if (!(fileSlot->f->mode & O_WRONLY)) {
		return -EACCES;
	}
	if (fileSlot->nsub >= APA_MAXSUB) {
		return -EFBIG;
	}
	memset(&params, 0, sizeof(apa_params_t));
	if ((rv = fioPartitionSizeLookUp(argp)) < 0) {
		return rv;
	}
	params.size = rv;
	params.flags = APA_FLAG_SUB;
	params.type = fileSlot->type;
	number = fileSlot->nsub + 1;            /* after the last sub-partition */
	params.main = fileSlot->parts[0].start;
	params.number = number;

	if ((rv = apaCheckPartitionMax(device, params.size)) < 0) {
		return rv;
	}
	memset(emptyBlocks, 0, sizeof(emptyBlocks));
	clink = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_READ, &rv);
	while (clink != NULL) {
		sector = clink->sector;
		apaAddEmptyBlock(clink->header, emptyBlocks);
		clink = apaGetNextHeader(clink, &rv);
	}
	if (rv != 0) {
		return rv;
	}
	if ((clink = apaAddPartitionHere(device, &params, emptyBlocks, sector, &rv)) == NULL) {
		return rv;
	}
	sector = clink->header->start;
	length = clink->header->nsector;
	apaCacheFree(clink);
	if ((clink = apaCacheGetHeader(device, fileSlot->parts[0].start, APA_IO_READ, &rv)) == NULL) {
		return rv;
	}
	clink->header->subs[clink->header->nsub].start = sector;
	clink->header->subs[clink->header->nsub].nsector = length;
	clink->header->nsub++;
	fileSlot->nsub++;
	fileSlot->parts[fileSlot->nsub].start = sector;
	fileSlot->parts[fileSlot->nsub].nsector = length;
	clink->flags |= CACHE_FLAG_DIRTY;
	apaCacheFlushAllDirty(device);
	apaCacheFree(clink);
	return rv;
}

/* Removes the last sub-partition of the open partition. */
static int ioctl2DeleteLastSub(hdd_file_slot_t *fileSlot)
{
	int rv;
	int device = fileSlot->f->unit;
	apa_cache_t *mainPart;
	apa_cache_t *subPart;

	if (!(fileSlot->f->mode & O_WRONLY)) {
		return -EACCES;
	}
	if (fileSlot->nsub == 0) {
		return -ENOENT;
	}
	if ((mainPart = apaCacheGetHeader(device, fileSlot->parts[0].start, APA_IO_READ, &rv)) != NULL) {
		if ((subPart = apaCacheGetHeader(device, mainPart->header->subs[mainPart->header->nsub - 1].start,
		         APA_IO_READ, &rv))
		    != NULL) {
			fileSlot->nsub--;
			mainPart->header->nsub--;
			mainPart->flags |= CACHE_FLAG_DIRTY;
			apaCacheFlushAllDirty(device);
			rv = apaDelete(subPart);
		}
		apaCacheFree(mainPart);
	}
	return rv;
}

/*
 * Fills stat from the header of clink. st_private[0] is the number of a sub-partition, or how many a main
 * partition has; st_private[5] is the start.
 */
static void fioGetStatFiller(apa_cache_t *clink, struct stat *stat)
{
	stat->st_mode = clink->header->fstype;
	stat->st_attr = clink->header->flag;
	stat->st_size = clink->header->nsector;
	stat->st_hisize = 0;
	memcpy(stat->st_ctime, &clink->header->date, sizeof(apa_time_t));
	memcpy(stat->st_atime, &clink->header->date, sizeof(apa_time_t));
	memcpy(stat->st_mtime, &clink->header->date, sizeof(apa_time_t));
	if (clink->header->flag & APA_FLAG_SUB) {
		stat->st_private[0] = clink->header->number;
	} else {
		stat->st_private[0] = clink->header->nsub;
	}
	stat->st_private[1] = 0;
	stat->st_private[2] = 0;
	stat->st_private[3] = 0;
	stat->st_private[4] = 0;
	stat->st_private[5] = clink->header->start;
}

/*
 * Gives the partition "_tmp" the id and the passwords of the partition named in argp, which takes the name
 * "_tmp".
 */
static int devctlSwapTemp(int device, char *argp)
{
	int rv;
	apa_params_t params;
	char szBuf[APA_IDMAX];
	apa_cache_t *partTemp;
	apa_cache_t *partNew;

	if ((rv = fioGetInput(argp, &params)) < 0) {
		return rv;
	}
	memset(szBuf, 0, sizeof(szBuf));
	strcpy(szBuf, APA_TMP_ID);
	if ((partTemp = apaFindPartition(device, szBuf, &rv)) == NULL) {
		return rv;
	}
	if ((partNew = apaFindPartition(device, params.id, &rv)) != NULL) {
		if ((rv = apaPassCmp(partNew->header->fpwd, params.fpwd)) == 0) {
			memcpy(partTemp->header->id, partNew->header->id, APA_IDMAX);
			memcpy(partTemp->header->rpwd, partNew->header->rpwd, APA_PASSMAX);
			memcpy(partTemp->header->fpwd, partNew->header->fpwd, APA_PASSMAX);
			/* NOTE: bug: an id over 8 characters leaves its end, and "_tmp" is not found any more. */
			memset(partNew->header->id, 0, 8);
			strcpy(partNew->header->id, APA_TMP_ID);
			memset(partNew->header->rpwd, 0, APA_PASSMAX);
			memset(partNew->header->fpwd, 0, APA_PASSMAX);
			partTemp->flags |= CACHE_FLAG_DIRTY;
			partNew->flags |= CACHE_FLAG_DIRTY;
			apaCacheFlushAllDirty(device);
		}
		apaCacheFree(partNew);
	}
	apaCacheFree(partTemp);
	return rv;
}

/* Marks the partition at lba as damaged; 0 clears the mark. */
static void apaSetPartErrorSector(int device, u_int lba)
{
	apa_cache_t *clink;

	clink = apaCacheAlloc();
	apaSetSectorValue(device, clink->header, APA_SECTOR_PART_ERROR, lba);
	apaCacheFree(clink);
}

/* Reads the sector number recorded at lba into lba_out; 1 if there is one. */
static int apaGetPartErrorSector(int device, u_int lba, u_int *lba_out)
{
	apa_cache_t *clink;
	int rv;

	if ((clink = apaCacheAlloc()) == NULL) {
		return -ENOMEM;
	}
	if ((rv = apaAtaIO(device, clink->header, lba, 1, ATA_DIR_READ)) == 0) {
		if (lba_out != NULL) {
			*lba_out = *(u_int *)clink->header;
		}
		if (*(u_int *)clink->header != 0) {
			rv = 1;
		}
	}
	apaCacheFree(clink);
	return rv;
}

static int devctlSetOsdMBR(int device, hdd_osd_mbr_t *mbrInfo)
{
	int rv;
	apa_cache_t *clink;

	if ((clink = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_READ, &rv)) != NULL) {
		printf("hdd: mbr start %d\n", mbrInfo->start);
		printf("hdd: mbr size  %d\n", mbrInfo->size);
		clink->header->mbr.osd_start = mbrInfo->start;
		clink->header->mbr.osd_count = mbrInfo->size;
		clink->flags |= CACHE_FLAG_DIRTY;
		apaCacheFlushAllDirty(device);
		apaCacheFree(clink);
	}
	return rv;
}

/*
 * Copies the id of the main partition marked as damaged into name; 1 if there is one. A mark that is not the
 * start of one is cleared.
 */
static int apaGetPartErrorName(int device, char *name)
{
	u_int lba;
	int rv;
	apa_cache_t *clink;

	if ((rv = apaGetPartErrorSector(device, APA_SECTOR_PART_ERROR, &lba)) > 0) {
		rv = 0;    /* redundant as written */
		clink = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_READ, &rv);
		while (clink != NULL) {
			if (clink->header->fstype != APA_TYPE_FREE && !(clink->header->flag & APA_FLAG_SUB)
			    && clink->header->start == lba) {
				if (name != NULL) {
					strncpy(name, clink->header->id, APA_IDMAX);
				}
				apaCacheFree(clink);
				return 1;
			}
			clink = apaGetNextHeader(clink, &rv);
		}
		if (rv == 0) {
			apaSetPartErrorSector(device, 0);
		}
	}
	return rv;
}

/* Reads or writes size bytes, whole sectors, at the position of the open partition. */
static int fioDataTransfer(iop_file_t *f, void *buf, int size, int mode)
{
	hdd_file_slot_t *fileSlot = f->privdata;
	u_int nsectors = (u_int)size / APA_SECTOR_SIZE;
	int rv;

	if (size & (APA_SECTOR_SIZE - 1)) {
		return -EINVAL;
	}
	if (fileSlot->post + nsectors > HDD_DATA_END) {
		nsectors = HDD_DATA_END - fileSlot->post;
	}
	if (nsectors == 0) {
		return 0;
	}
	WaitSema(fioSema);
	rv = apaAtaIO(f->unit, buf, fileSlot->post + fileSlot->parts[0].start + HDD_DATA_START, nsectors, mode);
	SignalSema(fioSema);
	if (rv == 0) {
		fileSlot->post += nsectors;
		rv = nsectors * APA_SECTOR_SIZE;
	}
	return rv;
}

/* Moves sectors of the main partition, 0, or of a sub-partition, counted from its start. */
static int ioctl2Transfer(int device, hdd_file_slot_t *fileSlot, struct hdd_xfer *arg)
{
	u_int sub = arg->sub;
	u_int sector = arg->sector;
	u_int size = arg->size;

	if (fileSlot->nsub < sub) {
		return -ENODEV;
	}
	/* Not the header of a sub-partition, nor the header and the reserved area of a main one. */
	if (sub == 0 ? sector < APA_MAIN_RESERVED : sector < APA_HEADER_NSECTOR) {
		return -ENXIO;
	}
	if (fileSlot->parts[sub].nsector < sector + size) {
		return -ENXIO;
	}
	return apaAtaIO(device, arg->buf, fileSlot->parts[sub].start + sector, size, arg->mode);
}

static int hddInit(iop_device_t *f)
{
	struct SemaParam sema;

	sema.attr = SA_THPRI;
	sema.initCount = 1;
	sema.maxCount = 1;
	sema.option = 0;
	fioSema = CreateSema(&sema);
	return 0;
}

static int hddDeinit(iop_device_t *f)
{
	DeleteSema(fioSema);
	return 0;
}

/* Makes an empty partition table, with the OSD where arg says. */
static int hddFormat(iop_file_t *f, const char *dev, const char *blockdev, void *arg, int arglen)
{
	int rv;
	apa_cache_t *clink;
	u_int i;
	int device = f->unit;
	hdd_osd_mbr_t *mbrInfo = arg;

	if (device >= HDD_MAX_DEVICES) {
		return -ENXIO;
	}
	/* Clear the error records, and the superblock of every place where a partition could start. */
	clink = apaCacheAlloc();
	memset(clink->header, 0, sizeof(apa_header_t));
	if ((rv = apaAtaIO(device, clink->header, APA_SECTOR_SECTOR_ERROR, 1, ATA_DIR_WRITE)) != 0
	    || (rv = apaAtaIO(device, clink->header, APA_SECTOR_PART_ERROR, 1, ATA_DIR_WRITE)) != 0) {
		apaCacheFree(clink);
	} else {
		for (i = 0; i + APA_MAIN_RESERVED < hddDevices[device].totalLBA; i += APA_MIN_PARTSIZE) {
			apaAtaIO(device, clink->header, i + APA_MAIN_RESERVED, APA_HEADER_NSECTOR, ATA_DIR_WRITE);
		}

		apaCacheFree(clink);
		if ((rv = apaJournalReset(device)) != 0) {
			return rv;
		}

		if ((clink = apaCacheGetHeader(device, APA_SECTOR_MBR, APA_IO_WRITE, &rv)) != NULL) {
			memset(clink->header, 0, sizeof(apa_header_t));
			clink->header->magic = APA_MAGIC;
			clink->header->nsector = APA_MIN_PARTSIZE;
			clink->header->fstype = APA_TYPE_MBR;
			strcpy(clink->header->id, APA_MBR_ID);
			apaSetPasswords(clink, APA_MBR_PASSWORD);

			if (mbrInfo != NULL) {
				clink->header->mbr.osd_start = mbrInfo->start;
				clink->header->mbr.osd_count = mbrInfo->size;
			}
			strncpy(clink->header->mbr.magic, APA_MBR_MAGIC, sizeof(clink->header->mbr.magic));
			clink->header->mbr.version = APA_MBR_VERSION;
			clink->header->mbr.nsector = 0;    /* redundant as written */
			apaGetTime(&clink->header->date);
			apaGetTime(&clink->header->mbr.date);
			clink->header->sum = apaCheckSum(clink->header);
			clink->flags |= CACHE_FLAG_DIRTY;
			apaCacheFlushDirty(clink);
			sceAtaFlushCache(device);
			apaCacheFree(clink);
			hddDevices[device].status = HDD_STAT_READY;
			hddDevices[device].format = APA_MBR_VERSION;
		}
	}
	return rv;
}

/* Opens a partition, or the list of partitions for dopen(). */
static int hddOpen(iop_file_t *f, const char *name, int flags, int mode)
{
	int rv;
	apa_params_t params;
	hdd_file_slot_t *fileSlot;

	if (f->unit >= HDD_MAX_DEVICES || hddDevices[f->unit].status != HDD_STAT_READY) {
		return -ENODEV;
	}
	if (!(f->mode & O_DIROPEN)) {
		if ((rv = fioGetInput(name, &params)) < 0) {
			return rv;
		}
	}
	WaitSema(fioSema);
	/* NOTE: bug: params is not set for dopen(), which can give -EBUSY. */
	if ((rv = getFileSlot(&params, &fileSlot)) == 0) {
		if (!(f->mode & O_DIROPEN)) {
			if ((rv = apaOpen(f->unit, fileSlot, &params, flags)) == 0) {
				fileSlot->f = f;
				f->privdata = fileSlot;
			}
		} else {
			fileSlot->f = f;
			f->privdata = fileSlot;
		}
	}
	SignalSema(fioSema);
	return rv;
}

static int hddClose(iop_file_t *f)
{
	hdd_file_slot_t *fileSlot = f->privdata;

	WaitSema(fioSema);
	memset(fileSlot, 0, sizeof(hdd_file_slot_t));
	SignalSema(fioSema);
	return 0;
}

static int hddRead(iop_file_t *f, void *buf, int size)
{
	return fioDataTransfer(f, buf, size, ATA_DIR_READ);
}

static int hddWrite(iop_file_t *f, void *buf, int size)
{
	if (!(f->mode & O_WRONLY)) {
		return -EACCES;
	}
	return fioDataTransfer(f, buf, size, ATA_DIR_WRITE);
}

/* Moves the position, in whole sectors, within what read() and write() reach. */
static int hddLseek(iop_file_t *f, int offset, int whence)
{
	int rv;
	hdd_file_slot_t *fileSlot;
	u_int base;
	int delta;
	u_int newpos;

	WaitSema(fioSema);
	fileSlot = f->privdata;
	base = 0;
	delta = offset / APA_SECTOR_SIZE;
	if (offset & (APA_SECTOR_SIZE - 1)) {
		rv = -EINVAL;
	} else {
		switch (whence) {
		case SEEK_SET:
			break;
		case SEEK_CUR:
			base = fileSlot->post;
			break;
		case SEEK_END:
			base = HDD_DATA_END;
			break;
		default:
			rv = -EINVAL;
			goto out;
		}
		newpos = base + delta;
		if ((delta < 0 && newpos > base) || (delta > 0 && newpos < base) || newpos > HDD_DATA_END) {
			rv = -EINVAL;
		} else {
			fileSlot->post = newpos;
			rv = newpos * APA_SECTOR_SIZE;
		}
	}
out:
	SignalSema(fioSema);
	return rv;
}

static int hddIoctl2(iop_file_t *f, int req, void *argp, u_int arglen, void *bufp, u_int buflen)
{
	int rv = 0;
	hdd_file_slot_t *fileSlot = f->privdata;
	u_int lba;

	WaitSema(fioSema);
	switch (req) {
	case HIOCADDSUB:
		rv = ioctl2AddSub(fileSlot, (char *)argp);
		break;
	case HIOCDELSUB:
		rv = ioctl2DeleteLastSub(fileSlot);
		break;
	case HIOCNSUB:
		rv = fileSlot->nsub;
		break;
	case HIOCFLUSH:
		rv = sceAtaFlushCache(f->unit) ? -EIO : 0;
		break;
	case HIOCXFER:
		rv = ioctl2Transfer(f->unit, fileSlot, argp);
		break;
	case HIOCGETSIZE:
		/* NOTE: bug: any index is taken: one outside parts gives a wrong size. */
		rv = fileSlot->parts[*(u_int *)argp].nsector;
		break;
	case HIOCSETPARTERROR:
		apaSetPartErrorSector(f->unit, fileSlot->parts[0].start);
		break;
	case HIOCGETPARTERROR:
		if ((rv = apaGetPartErrorSector(f->unit, APA_SECTOR_PART_ERROR, &lba)) > 0) {
			if (lba == fileSlot->parts[0].start) {
				apaSetPartErrorSector(f->unit, 0);
			}
			rv = 0;
		}
		break;
	default:
		rv = -EINVAL;
		break;
	}
	SignalSema(fioSema);
	return rv;
}

static int hddRemove(iop_file_t *f, const char *name)
{
	int rv;
	apa_params_t params;

	if ((rv = fioGetInput(name, &params)) < 0) {
		return rv;
	}
	WaitSema(fioSema);
	rv = apaRemove(f->unit, params.id, params.fpwd);
	SignalSema(fioSema);
	return rv;
}

static int hddGetStat(iop_file_t *f, const char *name, void *stat)
{
	apa_cache_t *clink;
	apa_params_t params;
	int rv;

	if ((rv = fioGetInput(name, &params)) < 0) {
		return rv;
	}
	WaitSema(fioSema);
	if ((clink = apaFindPartition(f->unit, params.id, &rv)) != NULL) {
		if ((rv = apaPassCmp(clink->header->rpwd, params.rpwd)) == 0
		    || (rv = apaPassCmp(clink->header->fpwd, params.fpwd)) == 0) {
			fioGetStatFiller(clink, stat);
		}
		apaCacheFree(clink);
	}
	SignalSema(fioSema);
	return rv;
}

/*
 * The next partition of the list; a sub-partition has the name of its main one. Returns the length of the name.
 * NOTE: bug: an id of APA_IDMAX characters has no terminator, and the passwords after it go into the name.
 */
static int hddDread(iop_file_t *f, void *buf)
{
	struct dirent *dirent = buf;
	int rv;
	hdd_file_slot_t *fileSlot = f->privdata;
	apa_cache_t *clink;
	apa_cache_t *clink2;

	if (!(f->mode & O_DIROPEN)) {
		return -ENOTDIR;
	}
	if (fileSlot->parts[0].start == DREAD_END) {
		return 0;
	}
	WaitSema(fioSema);
	if ((clink = apaCacheGetHeader(f->unit, fileSlot->parts[0].start, APA_IO_READ, &rv)) != NULL) {
		if (clink->header->nsector != 0) {
			if (clink->header->flag & APA_FLAG_SUB) {
				if ((clink2 = apaCacheGetHeader(f->unit, clink->header->main, APA_IO_READ, &rv))
				    != NULL) {
					rv = strlen(clink2->header->id);
					strcpy(dirent->d_name, clink2->header->id);
					apaCacheFree(clink2);
				}
			} else {
				rv = strlen(clink->header->id);
				strcpy(dirent->d_name, clink->header->id);
			}
			fioGetStatFiller(clink, &dirent->d_stat);
			if (clink->header->next == 0) {
				fileSlot->parts[0].start = DREAD_END;
			} else {
				fileSlot->parts[0].start = clink->header->next;
			}
		}
		apaCacheFree(clink);
	}
	SignalSema(fioSema);
	return rv;
}

static int hddDevctl(iop_file_t *f, const char *devname, int cmd, void *arg, u_int arglen, void *bufp, u_int buflen)
{
	int rv = 0;
	hdd_ata_xfer_t *xfer;

	WaitSema(fioSema);
	switch (cmd) {
	case HDIOC_MAXSECTOR:
		rv = hddDevices[f->unit].partitionMaxSize;
		break;
	case HDIOC_TOTALSECTOR:
		rv = hddDevices[f->unit].totalLBA;
		break;
	case HDIOC_IDLE:
		rv = sceAtaIdle(f->unit, *(u_char *)arg);
		break;
	case HDIOC_FLUSH:
		rv = sceAtaFlushCache(f->unit) ? -EIO : 0;
		break;
	case HDIOC_SWAPTMP:
		rv = devctlSwapTemp(f->unit, (char *)arg);
		break;
	case HDIOC_DEV9OFF:
		sceAtaSmartSaveAttr(f->unit);
		Dev9CardStop();
		break;
	case HDIOC_STATUS:
		rv = hddDevices[f->unit].status;
		break;
	case HDIOC_FORMATVER:
		rv = hddDevices[f->unit].format;
		break;
	case HDIOC_SMARTSTAT:
		rv = sceAtaSmartReturnStatus(f->unit);
		break;
	case HDIOC_GETTIME:
		rv = apaGetTime((apa_time_t *)bufp);
		break;
	case HDIOC_SETOSDMBR:
		rv = devctlSetOsdMBR(f->unit, (hdd_osd_mbr_t *)arg);
		break;
	case HDIOC_GETSECTORERROR:
		rv = apaGetPartErrorSector(f->unit, APA_SECTOR_SECTOR_ERROR, NULL);
		break;
	case HDIOC_GETERRORPARTNAME:
		rv = apaGetPartErrorName(f->unit, (char *)bufp);
		break;
	case HDIOC_READSECTOR:
		xfer = arg;
		rv = apaAtaIO(f->unit, bufp, xfer->lba, xfer->size, ATA_DIR_READ);
		break;
	case HDIOC_WRITESECTOR:
		xfer = arg;
		rv = apaAtaIO(f->unit, xfer + 1, xfer->lba, xfer->size, ATA_DIR_WRITE);
		break;
	case HDIOC_SCEIDENTIFY:
		rv = sceAtaGetSceId(f->unit, bufp);
		break;
	case HDIOC_FREESECTOR:
	case HDIOC_INSTSEC:
		rv = apaGetFreeSectors(f->unit, (u_int *)bufp, hddDevices);
		break;
	default:
		rv = -EINVAL;
		break;
	}
	SignalSema(fioSema);
	return rv;
}

static int hddUnsupported(void)
{
	return -1;
}

static iop_device_ops_t hddOps = {
	hddInit,
	hddDeinit,
	hddFormat,
	hddOpen,
	hddClose,
	hddRead,
	hddWrite,
	hddLseek,
	(void *)hddUnsupported,     /* ioctl */
	hddRemove,
	(void *)hddUnsupported,     /* mkdir */
	(void *)hddUnsupported,     /* rmdir */
	(void *)hddOpen,            /* dopen */
	hddClose,                   /* dclose */
	hddDread,
	hddGetStat,
	(void *)hddUnsupported,     /* chstat */
	(void *)hddUnsupported,     /* rename */
	(void *)hddUnsupported,     /* chdir */
	(void *)hddUnsupported,     /* sync */
	(void *)hddUnsupported,     /* mount */
	(void *)hddUnsupported,     /* umount */
	(void *)hddUnsupported,     /* lseek64 */
	hddDevctl,
	(void *)hddUnsupported,     /* symlink */
	(void *)hddUnsupported,     /* readlink */
	hddIoctl2,
};

static iop_device_t hddFioDev = {
	"hdd",
	IOP_DT_FS | IOP_DT_FSEXT,
	1,
	"HDD",
	&hddOps,
};

static int usage(void)
{
	printf("hdd: error: Usage: %s [-o <maxopen>]\n", progname);
	return NO_RESIDENT_END;
}

/* Nothing to set up in the OSD version of the driver. */
static void hddOsdInit(void)
{}

int start(int argc, char *argv[])
{
	int i;
	int n;
	u_int cacheSize;
	int size;
	apa_time_t tm;
	ata_devinfo_t *devinfo;
	char *p;

	hddOsdInit();
	cacheSize = HDD_CACHE_MIN;
	progname = (p = strrchr(argv[0], '/')) != NULL ? p + 1 : argv[0];

	argc--;
	argv++;
	while (argc > 0) {
		if (argv[0][0] != '-') {
			break;
		}
		if (strcmp("-o", argv[0]) == 0) {
			argc--;
			argv++;
			if (argc <= 0) {
				return usage();
			}
			n = strtol(argv[0], NULL, 10);
			if (n > 0 && n <= HDD_MAX_OPEN) {
				maxOpen = n;
			}
		} else if (strcmp("-n", argv[0]) == 0) {
			argc--;
			argv++;
			if (argc <= 0) {
				return usage();
			}
			n = strtol(argv[0], NULL, 10);
			if (cacheSize < n) {
				cacheSize = n;
			}
		} else {
			return usage();
		}
		argc--;
		argv++;
	}
	printf("hdd: max open = %d, %d buffers\n", maxOpen, cacheSize);

	/* The header of a partition fills its sectors. */
	if (sizeof(apa_header_t) != APA_SECTOR_SIZE * APA_HEADER_NSECTOR) {
		printf("hdd: error: Partition = %d\n", sizeof(apa_header_t));
		return NO_RESIDENT_END;
	}
	if (apaGetTime(&tm) != 0) {
		printf("hdd: error: could not get date\n");
		return NO_RESIDENT_END;
	}
	printf("hdd: %02d:%02d:%02d %02d/%02d/%d\n", tm.hour, tm.min, tm.sec, tm.month, tm.day, tm.year);

	for (i = 0; i < HDD_MAX_DEVICES; i++) {
		if ((devinfo = sceAtaInit(i)) == NULL) {
			printf("hdd: error: ata initialization failed.\n");
			return NO_RESIDENT_END;
		}
		if (devinfo->exists && devinfo->has_packet == ATA_DEVICE_DISK) {
			hddDevices[i].status--;
			hddDevices[i].totalLBA = devinfo->total_sectors;
			hddDevices[i].partitionMaxSize = apaGetPartitionMax(hddDevices[i].totalLBA);
			if (apaUnlock(i) == 0) {
				hddDevices[i].status--;
			}
			printf("hdd: disk%d: 0x%08x sectors, max 0x%08x\n", i, hddDevices[i].totalLBA,
			    hddDevices[i].partitionMaxSize);
		}
	}

	size = maxOpen * sizeof(hdd_file_slot_t);
	/* NOTE: bug: without memory for the slots or the cache start() goes on, with them at address 0. */
	if ((fileSlots = apaAllocMem(size)) != NULL) {
		memset(fileSlots, 0, size);
	}
	apaCacheInit(cacheSize);

	for (i = 0; i < HDD_MAX_DEVICES; i++) {
		if (hddDevices[i].status < HDD_STAT_LOCKED) {
			if (apaJournalRestore(i) != 0) {
				return NO_RESIDENT_END;
			}
			if (apaGetFormat(i, &hddDevices[i].format)) {
				hddDevices[i].status--;
			}
			printf("hdd: drive status %d, format version %08x\n", hddDevices[i].status,
			    hddDevices[i].format);
		}
	}

	DelDrv("hdd");
	if (AddDrv(&hddFioDev) != 0) {
		return NO_RESIDENT_END;
	}
	printf("hdd: version %04x driver start. This is OSD VERSION !!!!!!!!!!!\n", HDD_VERSION);
	return RESIDENT_END;
}
