/*
 * Copyright (c) 2020 Tomohiro Kusumi <tkusumi@netbsd.org>
 * Copyright (c) 2020 The DragonFly Project
 * All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@dragonflybsd.org>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name of The DragonFly Project nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific, prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/queue.h>
#include <sys/nlookup.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/buf.h>
#include <sys/uuid.h>
#include <sys/objcache.h>
#include <sys/lock.h>

#include <vm/vm_object.h>

#include "hammer2.h"
#include "hammer2_raid6.h"

#include <bus/cam/scsi/scsi_daio.h>

extern int hammer2_j2_allow_rollback;
extern int hammer2_quorum_force;
extern int hammer2_j2_rollback_max;

#define hprintf(X, ...)	kprintf("hammer2_ondisk: " X, ## __VA_ARGS__)

static int
hammer2_lookup_device(const char *path, int rootmount, struct vnode **devvp)
{
	struct vnode *vp = NULL;
	struct nlookupdata nd;
	int error = 0;

	KKASSERT(path);
	KKASSERT(*path != '\0');

	if (rootmount) {
		error = bdevvp(kgetdiskbyname(path), &vp);
		if (error)
			hprintf("cannot find %s %d\n", path, error);
	} else {
		error = nlookup_init(&nd, path, UIO_SYSSPACE, NLC_FOLLOW);
		if (error == 0)
			error = nlookup(&nd);
		if (error == 0)
			error = cache_vref(&nd.nl_nch, nd.nl_cred, &vp);
		if (error)
			hprintf("failed to nlookup %s %d\n", path, error);
		nlookup_done(&nd);
	}

	if (error == 0) {
		KKASSERT(vp);
		if (!vn_isdisk(vp, &error)) {
			KKASSERT(error);
			hprintf("%s not a block device %d\n", path, error);
		}
	}

	if (error && vp) {
		vrele(vp);
		vp = NULL;
	}

	*devvp = vp;
	return error;
}

int
hammer2_open_devvp(const hammer2_devvp_list_t *devvpl, int ronly)
{
	hammer2_devvp_t *e;
	struct vnode *devvp;
	const char *path;
	int count, error, ndevs, nopen;

	ndevs = 0;
	nopen = 0;
	TAILQ_FOREACH(e, devvpl, entry)
		ndevs++;

	TAILQ_FOREACH(e, devvpl, entry) {
		devvp = e->devvp;
		path = e->path;
		/*
		 * Skip dummy vnodes for absent devices (degraded mount).
		 * These have v_rdev == NULL because they were not
		 * associated with a real device.
		 */
		if (devvp->v_rdev == NULL) {
			e->open = 0;
			continue;
		}
		count = vcount(devvp);
		if (count > 0) {
			hprintf("%s already has %d references\n", path, count);
			return EBUSY;
		}
		vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
		error = vinvalbuf(devvp, V_SAVE, 0, 0);
		if (error == 0) {
			KKASSERT(!e->open);
			error = VOP_OPEN(devvp, (ronly ? FREAD : FREAD|FWRITE),
					 FSCRED, NULL);
			if (error == 0)
				e->open = 1;
			else
				hprintf("failed to open %s %d\n", path, error);
		}
		vn_unlock(devvp);
		if (error) {
			/*
			 * For multi-device RAID, tolerate open failures.
			 * The device exists but can't be opened — mark it
			 * as not-open and continue.  Downstream code will
			 * treat it as a failed disk.
			 */
			if (ndevs > 1) {
				hprintf("%s open failed (%d), "
					"will attempt degraded mount\n",
					path, error);
				e->open = 0;
				continue;
			}
			return error;
		}
		nopen++;
	}

	/*
	 * For multi-device mounts, ensure at least some devices opened.
	 * Detailed count checks happen later in verify_volumes.
	 */
	if (ndevs > 1 && nopen == 0) {
		hprintf("no devices could be opened\n");
		return ENXIO;
	}

	return 0;
}

/*
 * A failed member is not flushed and its dirty buffers are not saved
 * (V_SAVE): its columns are rewritten by the resilver, and a hung drive
 * would take minutes per command with the mount lock held (R11).  hmp
 * may be NULL (a mount that did not get far enough to have members
 * failed).
 */
int
hammer2_close_devvp(hammer2_dev_t *hmp, const hammer2_devvp_list_t *devvpl,
		    int ronly)
{
	hammer2_devvp_t *e;
	struct vnode *devvp;
	int failed;
	int i;

	TAILQ_FOREACH(e, devvpl, entry) {
		devvp = e->devvp;
		if (devvp == NULL)
			continue;
		failed = 0;
		if (hmp != NULL && hmp->raid_type == HAMMER2_RAID_TYPE_RAID6) {
			for (i = 0; i < hmp->nvolumes; i++) {
				if (hmp->volumes[i].dev == e) {
					failed = hmp->raid_failed[i];
					break;
				}
			}
		}
		if (e->open) {
			struct buf *bp;

			/*
			 * Issue a device-level flush barrier to wait for
			 * all in-flight async I/O (bawrite/cluster_write)
			 * to complete.  vinvalbuf only sees buffers still
			 * on the vnode's buffer lists, but bawrite moves
			 * them off-list into the driver.  Without this
			 * barrier, vnconfig -u after unmount can destroy
			 * the device while I/O is in flight, permanently
			 * leaking runningbufspace.
			 */
			vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
			if (!failed) {
				bp = getpbuf(NULL);
				bp->b_bio1.bio_offset = 0;
				bp->b_bufsize = 0;
				bp->b_bcount = 0;
				bp->b_cmd = BUF_CMD_FLUSH;
				hammer2_bio_timed_init(bp, 1, -1);
				vn_strategy(devvp, &bp->b_bio1);
				if (hammer2_biowait_timed(bp, "h2cls") ==
				    ETIMEDOUT) {
					/* a hung drive: do not save to it */
					failed = 1;
				} else {
					relpbuf(bp, NULL);
				}
			}

			vinvalbuf(devvp, (ronly || failed) ? 0 : V_SAVE, 0, 0);
			VOP_CLOSE(devvp, (ronly ? FREAD : FREAD|FWRITE), NULL);
			vn_unlock(devvp);
			e->open = 0;
		} else {
			/*
			 * Device already closed (failed disk).  Discard
			 * any buffers in the buffer cache that reference
			 * this devvp.  Without this, orphaned dirty
			 * buffers can permanently leak runningbufspace
			 * when the device is later destroyed (vnconfig -u).
			 */
			vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
			vinvalbuf(devvp, 0, 0, 0);
			vn_unlock(devvp);
		}
	}

	return 0;
}

/*
 * Append a placeholder entry for an absent device of a multi-device
 * mount.  It gets a dummy vnode so the buffer cache has a valid anchor
 * for degraded I/O paths (getblk/brelse); dead vnode ops make any
 * accidental I/O return an error.
 */
static hammer2_devvp_t *
hammer2_add_absent_devvp(hammer2_devvp_list_t *devvpl, const char *path)
{
	hammer2_devvp_t *e;
	struct vnode *dummy_vp;

	if (getspecialvnode(VT_NON, NULL, &dead_vnode_vops_p, &dummy_vp,
			    0, 0)) {
		hprintf("cannot allocate dummy vnode for %s\n", path);
		return NULL;
	}
	dummy_vp->v_type = VCHR;
	/*
	 * getblk() needs a VM object, which a real device vnode gets at
	 * open.  Buffers here are only reconstruction scratch and are
	 * never dirtied (putblk brelse's them).
	 */
	vinitvmio(dummy_vp, IDX_TO_OFF(INT_MAX), PAGE_SIZE, -1);
	vx_unlock(dummy_vp);
	e = kmalloc(sizeof(*e), M_HAMMER2, M_WAITOK | M_ZERO);
	e->devvp = dummy_vp;
	e->path = kstrdup(path, M_HAMMER2);
	e->open = 0;
	TAILQ_INSERT_TAIL(devvpl, e, entry);

	return e;
}

int
hammer2_init_devvp(const char *blkdevs, int rootmount,
		   hammer2_devvp_list_t *devvpl)
{
	hammer2_devvp_t *e;
	struct vnode *devvp;
	const char *p;
	char *path;
	int i, error = 0;

	KKASSERT(TAILQ_EMPTY(devvpl));
	KKASSERT(blkdevs); /* could be empty string */
	p = blkdevs;

	path = objcache_get(namei_oc, M_WAITOK);
	while (1) {
		strcpy(path, "");
		if (*p != '/') {
			strcpy(path, "/dev/"); /* relative path */
		}
		/* scan beyond "/dev/" */
		for (i = strlen(path); i < MAXPATHLEN-1; ++i) {
			if (*p == '\0') {
				break;
			} else if (*p == ':') {
				p++;
				break;
			} else {
				path[i] = *p;
				p++;
			}
		}
		path[i] = '\0';
		/* path shorter than "/dev/" means invalid or done */
		if (strlen(path) <= strlen("/dev/")) {
			if (strlen(p)) {
				hprintf("ignore incomplete path %s\n", path);
				continue;
			} else {
				/* end of string */
				KKASSERT(*p == '\0');
				break;
			}
		}
		/* lookup path from above */
		devvp = NULL;
		error = hammer2_lookup_device(path, rootmount, &devvp);
		if (error) {
			KKASSERT(!devvp);
			/*
			 * For multi-device RAID configurations, tolerate
			 * device lookup failures.  Create a placeholder
			 * entry with devvp=NULL so the mount can proceed
			 * in degraded mode.  Single-device mounts still
			 * fail immediately.
			 */
			if (*p != '\0' || !TAILQ_EMPTY(devvpl)) {
				hprintf("device %s not found (%d), "
					"will attempt degraded mount\n",
					path, error);
				if (hammer2_add_absent_devvp(devvpl, path) == NULL)
					break;
				error = 0;
				continue;
			}
			hprintf("failed to lookup %s %d\n", path, error);
			break;
		}
		KKASSERT(devvp);
		e = kmalloc(sizeof(*e), M_HAMMER2, M_WAITOK | M_ZERO);
		e->devvp = devvp;
		e->path = kstrdup(path, M_HAMMER2);
		TAILQ_INSERT_TAIL(devvpl, e, entry);
	}
	objcache_put(namei_oc, path);

	return error;
}

void
hammer2_cleanup_devvp(hammer2_devvp_list_t *devvpl)
{
	hammer2_devvp_t *e;

	while (!TAILQ_EMPTY(devvpl)) {
		e = TAILQ_FIRST(devvpl);
		TAILQ_REMOVE(devvpl, e, entry);
		/* devvp */
		if (e->devvp) {
			if (e->devvp->v_rdev)
				e->devvp->v_rdev->si_mountpoint = NULL;
			vrele(e->devvp);
		}
		e->devvp = NULL;
		/* path */
		KKASSERT(e->path);
		kfree(e->path, M_HAMMER2);
		e->path = NULL;
		kfree(e, M_HAMMER2);
	}
}

static int
hammer2_verify_volumes_common(const hammer2_volume_t *volumes,
			      const hammer2_volume_data_t *rootvoldata)
{
	const hammer2_volume_t *vol;
	struct partinfo part;
	const char *path;
	char buf[64];
	int i;
	uuid_t uuid;

	/*
	 * check volume header.  A v3 RAID6 array adopts the header with
	 * the newest rz_txg_seq, which belongs to whichever disk that is
	 * (disk 0 may be failed or absent), so it has no root volume id.
	 */
	if (rootvoldata->volu_id != HAMMER2_ROOT_VOLUME &&
	    !(rootvoldata->version >= HAMMER2_VOL_VERSION_RAIDZ2 &&
	      rootvoldata->raid_config.raid_type == HAMMER2_RAID_TYPE_RAID6)) {
		hprintf("volume id %d must be %d\n", rootvoldata->volu_id,
			HAMMER2_ROOT_VOLUME);
		return EINVAL;
	}
	uuid = rootvoldata->fstype;
	snprintf_uuid(buf, sizeof(buf), &uuid); /* takes non-const uuid */
	if (strcmp(buf, HAMMER2_UUID_STRING)) {
		hprintf("volume fstype uuid %s must be %s\n", buf,
			HAMMER2_UUID_STRING);
		return EINVAL;
	}

	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		if (vol->id == -1)
			continue;
		path = vol->dev->path;
		/*
		 * Skip volumes with unavailable devices (degraded mount).
		 * Absent disks have a dummy devvp but open=0.
		 */
		if (!vol->dev->open)
			continue;
		if (vol->offset == (hammer2_off_t)-1) {
			hprintf("%s has bad offset 0x%016jx\n", path,
				(intmax_t)vol->offset);
			return EINVAL;
		}
		if (vol->size == (hammer2_off_t)-1) {
			hprintf("%s has bad size 0x%016jx\n", path,
				(intmax_t)vol->size);
			return EINVAL;
		}
		/* check volume size vs block device size */
		if (VOP_IOCTL(vol->dev->devvp, DIOCGPART, (void*)&part, 0,
			      curthread->td_ucred , NULL) == 0) {
			if (vol->size > part.media_size) {
				hprintf("%s's size 0x%016jx exceeds device size "
					"0x%016jx\n", path, (intmax_t)vol->size,
					part.media_size);
				return EINVAL;
			}
		}
		if (vol->size == 0) {
			hprintf("%s has size of 0\n", path);
			return EINVAL;
		}
	}

	return 0;
}

static int
hammer2_verify_volumes_1(const hammer2_volume_t *volumes,
		         const hammer2_volume_data_t *rootvoldata)
{
	const hammer2_volume_t *vol;
	hammer2_off_t off;
	const char *path;
	int i, nvolumes = 0;

	/* check initialized volume count */
	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		if (vol->id != -1)
			nvolumes++;
	}
	if (nvolumes != 1) {
		hprintf("only 1 volume supported\n");
		return EINVAL;
	}

	/* check volume header */
	if (rootvoldata->nvolumes) {
		hprintf("volume count %d must be 0\n", rootvoldata->nvolumes);
		return EINVAL;
	}
	if (rootvoldata->total_size) {
		hprintf("total size 0x%016jx must be 0\n",
			(intmax_t)rootvoldata->total_size);
		return EINVAL;
	}
	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		off = rootvoldata->volu_loff[i];
		if (off) {
			hprintf("volume offset[%d] 0x%016jx must be 0\n", i,
				(intmax_t)off);
			return EINVAL;
		}
	}

	/* check volume */
	vol = &volumes[HAMMER2_ROOT_VOLUME];
	path = vol->dev->path;
	if (vol->id) {
		hprintf("%s has non zero id %d\n", path, vol->id);
		return EINVAL;
	}
	if (vol->offset) {
		hprintf("%s has non zero offset 0x%016jx\n", path,
			(intmax_t)vol->offset);
		return EINVAL;
	}
	if (vol->size & HAMMER2_VOLUME_ALIGNMASK64) {
		hprintf("%s's size is not 0x%016jx aligned\n", path,
			(intmax_t)HAMMER2_VOLUME_ALIGN);
		return EINVAL;
	}

	return 0;
}

static int
hammer2_verify_volumes_2(const hammer2_volume_t *volumes,
		         const hammer2_volume_data_t *rootvoldata)
{
	const hammer2_volume_t *vol;
	hammer2_off_t off, total_size = 0;
	const char *path;
	int i, nvolumes = 0;

	/* check initialized volume count */
	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		if (vol->id != -1) {
			nvolumes++;
			total_size += vol->size;
		}
	}

	/* check volume header */
	if (rootvoldata->nvolumes != nvolumes) {
		hprintf("volume header requires %d devices, %d specified\n",
			rootvoldata->nvolumes, nvolumes);
		return EINVAL;
	}
	if (rootvoldata->total_size != total_size) {
		hprintf("total size 0x%016jx does not equal sum of volumes 0x%016jx\n",
			rootvoldata->total_size, total_size);
		return EINVAL;
	}
	for (i = 0; i < nvolumes; ++i) {
		off = rootvoldata->volu_loff[i];
		if (off == (hammer2_off_t)-1) {
			hprintf("volume offset[%d] 0x%016jx must not be -1\n",
				i, (intmax_t)off);
			return EINVAL;
		}
	}
	for (i = nvolumes; i < HAMMER2_MAX_VOLUMES; ++i) {
		off = rootvoldata->volu_loff[i];
		if (off != (hammer2_off_t)-1) {
			hprintf("volume offset[%d] 0x%016jx must be -1\n",
				i, (intmax_t)off);
			return EINVAL;
		}
	}

	/* check volumes */
	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		if (vol->id == -1)
			continue;
		path = vol->dev->path;
		/* check offset */
		if (vol->offset & HAMMER2_FREEMAP_LEVEL1_MASK) {
			hprintf("%s's offset 0x%016jx not 0x%016jx aligned\n",
				path, (intmax_t)vol->offset,
				HAMMER2_FREEMAP_LEVEL1_SIZE);
			return EINVAL;
		}
		/* check vs previous volume */
		if (i) {
			if (vol->id <= (vol-1)->id) {
				hprintf("%s has inconsistent id %d\n", path,
					vol->id);
				return EINVAL;
			}
			if (vol->offset != (vol-1)->offset + (vol-1)->size) {
				hprintf("%s has inconsistent offset 0x%016jx\n",
					path, (intmax_t)vol->offset);
				return EINVAL;
			}
		} else { /* first */
			if (vol->offset) {
				hprintf("%s has non zero offset 0x%016jx\n",
					path, (intmax_t)vol->offset);
				return EINVAL;
			}
		}
		/* check size for non-last and last volumes */
		if (i != rootvoldata->nvolumes - 1) {
			if (vol->size < HAMMER2_FREEMAP_LEVEL1_SIZE) {
				hprintf("%s's size must be >= 0x%016jx\n", path,
					(intmax_t)HAMMER2_FREEMAP_LEVEL1_SIZE);
				return EINVAL;
			}
			if (vol->size & HAMMER2_FREEMAP_LEVEL1_MASK) {
				hprintf("%s's size is not 0x%016jx aligned\n",
					path,
					(intmax_t)HAMMER2_FREEMAP_LEVEL1_SIZE);
				return EINVAL;
			}
		} else { /* last */
			if (vol->size & HAMMER2_VOLUME_ALIGNMASK64) {
				hprintf("%s's size is not 0x%016jx aligned\n",
					path,
					(intmax_t)HAMMER2_VOLUME_ALIGN);
				return EINVAL;
			}
		}
	}

	return 0;
}

/*
 * Verify RAID 6 volume configuration.
 * All volumes must exist, minimum 4 disks, raid_config must be valid.
 */
static int
hammer2_verify_volumes_3(const hammer2_volume_t *volumes,
			 const hammer2_volume_data_t *rootvoldata)
{
	const hammer2_raid_config_t *rc = &rootvoldata->raid_config;
	const hammer2_volume_t *vol;
	int i, nvolumes = 0;
	hammer2_off_t min_size = (hammer2_off_t)-1;

	/* count present (open) volumes */
	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		if (vol->id != -1 && vol->dev && vol->dev->open) {
			nvolumes++;
			if (vol->size < min_size)
				min_size = vol->size;
		}
	}

	if (rc->raid_type != HAMMER2_RAID_TYPE_RAID6) {
		hprintf("RAID6 version but raid_type is %d\n", rc->raid_type);
		return EINVAL;
	}
	if (rc->ndisks < HAMMER2_RAID6_MIN_DISKS) {
		hprintf("RAID6 requires at least %d disks, have %d\n",
			HAMMER2_RAID6_MIN_DISKS, rc->ndisks);
		return EINVAL;
	}
	if (nvolumes > rc->ndisks || nvolumes < rc->ndisks - 2) {
		hprintf("RAID6 requires %d-%d disks, %d found\n",
			rc->ndisks - 2, rc->ndisks, nvolumes);
		return EINVAL;
	}
	if (nvolumes < rc->ndisks) {
		hprintf("RAID6 degraded mount: %d of %d disks present\n",
			nvolumes, rc->ndisks);
	}
	if (rc->ndata != rc->ndisks - 2) {
		hprintf("ndata %d inconsistent with ndisks %d\n",
			rc->ndata, rc->ndisks);
		return EINVAL;
	}
	if (rc->stripe_unit != HAMMER2_PBUFSIZE) {
		hprintf("stripe_unit 0x%jx must be 0x%x\n",
			(intmax_t)rc->stripe_unit, HAMMER2_PBUFSIZE);
		return EINVAL;
	}
	if (rootvoldata->volu_id >= rc->ndisks) {
		hprintf("root volume id %d exceeds ndisks %d\n",
			rootvoldata->volu_id, rc->ndisks);
		return EINVAL;
	}

	/*
	 * Each disk's volu_id must be within the array bounds.
	 * hammer2_init_volumes assigns disks to volumes[volu_id] slots,
	 * so a volu_id >= ndisks would index outside the active range.
	 */
	for (i = 0; i < HAMMER2_MAX_VOLUMES; i++) {
		vol = &volumes[i];
		if (vol->id != -1 && vol->dev && vol->dev->open &&
		    vol->id >= rc->ndisks) {
			hprintf("disk with volu_id %d exceeds ndisks %d\n",
				vol->id, rc->ndisks);
			return EINVAL;
		}
	}

	return 0;
}

static int
hammer2_verify_volumes(const hammer2_volume_t *volumes,
		       const hammer2_volume_data_t *rootvoldata)
{
	int error;

	error = hammer2_verify_volumes_common(volumes, rootvoldata);
	if (error)
		return error;

	if (rootvoldata->version >= HAMMER2_VOL_VERSION_RAIDZ2)
		return hammer2_verify_volumes_3(volumes, rootvoldata);
	else if (rootvoldata->version >= HAMMER2_VOL_VERSION_MULTI_VOLUMES)
		return hammer2_verify_volumes_2(volumes, rootvoldata);
	else
		return hammer2_verify_volumes_1(volumes, rootvoldata);
}

/*
 * Per-zone summary of one disk's volume headers, kept so the v3 quorum
 * can count a disk for every TXG seq it holds, not just its newest.
 */
typedef struct hammer2_volzone {
	int		valid;
	int		volu_id;
	uint64_t	seq;		/* rz_txg_seq */
	uint64_t	mirror_tid;
	hammer2_off_t	volu_size;
	int		raid6;		/* v3 RAID6 header */
	uuid_t		fsid;
} hammer2_volzone_t;

/*
 * Read and verify volume header copy 'i' of a device into *voldata.
 * Returns 0 if it is valid, else -1.
 */
static int
hammer2_read_volume_zone(struct vnode *devvp, const char *path, int i,
			 hammer2_volume_data_t *voldata)
{
	hammer2_volume_data_t *vd;
	struct buf *bp = NULL;
	hammer2_crc32_t crc0, crc1;

	if (bread(devvp, i * HAMMER2_ZONE_BYTES64, HAMMER2_VOLUME_BYTES,
		  &bp)) {
		brelse(bp);
		return -1;
	}

	vd = (struct hammer2_volume_data *)bp->b_data;
	/* verify volume header magic */
	if ((vd->magic != HAMMER2_VOLUME_ID_HBO) &&
	    (vd->magic != HAMMER2_VOLUME_ID_ABO)) {
		hprintf("%s #%d: bad magic\n", path, i);
		goto bad;
	}

	if (vd->magic == HAMMER2_VOLUME_ID_ABO) {
		/* XXX: Reversed-endianness filesystem */
		hprintf("%s #%d: reverse-endian filesystem detected\n",
			path, i);
		goto bad;
	}

	/* verify volume header CRC's */
	crc0 = vd->icrc_sects[HAMMER2_VOL_ICRC_SECT0];
	crc1 = hammer2_icrc32(bp->b_data + HAMMER2_VOLUME_ICRC0_OFF,
			      HAMMER2_VOLUME_ICRC0_SIZE);
	if (crc0 != crc1) {
		hprintf("%s #%d: volume header crc mismatch sect0 %08x/%08x\n",
			path, i, crc0, crc1);
		goto bad;
	}
	crc0 = vd->icrc_sects[HAMMER2_VOL_ICRC_SECT1];
	crc1 = hammer2_icrc32(bp->b_data + HAMMER2_VOLUME_ICRC1_OFF,
			      HAMMER2_VOLUME_ICRC1_SIZE);
	if (crc0 != crc1) {
		hprintf("%s #%d: volume header crc mismatch sect1 %08x/%08x\n",
			path, i, crc0, crc1);
		goto bad;
	}
	crc0 = vd->icrc_volheader;
	crc1 = hammer2_icrc32(bp->b_data + HAMMER2_VOLUME_ICRCVH_OFF,
			      HAMMER2_VOLUME_ICRCVH_SIZE);
	if (crc0 != crc1) {
		hprintf("%s #%d: volume header crc mismatch vh %08x/%08x\n",
			path, i, crc0, crc1);
		goto bad;
	}

	*voldata = *vd;
	brelse(bp);
	return 0;
bad:
	brelse(bp);
	return -1;
}

/*
 * Returns zone# of returned volume header or < 0 on failure.
 *
 * There are up to 4 copies of the volume header (syncs iterate between
 * them so there is no single master).  The newest valid copy is
 * returned: by rz_txg_seq on a v3 RAID6 volume (mirror_tid also moves
 * with writes that do not commit a header), else by mirror_tid.  If
 * zones is not NULL it receives a summary of every copy.
 */
static int
hammer2_read_volume_header(struct vnode *devvp, const char *path,
			   hammer2_volume_data_t *voldata,
			   hammer2_volzone_t *zones)
{
	hammer2_volume_data_t *vd;
	hammer2_volzone_t zs[HAMMER2_NUM_VOLHDRS];
	int zone = -1;
	int ref = -1;
	int better;
	int i, j, n;

	/*
	 * Pass 1: read and summarize every copy.
	 */
	bzero(zs, sizeof(zs));
	vd = kmalloc(sizeof(*vd), M_HAMMER2, M_WAITOK);
	for (i = 0; i < HAMMER2_NUM_VOLHDRS; ++i) {
		if (hammer2_read_volume_zone(devvp, path, i, vd) < 0)
			continue;
		zs[i].valid = 1;
		zs[i].volu_id = vd->volu_id;
		zs[i].volu_size = vd->volu_size;
		zs[i].seq = vd->raid_config.rz_txg_seq;
		zs[i].mirror_tid = vd->mirror_tid;
		zs[i].fsid = vd->fsid;
		zs[i].raid6 = (vd->version >= HAMMER2_VOL_VERSION_RAIDZ2 &&
			       vd->raid_config.raid_type ==
				HAMMER2_RAID_TYPE_RAID6);
	}
	kfree(vd, M_HAMMER2);

	/*
	 * All header copies of a device must belong to one filesystem.
	 * A stale copy from an earlier filesystem on the same device (a
	 * smaller newfs, or a disk reused from a larger one) carries a
	 * different fsid and may even have a newer sequence.  newfs always
	 * writes zone 0, so its fsid is the reference.  If zone 0 is not
	 * valid, take the fsid most copies agree on, the one holding the
	 * lowest zone on a tie.
	 */
	if (zs[0].valid) {
		ref = 0;
	} else {
		int best = 0;

		for (i = 1; i < HAMMER2_NUM_VOLHDRS; ++i) {
			if (!zs[i].valid)
				continue;
			n = 0;
			for (j = 1; j < HAMMER2_NUM_VOLHDRS; ++j) {
				if (zs[j].valid &&
				    bcmp(&zs[j].fsid, &zs[i].fsid,
					 sizeof(zs[i].fsid)) == 0)
					++n;
			}
			if (n > best) {
				best = n;
				ref = i;
			}
		}
	}
	for (i = 0; i < HAMMER2_NUM_VOLHDRS; ++i) {
		if (!zs[i].valid || i == ref)
			continue;
		if (bcmp(&zs[i].fsid, &zs[ref].fsid, sizeof(zs[i].fsid)) ||
		    zs[i].volu_id != zs[ref].volu_id) {
			hprintf("%s #%d: header belongs to another "
				"filesystem (fsid/volume id differs from "
				"#%d); ignored\n", path, i, ref);
			zs[i].valid = 0;
		}
	}

	/*
	 * Pass 2: pick the newest remaining copy.
	 */
	for (i = 0; i < HAMMER2_NUM_VOLHDRS; ++i) {
		if (!zs[i].valid)
			continue;
		if (zone == -1) {
			better = 1;
		} else if (zs[zone].raid6 && zs[i].raid6) {
			better = zs[zone].seq < zs[i].seq;
		} else {
			better = zs[zone].mirror_tid < zs[i].mirror_tid;
		}
		if (better)
			zone = i;
	}

	/*
	 * A copy beyond the end of the volume the newest header describes
	 * cannot have been written by that filesystem.
	 */
	if (zone != -1) {
		for (i = 0; i < HAMMER2_NUM_VOLHDRS; ++i) {
			if (!zs[i].valid || i == zone)
				continue;
			if ((hammer2_off_t)i * HAMMER2_ZONE_BYTES64 >=
			    zs[zone].volu_size) {
				hprintf("%s #%d: header lies beyond volume "
					"size 0x%jx; ignored\n", path, i,
					(uintmax_t)zs[zone].volu_size);
				zs[i].valid = 0;
			}
		}
	}

	if (zones)
		bcopy(zs, zones, sizeof(zs));
	if (zone == -1) {
		hprintf("%s has no valid volume headers\n", path);
		return -EINVAL;
	}

	vd = kmalloc(sizeof(*vd), M_HAMMER2, M_WAITOK);
	if (hammer2_read_volume_zone(devvp, path, zone, vd) < 0) {
		kfree(vd, M_HAMMER2);
		hprintf("%s #%d: header unreadable on second read\n",
			path, zone);
		return -EINVAL;
	}
	*voldata = *vd;
	kfree(vd, M_HAMMER2);
	return zone;
}

/*
 * Find a valid header zone of volume 'id' carrying v3 seq 'seq' and the
 * array's fsid.  Returns the zone number or -1.
 */
static int
hammer2_volzone_find(const hammer2_volzone_t *zones, int id,
		     const uuid_t *fsid, uint64_t seq)
{
	int i;

	for (i = 0; i < HAMMER2_NUM_VOLHDRS; ++i) {
		if (zones[i].valid && zones[i].volu_id == id &&
		    zones[i].seq == seq &&
		    bcmp(&zones[i].fsid, fsid, sizeof(*fsid)) == 0)
			return i;
	}
	return -1;
}

static void
hammer2_print_uuid_mismatch(uuid_t *uuid1, uuid_t *uuid2, const char *id)
{
	char buf1[64], buf2[64];

	snprintf_uuid(buf1, sizeof(buf1), uuid1);
	snprintf_uuid(buf2, sizeof(buf2), uuid2);

	hprintf("volume %s uuid mismatch %s vs %s\n", id, buf1, buf2);
}

int
hammer2_init_volumes(struct mount *mp, hammer2_devvp_list_t *devvpl,
		     hammer2_volume_t *volumes,
		     hammer2_volume_data_t *rootvoldata,
		     int *rootvolzone,
		     struct vnode **rootvoldevvp)
{
	hammer2_devvp_t *e;
	hammer2_volume_data_t *voldata;
	hammer2_volume_t *vol;
	struct vnode *devvp;
	const char *path;
	uuid_t fsid, fstype;
	int i, zone, error = 0, version = -1, nvolumes = 0;
	/*
	 * J2-full: per-disk v3 sequence numbers captured during the
	 * read loop; resolved into a majority-supported target seqno
	 * after the loop completes.  Indexed by voldata->volu_id.
	 */
	uint64_t disk_seqs[HAMMER2_MAX_VOLUMES];
	int disk_seen[HAMMER2_MAX_VOLUMES];
	hammer2_volzone_t zi[HAMMER2_NUM_VOLHDRS];
	hammer2_volzone_t (*zones)[HAMMER2_NUM_VOLHDRS];

	bzero(disk_seqs, sizeof(disk_seqs));
	bzero(disk_seen, sizeof(disk_seen));

	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		vol->dev = NULL;
		vol->id = -1;
		vol->offset = (hammer2_off_t)-1;
		vol->size = (hammer2_off_t)-1;
	}

	voldata = kmalloc(sizeof(*voldata), M_HAMMER2, M_WAITOK | M_ZERO);
	zones = kmalloc(sizeof(*zones) * HAMMER2_MAX_VOLUMES, M_HAMMER2,
			M_WAITOK | M_ZERO);
	bzero(&fsid, sizeof(fsid));
	bzero(&fstype, sizeof(fstype));
	bzero(rootvoldata, sizeof(*rootvoldata));

	/*
	 * Count total entries to detect multi-device configurations.
	 */
	{
		int nentries = 0;
		TAILQ_FOREACH(e, devvpl, entry)
			nentries++;
		nvolumes = nentries; /* reuse, reset below */
	}

	TAILQ_FOREACH(e, devvpl, entry) {
		devvp = e->devvp;
		path = e->path;

		/*
		 * Skip devices that failed lookup or open (degraded mount).
		 * These will be assigned to uninitialized volume slots below.
		 */
		if (devvp == NULL || !e->open) {
			hprintf("\"%s\" skipped (device unavailable)\n", path);
			continue;
		}

		/* returns negative error or positive zone# */
		bzero(zi, sizeof(zi));
		error = hammer2_read_volume_header(devvp, path, voldata, zi);
		if (error < 0) {
			/*
			 * For multi-device RAID, tolerate volume header
			 * read failures.  The device may exist (e.g.,
			 * deconfigured vn device) but have no data.
			 * Mark it as unavailable and continue.
			 */
			if (nvolumes > 1) {
				hprintf("%s: volume header unreadable, "
					"treating as failed disk\n", path);
				/*
				 * Close the device since we can't use it.
				 */
				vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
				VOP_CLOSE(devvp,
					  FREAD | FWRITE, NULL);
				vn_unlock(devvp);
				e->open = 0;
				error = 0;
				continue;
			}
			hprintf("failed to read %s's volume header\n", path);
			error = -error;
			goto done;
		}
		zone = error;
		error = 0; /* reset error */

		if (voldata->volu_id >= HAMMER2_MAX_VOLUMES) {
			hprintf("%s has bad volume id %d\n", path,
				voldata->volu_id);
			error = EINVAL;
			goto done;
		}
		vol = &volumes[voldata->volu_id];
		if (vol->id != -1) {
			hprintf("volume id %d already initialized\n",
				voldata->volu_id);
			error = EINVAL;
			goto done;
		}
		/* all headers must have the same version, nvolumes and uuid */
		if (version == -1) {
			version = voldata->version;
			nvolumes = voldata->nvolumes;
			fsid = voldata->fsid;
			fstype = voldata->fstype;
		} else {
			if (version != (int)voldata->version) {
				hprintf("volume version mismatch %d vs %d\n",
					version, (int)voldata->version);
				error = ENXIO;
				goto done;
			}
			if (nvolumes != voldata->nvolumes) {
				hprintf("volume count mismatch %d vs %d\n",
					nvolumes, voldata->nvolumes);
				error = ENXIO;
				goto done;
			}
			if (bcmp(&fsid, &voldata->fsid, sizeof(fsid))) {
				hammer2_print_uuid_mismatch(&fsid,
							    &voldata->fsid, "fsid");
				error = ENXIO;
				goto done;
			}
			if (bcmp(&fstype, &voldata->fstype, sizeof(fstype))) {
				hammer2_print_uuid_mismatch(&fstype,
							    &voldata->fstype, "fstype");
				error = ENXIO;
				goto done;
			}
		}
		if (version < HAMMER2_VOL_VERSION_MIN ||
		    version > HAMMER2_VOL_VERSION_WIP) {
			hprintf("bad volume version %d\n", version);
			error = EINVAL;
			goto done;
		}

		/*
		 * v3 RAIDZ2-native: every disk carries the same array UUID
		 * (mkfs writes voldata.fsid identically into every disk).
		 * Per-disk rz_array_uuid is generated at format time and
		 * must match what we already verified via voldata.fsid above.
		 * rz_disk_id must match volu_id; rz_ndisks must agree with
		 * raid_config.ndisks.
		 *
		 * Full majority-quorum + multi-TXG rollback (volhdr_quorum.md)
		 * is deferred; today we log per-disk rz_txg_seq and any
		 * mismatched UUIDs.  Mount-time selection of the
		 * highest-seqno root voldata is a follow-up.
		 */
		if (voldata->version >= HAMMER2_VOL_VERSION_RAIDZ2 &&
		    voldata->raid_config.raid_type ==
		     HAMMER2_RAID_TYPE_RAID6) {
			const hammer2_raid_config_t *vrc =
			    &voldata->raid_config;
			if (bcmp(vrc->rz_array_uuid, &voldata->fsid,
				 sizeof(vrc->rz_array_uuid)) != 0) {
				hprintf("%s: rz_array_uuid does not match "
					"voldata.fsid; refusing\n", path);
				error = ENXIO;
				goto done;
			}
			if (vrc->rz_disk_id != voldata->volu_id) {
				hprintf("%s: rz_disk_id %u != volu_id %u\n",
					path, vrc->rz_disk_id,
					voldata->volu_id);
				error = EINVAL;
				goto done;
			}
			if (vrc->rz_ndisks != vrc->ndisks) {
				hprintf("%s: rz_ndisks %u != ndisks %u\n",
					path, vrc->rz_ndisks, vrc->ndisks);
				error = EINVAL;
				goto done;
			}
			disk_seqs[voldata->volu_id] = vrc->rz_txg_seq;
			disk_seen[voldata->volu_id] = 1;
			bcopy(zi, zones[voldata->volu_id], sizeof(zi));
			hprintf("%s: v3 RAID6 disk %u/%u txg_seq %ju\n",
				path, vrc->rz_disk_id, vrc->rz_ndisks,
				(uintmax_t)vrc->rz_txg_seq);
		}

		/* all per-volume tests passed */
		vol->dev = e;
		vol->id = voldata->volu_id;
		vol->offset = voldata->volu_loff[vol->id];
		vol->size = voldata->volu_size;
		/*
		 * Select the disk whose voldata becomes rootvoldata.
		 *
		 * J2-full: under v3 RAID6, prefer whichever disk has the
		 * highest rz_txg_seq so the in-memory state reflects the
		 * most-recently committed TXG.  Otherwise (v1/v2/v3) keep
		 * the legacy "first ROOT_VOLUME wins, else first present
		 * disk" behavior.
		 */
		if (voldata->version >= HAMMER2_VOL_VERSION_RAIDZ2 &&
		    voldata->raid_config.raid_type ==
		     HAMMER2_RAID_TYPE_RAID6) {
			/*
			 * On a tie prefer the lowest disk id, so the
			 * choice does not depend on the order of the
			 * mount spec.  Older newfs_hammer2 wrote the
			 * sroot blockset only into disk 0's header.
			 */
			if (*rootvoldevvp == NULL ||
			    voldata->raid_config.rz_txg_seq >
			     rootvoldata->raid_config.rz_txg_seq ||
			    (voldata->raid_config.rz_txg_seq ==
			      rootvoldata->raid_config.rz_txg_seq &&
			     voldata->volu_id < rootvoldata->volu_id)) {
				bcopy(voldata, rootvoldata,
				      sizeof(*rootvoldata));
				*rootvolzone = zone;
				*rootvoldevvp = e->devvp;
			}
		} else if (vol->id == HAMMER2_ROOT_VOLUME) {
			bcopy(voldata, rootvoldata, sizeof(*rootvoldata));
			*rootvolzone = zone;
			KKASSERT(*rootvoldevvp == NULL);
			*rootvoldevvp = e->devvp;
		} else if (*rootvoldevvp == NULL) {
			/*
			 * Root volume disk is absent (degraded mount).
			 * Use this disk's header as rootvoldata since
			 * all v3 RAID6 disks carry the same metadata.
			 */
			bcopy(voldata, rootvoldata, sizeof(*rootvoldata));
			*rootvolzone = zone;
			*rootvoldevvp = e->devvp;
		}
		devvp->v_rdev->si_mountpoint = mp;
		hprintf("\"%s\" zone=%d id=%d offset=0x%016jx size=0x%016jx\n",
			path, zone, vol->id, (intmax_t)vol->offset,
			(intmax_t)vol->size);
	}

	/*
	 * v3 RAID6 quorum on the TXG seq (docs/volhdr_quorum.md).
	 *
	 * The headers of a TXG are written one disk after another, so a
	 * crash can leave the disks at T+1 and T.  A disk that reached T+1
	 * still holds its T header in another zone, so a disk votes for
	 * every seq that one of its valid zones carries.  The mount takes
	 * the highest seq a majority supports.  Stepping back one TXG is
	 * the normal outcome of such a crash and needs no authorization;
	 * deeper rollbacks need vfs.hammer2.j2_allow_rollback.
	 *
	 * A disk without a zone at the chosen seq is behind: its columns
	 * for that TXG may be missing.  It is marked FAILED in the header
	 * we mount with (the next commit persists that) until it is
	 * resilvered.  A disk with a newer zone (an orphan T+1 header after
	 * a rollback) is fine: only the chosen zone is ever used, and the
	 * next commit writes its volume header into the zone after the
	 * chosen one on every online disk, which is where the orphan is.
	 */
	if (!error &&
	    rootvoldata->version >= HAMMER2_VOL_VERSION_RAIDZ2 &&
	    rootvoldata->raid_config.raid_type ==
	     HAMMER2_RAID_TYPE_RAID6) {
		hammer2_raid_config_t *rrc = &rootvoldata->raid_config;
		uint32_t ndisks = rrc->ndisks;
		uint32_t electorate = 0;
		uint32_t majority;
		uint32_t nsupport;
		uint32_t nfailed;
		uint64_t target = rrc->rz_txg_seq;	/* newest seen */
		uint64_t chosen = target;
		uint64_t lowest = (uint64_t)-1;
		uint32_t seen_count = 0;
		int forced = 0;
		uint32_t rollback_max = (uint32_t)
		    (hammer2_j2_rollback_max > 0 ?
		     hammer2_j2_rollback_max : 8);
		int j;

		/*
		 * Disks the newest header marks FAILED stopped receiving
		 * header writes when they failed, so their seqs lag by
		 * design.  They do not vote.  The rest must reach a
		 * majority of themselves and at least ndisks - 2 (the
		 * disks needed to read the data at all).
		 */
		for (j = 0; j < (int)ndisks && j < HAMMER2_MAX_VOLUMES; j++) {
			if (rrc->disk_state[j] == HAMMER2_RAID6_DISK_FAILED)
				disk_seen[j] = 0;
			else
				electorate++;
		}
		majority = electorate / 2 + 1;
		if (majority < ndisks - 2)
			majority = ndisks - 2;

		for (j = 0; j < HAMMER2_MAX_VOLUMES; j++) {
			if (!disk_seen[j])
				continue;
			seen_count++;
			if (disk_seqs[j] < lowest)
				lowest = disk_seqs[j];
		}

		/*
		 * Two members missing that no header calls FAILED (unplugged
		 * or not unlocked while the array was down): the rest are
		 * not a majority, and nothing here can tell whether the
		 * missing pair went on without them (a split brain, if both
		 * halves were mounted on their own).  RAID6 can still read
		 * everything, so vfs.hammer2.quorum_force=1 lets one mount go
		 * ahead, as long as ndisks - 2 members are present and all of
		 * them support the chosen seq (the vote below then needs
		 * every one of them).  The missing members are marked FAILED
		 * as with any absent disk, so a later mount with them
		 * resilvers them rather than trusting them.  The sysctl is
		 * cleared here, so it authorizes one mount.
		 */
		if (seen_count < majority && seen_count >= ndisks - 2 &&
		    hammer2_quorum_force) {
			hammer2_quorum_force = 0;
			forced = 1;
			hprintf("v3 quorum: vfs.hammer2.quorum_force: mounting "
				"with %u of %u disks (a majority is %u); the "
				"missing disks will be marked failed\n",
				seen_count, ndisks, majority);
			majority = seen_count;
		}

		for (;;) {
			nsupport = 0;
			for (j = 0; j < HAMMER2_MAX_VOLUMES; j++) {
				if (disk_seen[j] &&
				    hammer2_volzone_find(zones[j], j, &fsid,
							 chosen) >= 0)
					nsupport++;
			}
			if (nsupport >= majority)
				break;
			if (chosen == 0 || target - chosen >= rollback_max) {
				hprintf("v3 quorum: no majority within "
					"%u-TXG rollback limit "
					"(newest seq %ju, lowest %ju, "
					"%u disks seen of %u, need %u)\n",
					rollback_max,
					(uintmax_t)target,
					(uintmax_t)lowest,
					seen_count, ndisks, majority);
				if (!forced && seen_count < majority &&
				    seen_count >= ndisks - 2) {
					hprintf("v3 quorum: if the missing "
						"disks are gone and were not "
						"mounted without these, set "
						"vfs.hammer2.quorum_force=1 "
						"and mount again\n");
				}
				error = ENXIO;
				goto done;
			}
			chosen--;
		}

		if (chosen != target) {
			int zn = -1;

			if (target - chosen > 1 && !hammer2_j2_allow_rollback) {
				hprintf("v3 quorum: would roll back "
					"%ju -> %ju (%u/%u disks support "
					"it); refusing.  Set "
					"vfs.hammer2.j2_allow_rollback=1 to "
					"authorize and accept the loss of "
					"writes between those TXGs.\n",
					(uintmax_t)target, (uintmax_t)chosen,
					nsupport, ndisks);
				error = ENXIO;
				goto done;
			}
			hprintf("v3 quorum: rolling back %ju -> %ju "
				"(%u/%u disks support seq %ju)\n",
				(uintmax_t)target, (uintmax_t)chosen,
				nsupport, ndisks, (uintmax_t)chosen);

			/*
			 * Mount with the header of the chosen seq, read
			 * from the lowest supporting disk.  The extent
			 * table, disk_state etc. all come from that copy.
			 */
			for (j = 0; j < HAMMER2_MAX_VOLUMES; j++) {
				if (!disk_seen[j])
					continue;
				zn = hammer2_volzone_find(zones[j], j, &fsid,
							  chosen);
				if (zn >= 0)
					break;
			}
			KKASSERT(j < HAMMER2_MAX_VOLUMES);
			e = volumes[j].dev;
			if (hammer2_read_volume_zone(e->devvp, e->path, zn,
						     rootvoldata) < 0) {
				hprintf("v3 quorum: cannot re-read header "
					"%d of %s\n", zn, e->path);
				error = ENXIO;
				goto done;
			}
			*rootvolzone = zn;
			*rootvoldevvp = e->devvp;
		}

		/*
		 * Disks that do not support the chosen seq are behind and
		 * need a resilver.  Count them with the disks already
		 * failed and the ones absent; more than two is more than
		 * RAID6 can carry.
		 */
		nfailed = 0;
		for (j = 0; j < (int)ndisks && j < HAMMER2_MAX_VOLUMES; j++) {
			if (rrc->disk_state[j] == HAMMER2_RAID6_DISK_FAILED) {
				nfailed++;
				continue;
			}
			for (i = 0; i < HAMMER2_NUM_VOLHDRS; i++) {
				if (zones[j][i].valid)
					break;
			}
			if (i == HAMMER2_NUM_VOLHDRS) {	/* absent */
				nfailed++;
				continue;
			}
			if (hammer2_volzone_find(zones[j], j, &fsid,
						 chosen) >= 0)
				continue;
			hprintf("v3 quorum: disk %d newest seq %ju is below "
				"%ju; marking it failed (needs resilver)\n",
				j, (uintmax_t)disk_seqs[j],
				(uintmax_t)chosen);
			rrc->disk_state[j] = HAMMER2_RAID6_DISK_FAILED;
			rrc->flags |= HAMMER2_RAID6_FLAG_DEGRADED;
			nfailed++;
		}
		if (nfailed > 2) {
			hprintf("v3 quorum: %u of %u disks failed, absent or "
				"behind seq %ju; more than RAID6 can "
				"recover\n", nfailed, ndisks,
				(uintmax_t)chosen);
			error = ENXIO;
			goto done;
		}
	}

	/*
	 * For RAID6 degraded mounts: assign unavailable device entries
	 * to uninitialized volume slots so vol->dev is non-NULL for all
	 * volumes.  This allows code that accesses vol->dev->path or
	 * vol->dev->open to work without NULL checks everywhere.
	 */
	if (!error && rootvoldata->version >= HAMMER2_VOL_VERSION_RAIDZ2) {
		hammer2_raid_config_t *rc = &rootvoldata->raid_config;
		int slot;

		e = TAILQ_FIRST(devvpl);
		for (slot = 0; slot < rc->ndisks; slot++) {
			vol = &volumes[slot];
			if (vol->id != -1)
				continue;
			/*
			 * Find the next unavailable entry.  A disk left
			 * out of the mount spec has none; give it a
			 * placeholder so its slot still maps its offsets.
			 */
			while (e != NULL && e->devvp != NULL && e->open)
				e = TAILQ_NEXT(e, entry);
			if (e == NULL) {
				hprintf("RAID6 disk %d not in the mount "
					"spec\n", slot);
				e = hammer2_add_absent_devvp(devvpl,
							     "(missing)");
				if (e == NULL) {
					error = ENOMEM;
					break;
				}
			}
			vol->dev = e;
			vol->id = slot;
			/*
			 * Use volume geometry from rootvoldata since we
			 * can't read this disk's header.
			 */
			vol->offset = rootvoldata->volu_loff[slot];
			vol->size = rootvoldata->volu_size;
			hprintf("\"%s\" id=%d assigned as failed "
				"(degraded mount)\n", e->path, slot);
			e = TAILQ_NEXT(e, entry);
		}
	}
done:
	if (!error) {
		if (!rootvoldata->version) {
			hprintf("root volume not found\n");
			error = EINVAL;
		}
		if (!error)
			error = hammer2_verify_volumes(volumes, rootvoldata);
	}
	kfree(voldata, M_HAMMER2);
	kfree(zones, M_HAMMER2);

	return error;
}

hammer2_volume_t*
hammer2_get_volume(hammer2_dev_t *hmp, hammer2_off_t offset)
{
	hammer2_volume_t *vol, *ret = NULL;
	int i;

	offset &= ~HAMMER2_OFF_MASK_RADIX;

	/* locking is unneeded until volume-add support */
	//hammer2_voldata_lock(hmp);
	/* do binary search if users really use this many supported volumes */
	for (i = 0; i < hmp->nvolumes; ++i) {
		vol = &hmp->volumes[i];
		if ((offset >= vol->offset) &&
		    (offset < vol->offset + vol->size)) {
			ret = vol;
			break;
		}
	}
	//hammer2_voldata_unlock(hmp);

	if (!ret)
		panic("no volume for offset 0x%016jx", (intmax_t)offset);

	KKASSERT(ret);
	KKASSERT(ret->dev);
	KKASSERT(ret->dev->devvp);
	KKASSERT(ret->dev->path);

	return ret;
}

/*
 * Mark the space map page holding `slot` stale in both copies.  Caller
 * holds stripe_bitmap_spin.
 */
static __inline void
hammer2_raid6_sm_touch(hammer2_dev_t *hmp, uint64_t slot)
{
	hmp->sm_dirty[slot >> HAMMER2_SM_PAGE_RADIX] = 3;
}

/*
 * Blockref-walk reconstruction of the v3 space map.
 *
 * Called from vfs_mount when hammer2_raid6_sm_read found no valid
 * copy.  Walks the on-disk chain tree from hmp->vchain and counts every
 * reachable DATA/DIRENT blockref in its row.  Both copies are then
 * rewritten whole by the next two flushes.
 */
/*
 * Per-bref accounting at walker time.  Each live DATA/DIRENT bref
 * contributes one column to its row; the bitmap bit is set iff any
 * bref uses the slot.  6C packing depends on this — under-counting would let the
 * allocator reuse a slot that still has live cols.
 */
/*
 * The space map slot of a v3 DATA/DIRENT blockref.  Returns 0 for any
 * other blockref.
 */
static int
hammer2_raid6_bref_slot(hammer2_dev_t *hmp, const hammer2_blockref_t *bref,
			uint64_t *slotp)
{
	hammer2_off_t phys_off;
	uint64_t slot;

	if (bref->type != HAMMER2_BREF_TYPE_DATA &&
	    bref->type != HAMMER2_BREF_TYPE_DIRENT)
		return 0;
	phys_off = bref->data_off & ~HAMMER2_OFF_MASK_RADIX;
	if (phys_off < HAMMER2_ZONE_SEG64)
		return 0;
	slot = hammer2_raid6_slot(phys_off, hmp->raid_config.stripe_unit);
	if (slot >= hmp->stripe_num_slots)
		return 0;
	*slotp = slot;
	return 1;
}

static int
hammer2_raid6_record_bref(hammer2_dev_t *hmp, const hammer2_blockref_t *bref)
{
	uint64_t slot;

	if (!hammer2_raid6_bref_slot(hmp, bref, &slot))
		return 0;

	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	hmp->stripe_bitmap[slot / 8] |= (uint8_t)(1 << (slot % 8));
	if (slot >= hmp->stripe_cursor)
		hmp->stripe_cursor = slot + 1;
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	return 0;
}

static int
hammer2_raid6_walk_chain(hammer2_dev_t *hmp, hammer2_chain_t *parent)
{
	hammer2_chain_t *chain = NULL;
	hammer2_blockref_t bref;
	int first = 1;
	int error;

	for (;;) {
		error = hammer2_chain_scan(parent, &chain, &bref, &first,
					   HAMMER2_LOOKUP_ALWAYS);
		if (error & HAMMER2_ERROR_EOF) {
			error = 0;
			break;
		}
		if (error)
			break;

		(void)hammer2_raid6_record_bref(hmp, &bref);

		if (chain) {
			error = hammer2_raid6_walk_chain(hmp, chain);
			if (error)
				break;
		}
	}
	if (chain) {
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	}
	return error;
}

int
hammer2_raid6_rebuild_stripe_bitmap(hammer2_dev_t *hmp)
{
	int error;

	KKASSERT(hammer2_raid6_v3(hmp));
	KKASSERT(hmp->stripe_bitmap != NULL);

	bzero(hmp->stripe_bitmap, hmp->stripe_bitmap_size);
	hmp->stripe_cursor = 0;

	hammer2_chain_lock(&hmp->vchain, HAMMER2_RESOLVE_ALWAYS);
	error = hammer2_raid6_walk_chain(hmp, &hmp->vchain);
	hammer2_chain_unlock(&hmp->vchain);
	hammer2_raid6_sm_dirty_all(hmp);
	return error;
}

/*
 * Check the stripe layout recorded in the volume header and allocate
 * the in-memory space map.  Returns EINVAL for a v3 volume made before
 * the layout (docs/capacity.md); it has to be re-made.
 */
int
hammer2_raid6_sm_init(hammer2_dev_t *hmp)
{
	hammer2_raid_config_t *rc = &hmp->raid_config;
	uint64_t nslots = rc->rz_num_slots;
	uint64_t npages;
	uint64_t slot;

	if (rc->rz_layout < HAMMER2_RZ_LAYOUT_MIN ||
	    rc->rz_layout > HAMMER2_RZ_LAYOUT) {
		kprintf("hammer2: RAID6 v3 volume has stripe layout %u, "
			"this kernel handles %u..%u; re-run newfs_hammer2 "
			"or use a newer kernel\n",
			rc->rz_layout, HAMMER2_RZ_LAYOUT_MIN,
			HAMMER2_RZ_LAYOUT);
		return EINVAL;
	}
	npages = (nslots + HAMMER2_SM_PAGE_SLOTS - 1) / HAMMER2_SM_PAGE_SLOTS;
	if (nslots == 0 || npages != rc->rz_sm_pages ||
	    npages > HAMMER2_SM_MAX_PAGES ||
	    rc->rz_sm_copy != (npages + 1) * HAMMER2_SM_PAGE ||
	    hmp->md_nextents == 0) {
		kprintf("hammer2: RAID6 v3 space map geometry invalid "
			"(slots %ju pages %u copy %ju extents %u)\n",
			(uintmax_t)nslots, rc->rz_sm_pages,
			(uintmax_t)rc->rz_sm_copy, hmp->md_nextents);
		return EINVAL;
	}

	hmp->stripe_num_slots = nslots;
	hmp->sm_npages = (uint32_t)npages;
	hmp->stripe_bitmap_size = (size_t)((nslots + 7) / 8);
	/*
	 * The allocator scans the bitmap and the data mask 64 bits at a
	 * time: round the allocation up so the last word is readable.
	 */
	hmp->stripe_bitmap = kmalloc(roundup2(hmp->stripe_bitmap_size, 8),
				     M_HAMMER2, M_WAITOK | M_ZERO);
	hmp->stripe_data_mask = kmalloc(roundup2(hmp->stripe_bitmap_size, 8),
					M_HAMMER2, M_WAITOK | M_ZERO);
	hmp->stripe_data_slots = 0;
	for (slot = 0; slot < nslots; slot++) {
		if (hammer2_raid6_slot_is_data(hmp, slot)) {
			setbit(hmp->stripe_data_mask, slot);
			++hmp->stripe_data_slots;
		}
	}
	hmp->sm_dirty = kmalloc((size_t)npages, M_HAMMER2, M_WAITOK | M_ZERO);
	hmp->sm_crc[0] = kmalloc((size_t)npages * sizeof(uint32_t),
				 M_HAMMER2, M_WAITOK | M_ZERO);
	hmp->sm_crc[1] = kmalloc((size_t)npages * sizeof(uint32_t),
				 M_HAMMER2, M_WAITOK | M_ZERO);
	hmp->stripe_bf_seen = kmalloc((size_t)nslots, M_HAMMER2,
				      M_WAITOK | M_ZERO);
	hmp->stripe_bf_new = kmalloc(hmp->stripe_bitmap_size, M_HAMMER2,
				     M_WAITOK | M_ZERO);
	hmp->stripe_bf_staged = kmalloc(hmp->stripe_bitmap_size, M_HAMMER2,
					M_WAITOK | M_ZERO);
	hmp->stripe_open = kmalloc(hmp->stripe_bitmap_size, M_HAMMER2,
				   M_WAITOK | M_ZERO);
	hmp->stripe_bf_active = 0;
	hmp->stripe_bf_complete = 0;
	hmp->stripe_cursor = 0;
	hmp->stripe_generation = hmp->voldata.raid_config.rz_sm_gen;
	hmp->rb_wgen = hmp->voldata.raid_config.rz_rb_wgen;
	hmp->stripe_bitmap_invalid = 0;
	spin_init(&hmp->stripe_bitmap_spin, "h2smap");
	hmp->stripe_next_disk = 0;
	return 0;
}

void
hammer2_raid6_sm_destroy(hammer2_dev_t *hmp)
{
	uint8_t **bfp[] = { &hmp->stripe_bf_seen, &hmp->stripe_bf_new,
			    &hmp->stripe_bf_staged, &hmp->stripe_open };
	int c;

	for (c = 0; c < 4; c++) {
		if (*bfp[c]) {
			kfree(*bfp[c], M_HAMMER2);
			*bfp[c] = NULL;
		}
	}
	if (hmp->stripe_bitmap) {
		kfree(hmp->stripe_bitmap, M_HAMMER2);
		hmp->stripe_bitmap = NULL;
	}
	if (hmp->stripe_data_mask) {
		kfree(hmp->stripe_data_mask, M_HAMMER2);
		hmp->stripe_data_mask = NULL;
	}
	if (hmp->sm_dirty) {
		kfree(hmp->sm_dirty, M_HAMMER2);
		hmp->sm_dirty = NULL;
	}
	for (c = 0; c < 2; c++) {
		if (hmp->sm_crc[c]) {
			kfree(hmp->sm_crc[c], M_HAMMER2);
			hmp->sm_crc[c] = NULL;
		}
	}
}

/*
 * Make the next two flushes write both copies whole: after a walk
 * rebuild, and when a disk comes back whose copies are stale.
 */
void
hammer2_raid6_sm_dirty_all(hammer2_dev_t *hmp)
{
	if (hmp->sm_dirty == NULL)
		return;
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	memset(hmp->sm_dirty, 3, hmp->sm_npages);
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
}

/*
 * Return the device for disk i when it can hold a current space map
 * copy: present, open and not failed.  A failed disk stops receiving
 * copies, so its copies are stale and must not be loaded.
 */
static struct vnode *
hammer2_raid6_sm_devvp(hammer2_dev_t *hmp, int i)
{
	hammer2_devvp_t *e = hmp->volumes[i].dev;

	if (e == NULL || e->devvp == NULL || !e->open)
		return NULL;
	if (hmp->raid_failed[i])
		return NULL;
	return e->devvp;
}

static uint32_t
hammer2_raid6_sm_hdr_crc(const hammer2_sm_header_t *hdr)
{
	uint32_t c;

	c = hammer2_icrc32(hdr, offsetof(hammer2_sm_header_t, hdr_crc));
	return hammer2_icrc32c((const char *)hdr + HAMMER2_SM_CRC_OFF,
			       hdr->npages * sizeof(uint32_t), c);
}

/*
 * Load the space map copy committed by the volume header: copy
 * rz_sm_gen & 1, generation rz_sm_gen.  The CRC table comes from the
 * first disk with a valid header; each page is taken from the first
 * disk whose copy matches its CRC, so one stale or damaged disk does
 * not cost the whole map.  If any page is missing everywhere the map
 * is marked invalid and the mount path rebuilds it with a walk.
 */
void
hammer2_raid6_sm_read(hammer2_dev_t *hmp)
{
	hammer2_raid_config_t *rc = &hmp->raid_config;
	uint64_t gen = hmp->voldata.raid_config.rz_sm_gen;
	int c = (int)(gen & 1);
	hammer2_off_t base = rc->rz_sm_off + c * rc->rz_sm_copy;
	uint32_t npages = hmp->sm_npages;
	uint32_t *crcs = hmp->sm_crc[c];
	hammer2_sm_header_t *hdr;
	struct vnode *devvp;
	struct buf *bp;
	uint64_t cursor = 0;
	uint64_t slot;
	uint32_t p;
	int found = 0;
	int i, j;

	for (i = 0; i < hmp->nvolumes && !found; i++) {
		devvp = hammer2_raid6_sm_devvp(hmp, i);
		if (devvp == NULL)
			continue;
		bp = NULL;
		if (bread(devvp, base, HAMMER2_SM_PAGE, &bp)) {
			if (bp)
				brelse(bp);
			continue;
		}
		hdr = (hammer2_sm_header_t *)bp->b_data;
		if (hdr->magic == HAMMER2_SM_MAGIC &&
		    hdr->version == HAMMER2_SM_VERSION &&
		    hdr->ndisks == rc->ndisks &&
		    hdr->stripe_unit == rc->stripe_unit &&
		    hdr->num_slots == hmp->stripe_num_slots &&
		    hdr->npages == npages &&
		    hdr->generation == gen &&
		    hdr->copy == (uint32_t)c &&
		    hdr->hdr_crc == hammer2_raid6_sm_hdr_crc(hdr)) {
			bcopy((char *)bp->b_data + HAMMER2_SM_CRC_OFF, crcs,
			      npages * sizeof(uint32_t));
			cursor = hdr->cursor;
			found = 1;
		}
		brelse(bp);
	}
	if (!found) {
		kprintf("hammer2: no valid space map header for "
			"generation %ju\n", (uintmax_t)gen);
		goto invalid;
	}

	for (p = 0; p < npages; p++) {
		int ok = 0;

		for (i = 0; i < hmp->nvolumes && !ok; i++) {
			devvp = hammer2_raid6_sm_devvp(hmp, i);
			if (devvp == NULL)
				continue;
			bp = NULL;
			if (bread(devvp, base + (1 + (off_t)p) * HAMMER2_SM_PAGE,
				  HAMMER2_SM_PAGE, &bp) == 0 &&
			    hammer2_icrc32(bp->b_data, HAMMER2_SM_PAGE) ==
			    crcs[p]) {
				/* one byte per slot, nonzero: in use */
				for (j = 0; j < HAMMER2_SM_PAGE_SLOTS; j++) {
					slot = (uint64_t)p *
					    HAMMER2_SM_PAGE_SLOTS + j;
					if (slot < hmp->stripe_num_slots &&
					    ((uint8_t *)bp->b_data)[j])
						setbit(hmp->stripe_bitmap,
						    slot);
				}
				ok = 1;
			}
			if (bp)
				brelse(bp);
		}
		if (!ok) {
			kprintf("hammer2: space map page %u of generation "
				"%ju bad on every disk\n", p, (uintmax_t)gen);
			goto invalid;
		}
	}

	hmp->stripe_cursor = cursor;

	/*
	 * Nothing says what the other copy holds; the next flush, which
	 * writes it, rewrites it whole.
	 */
	memset(hmp->sm_dirty, 1 << (c ^ 1), npages);
	return;

invalid:
	bzero(hmp->stripe_bitmap, hmp->stripe_bitmap_size);
	hmp->stripe_bitmap_invalid = 1;
}

/*
 * bwrite() of a space map page to member disk_idx, given up on after
 * io_timeout_ms (R11); a member that hangs is failed, without the voldata
 * lock (the caller may hold it).
 */
static int
hammer2_sm_bwrite(hammer2_dev_t *hmp, int disk_idx, struct buf *bp)
{
	int error;

	HAMMER2_RSTAT_WR(hmp, disk_idx, HAMMER2_RSC_VOLHDR, bp->b_bcount);
	/* -1: not a fault injection point, as bwrite() was not */
	if (hammer2_bwrite_start(bp, -1) == 0)
		return 0;
	error = hammer2_bwrite_wait(bp);
	if (error == ETIMEDOUT) {
		hammer2_raid6_mark_failed(hmp, disk_idx, HAMMER2_FAIL_DEFER);
	}
	return error;
}

/*
 * Write space map generation stripe_generation + 1 to its copy on every
 * live disk, synchronously.  Called by the flush before the volume
 * headers; the cache flush that precedes each volume header write makes
 * the copy durable before the header that names it.  The copy is the
 * one the on-disk headers do not name, so a crash part way leaves the
 * committed copy alone.
 *
 * Only pages changed since the copy was last written are written.  A
 * page that fails on any disk stays dirty.  Returns the new generation
 * in *genp; the caller records it in the volume header and commits it
 * to stripe_generation once the headers are written.  Fails with EIO
 * when no live disk took the whole copy.
 */
int
hammer2_raid6_sm_write(hammer2_dev_t *hmp, uint64_t *genp)
{
	hammer2_raid_config_t *rc = &hmp->raid_config;
	uint64_t gen = hmp->stripe_generation + 1;
	int c = (int)(gen & 1);
	uint8_t bit = (uint8_t)(1 << c);
	hammer2_off_t base = rc->rz_sm_off + c * rc->rz_sm_copy;
	uint32_t npages = hmp->sm_npages;
	int derr[HAMMER2_MAX_VOLUMES];
	hammer2_sm_header_t *hdr;
	struct vnode *devvp;
	struct buf *bp;
	char *pbuf;
	uint32_t p;
	int perr;
	int i, j;

	bzero(derr, sizeof(derr));
	pbuf = kmalloc(HAMMER2_SM_PAGE, M_HAMMER2, M_WAITOK);

	/*
	 * Shared rebuild_lk, as for any writer to a member: a disk that
	 * goes away is failed and its buffers thrown out under the
	 * exclusive lock, and a buffer getblk() makes here meanwhile
	 * panics vinvalbuf().
	 */
	lockmgr(&hmp->rebuild_lk, LK_SHARED);

	for (p = 0; p < npages; p++) {
		if ((hmp->sm_dirty[p] & bit) == 0)
			continue;
		hammer2_spin_ex(&hmp->stripe_bitmap_spin);
		for (j = 0; j < HAMMER2_SM_PAGE_SLOTS; j++) {
			uint64_t slot = (uint64_t)p * HAMMER2_SM_PAGE_SLOTS + j;

			pbuf[j] = (slot < hmp->stripe_num_slots &&
			    isset(hmp->stripe_bitmap, slot)) ? 1 : 0;
		}
		hmp->sm_dirty[p] &= ~bit;
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		hmp->sm_crc[c][p] = hammer2_icrc32(pbuf, HAMMER2_SM_PAGE);

		perr = 0;
		for (i = 0; i < hmp->nvolumes; i++) {
			devvp = hammer2_raid6_sm_devvp(hmp, i);
			if (devvp == NULL)
				continue;
			if (derr[i]) {
				/* this copy is lost already; do not wait again */
				perr = 1;
				continue;
			}
			bp = getblk(devvp,
				    base + (1 + (off_t)p) * HAMMER2_SM_PAGE,
				    HAMMER2_SM_PAGE, GETBLK_KVABIO, 0);
			bkvasync(bp);
			bcopy(pbuf, bp->b_data, HAMMER2_SM_PAGE);
			if (hammer2_sm_bwrite(hmp, i, bp)) {
				derr[i] = 1;
				perr = 1;
			}
		}
		if (perr) {
			hammer2_spin_ex(&hmp->stripe_bitmap_spin);
			hmp->sm_dirty[p] |= bit;
			hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		}
	}

	bzero(pbuf, HAMMER2_SM_PAGE);
	hdr = (hammer2_sm_header_t *)pbuf;
	hdr->magic = HAMMER2_SM_MAGIC;
	hdr->version = HAMMER2_SM_VERSION;
	hdr->ndisks = rc->ndisks;
	hdr->stripe_unit = rc->stripe_unit;
	hdr->num_slots = hmp->stripe_num_slots;
	hdr->generation = gen;
	hdr->cursor = hmp->stripe_cursor;
	hdr->npages = npages;
	hdr->copy = (uint32_t)c;
	bcopy(hmp->sm_crc[c], pbuf + HAMMER2_SM_CRC_OFF,
	      npages * sizeof(uint32_t));
	hdr->hdr_crc = hammer2_raid6_sm_hdr_crc(hdr);

	perr = EIO;
	for (i = 0; i < hmp->nvolumes; i++) {
		devvp = hammer2_raid6_sm_devvp(hmp, i);
		if (devvp == NULL || derr[i])
			continue;
		bp = getblk(devvp, base, HAMMER2_SM_PAGE, GETBLK_KVABIO, 0);
		bkvasync(bp);
		bcopy(pbuf, bp->b_data, HAMMER2_SM_PAGE);
		if (hammer2_sm_bwrite(hmp, i, bp) == 0)
			perr = 0;
	}
	lockmgr(&hmp->rebuild_lk, LK_RELEASE);
	kfree(pbuf, M_HAMMER2);

	if (perr)
		kprintf("hammer2: space map generation %ju not written "
			"on any disk\n", (uintmax_t)gen);
	*genp = gen;
	return perr;
}

/*
 * Open-row tracking — see hmp->open_rows comment in hammer2.h.
 *
 * Each entry tracks a row (stripe slot) allocated during the current
 * TXG that hasn't sealed P/Q yet.  The allocator packs additional
 * chains into existing open rows so up to ndata chains share one
 * row's parity columns.  Rows seal when full (n_alloc == ndata and
 * every alloc'd col is done) or at TXG flush boundary.
 *
 * Stored as a TAILQ.  Entries are kmalloc'd at register time and
 * kfree'd at seal time — no fixed cap, never force-seal an
 * incomplete row.
 */

static int hammer2_orow_cmp(struct hammer2_open_row *, struct hammer2_open_row *);
RB_PROTOTYPE_STATIC(hammer2_orow_tree, hammer2_open_row, rbnode,
		    hammer2_orow_cmp);

static int
hammer2_orow_cmp(struct hammer2_open_row *a, struct hammer2_open_row *b)
{
	if (a->row_id < b->row_id)
		return -1;
	if (a->row_id > b->row_id)
		return 1;
	return 0;
}

RB_GENERATE_STATIC(hammer2_orow_tree, hammer2_open_row, rbnode, hammer2_orow_cmp);

/*
 * The open row of slot `row_id`, or NULL.  Caller holds
 * stripe_bitmap_spin.
 */
static struct hammer2_open_row *
hammer2_raid6_open_row_find(hammer2_dev_t *hmp, uint64_t row_id)
{
	struct hammer2_open_row key;

	key.row_id = row_id;
	return RB_FIND(hammer2_orow_tree, &hmp->open_rows_tree, &key);
}

/*
 * P/Q accumulators (S3): one stripe unit each, two per open row that has
 * a column folded.  Freed ones are kept on hmp->accpool, up to
 * vfs.hammer2.rz_acc_pool, so the steady state does no 64 KB kmalloc
 * (a large kfree costs TLB-shootdown IPIs).  The pool is under
 * stripe_bitmap_spin; kmalloc/kfree run without it.
 */
static void *
hammer2_raid6_acc_get(hammer2_dev_t *hmp)
{
	void *p = NULL;

	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	if (hmp->accpool_n > 0)
		p = hmp->accpool[--hmp->accpool_n];
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	if (p == NULL) {
		atomic_add_long(&hammer2_rz_acc_miss, 1);
		p = kmalloc(hmp->raid_config.stripe_unit, M_HAMMER2,
			    M_WAITOK);
	}
	return p;
}

static void
hammer2_raid6_acc_put(hammer2_dev_t *hmp, void *p)
{
	int max = hammer2_rz_acc_pool;

	if (p == NULL)
		return;
	if (max > HAMMER2_ACCPOOL_MAX)
		max = HAMMER2_ACCPOOL_MAX;
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	if (hmp->accpool_n < max) {
		hmp->accpool[hmp->accpool_n++] = p;
		p = NULL;
	}
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	if (p)
		kfree(p, M_HAMMER2);
}

void
hammer2_raid6_open_rows_init(hammer2_dev_t *hmp)
{
	if (hmp->open_rows_inited)
		return;
	TAILQ_INIT(&hmp->open_rows);
	TAILQ_INIT(&hmp->open_rows_pack);
	RB_INIT(&hmp->open_rows_tree);
	hmp->open_rows_inited = 1;
	hmp->open_rows_count = 0;
	hmp->open_rows_high = 0;
}

static hammer2_io_t *hammer2_raid6_subcol_close_locked(hammer2_dev_t *hmp,
				struct hammer2_subcol *sc);
static void hammer2_raid6_subcol_drop(struct hammer2_subcol *sc,
				hammer2_io_t *dio);

void
hammer2_raid6_open_rows_free(hammer2_dev_t *hmp)
{
	struct hammer2_open_row *r;
	struct hammer2_subcol *sc;
	hammer2_io_t *dio;
	int d;

	if (!hmp->open_rows_inited)
		return;
	/*
	 * A sub-column still open holds a pin on its dio.  The unmount
	 * flush has closed it; this is for a mount that never flushed.
	 */
	for (;;) {
		hammer2_spin_ex(&hmp->stripe_bitmap_spin);
		sc = hmp->sc_open;
		dio = NULL;
		if (sc)
			dio = hammer2_raid6_subcol_close_locked(hmp, sc);
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		if (dio)
			hammer2_raid6_subcol_drop(sc, dio);
		if (sc == NULL || dio == NULL)
			break;
	}
	if (hmp->open_rows_count)
		kprintf("hammer2: v3 unmount drops %ld open rows "
			"(columns not committed)\n", hmp->open_rows_count);
	while ((r = TAILQ_FIRST(&hmp->open_rows)) != NULL) {
		TAILQ_REMOVE(&hmp->open_rows, r, entry);
		RB_REMOVE(hammer2_orow_tree, &hmp->open_rows_tree, r);
		if (hmp->stripe_open)
			clrbit(hmp->stripe_open, r->row_id);
		if (r->p_acc)
			kfree(r->p_acc, M_HAMMER2);
		if (r->q_acc)
			kfree(r->q_acc, M_HAMMER2);
		for (d = 0; d < HAMMER2_MAX_VOLUMES; d++) {
			if (r->drop_data[d]) {
				kfree(r->drop_data[d], M_HAMMER2);
				r->drop_data[d] = NULL;
			}
			if (r->sub[d]) {
				/* tickets outstanding: a leak, drop the pin */
				kfree(r->sub[d], M_HAMMER2);
				r->sub[d] = NULL;
			}
		}
		kfree(r, M_HAMMER2);
	}
	TAILQ_INIT(&hmp->open_rows_pack);
	while (hmp->accpool_n > 0)
		kfree(hmp->accpool[--hmp->accpool_n], M_HAMMER2);
	hmp->sc_open = NULL;
	hmp->open_rows_count = 0;
	hmp->open_rows_inited = 0;
}

/*
 * Write a row: zero the data columns no chain reserved (and the ones
 * released, zero_mask), write the columns putblk dropped, then the
 * folded P/Q.  Called without stripe_bitmap_spin; sleeps.
 *
 * Returns 1 if the row's parity writes were handed to the parity reaper
 * (async_seal), which then owns the row's rz_sealing reference; else 0,
 * and everything is on the media.
 */
static int
hammer2_raid6_row_io(hammer2_dev_t *hmp, struct hammer2_open_row *r)
{
	hammer2_off_t phys_off = r->phys_off;
	uint64_t row_id = r->row_id;
	uint32_t alloc_mask = r->alloc_mask & ~r->zero_mask;
	int p_disk = r->p_disk;
	int q_disk = r->q_disk;
	size_t bytes = r->bytes;
	int ncols = r->n_alloc;
	void *zbuf = NULL;
	struct buf *zbps[HAMMER2_MAX_VOLUMES];
	int ndisks = hmp->raid_config.ndisks;
	int nz = 0;
	int zdisk[HAMMER2_MAX_VOLUMES];
	struct hammer2_pq_ent *pe = NULL;
	struct timespec ts0, ts1;
	int d, i;

	nanouptime(&ts0);
	if (hammer2_async_seal && hmp->pq_running && ncols > 0)
		hammer2_pq_throttle(hmp);
	/*
	 * Hold off the resilver's copy of this slot while we write it,
	 * and tell it the slot is done if a rebuild is running: this seal
	 * writes every column of the rebuilding disk.
	 */
	lockmgr(&hmp->rebuild_lk, LK_SHARED);
	/*
	 * A member that does not take this row misses it: a resume cursor
	 * for that member's rebuild is then stale (rz_rb_wgen).
	 */
	for (d = 0; d < ndisks; d++) {
		if (hmp->raid_failed[d] && !hammer2_raid6_disk_writable(hmp, d)) {
			atomic_add_64(&hmp->rb_wgen, 1);
			break;
		}
	}
	if (hmp->rebuild_active && hmp->rebuild_done &&
	    row_id / 8 < hmp->stripe_bitmap_size) {
		hammer2_spin_ex(&hmp->stripe_bitmap_spin);
		hmp->rebuild_done[row_id / 8] |= (uint8_t)(1 << (row_id % 8));
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	}

	if (ncols > 0) {
		/*
		 * Async seal: the row is on the reaper's list before any of
		 * its parity-side writes exist, so a reader of its P/Q or
		 * zero columns waits for it from here on.
		 */
		if (hammer2_async_seal && hmp->pq_running)
			pe = hammer2_pq_register(hmp, phys_off);

		/*
		 * Zero data-disk columns that no chain ever reserved.  P/Q
		 * are computed assuming those cols are zero, but the disk
		 * itself still holds whatever bytes a prior tenant left
		 * (or factory garbage in a never-touched region); without
		 * this zero-write, parity reconstruction over the on-disk
		 * column on a later resilver/scrub would yield wrong data
		 * for the *written* columns.  Only fires for data disks NOT
		 * in alloc_mask — disks that are reserved but whose chain
		 * has not yet putblk'd will receive their bytes through the
		 * chain's own bp.bdwrite path.  They are written in
		 * parallel with each other and with P/Q, and waited for
		 * before the seal returns.
		 */
		for (d = 0; d < ndisks; d++) {
			struct buf *zbp;
			int werr;

			if (d == p_disk || d == q_disk)
				continue;
			if (alloc_mask & (1U << d))
				continue;
			if (!hammer2_raid6_disk_writable(hmp, d))
				continue;
			if (hmp->volumes[d].dev == NULL ||
			    hmp->volumes[d].dev->devvp == NULL)
				continue;
			HAMMER2_RSTAT_WR(hmp, d, HAMMER2_RSC_ZERO, bytes);
			if (hmp->raid_failed[d]) {
				/* rebuilding disk: never wait on its bufs */
				if (zbuf == NULL)
					zbuf = kmalloc(bytes, M_HAMMER2,
						       M_WAITOK | M_ZERO);
				werr = hammer2_io_raid6_write_nowait(
				    hmp->volumes[d].dev->devvp, phys_off,
				    zbuf, (int)bytes);
				if (werr)
					hammer2_raid6_write_failed(hmp, d,
								   werr);
				continue;
			}
			zbp = getblk(hmp->volumes[d].dev->devvp, phys_off,
				     (int)bytes, GETBLK_KVABIO, 0);
			if (zbp == NULL)
				continue;
			bkvasync(zbp);
			bzero(zbp->b_data, bytes);
			zbp->b_flags |= B_RELBUF | B_NOCACHE;
			/* a column left non-zero makes P/Q wrong for it */
			if (pe && pe->defer) {
				BUF_KERNPROC(zbp);
				hammer2_pq_add(pe, zbp, d);
			} else if (hammer2_bwrite_start(zbp, d)) {
				if (pe) {
					hammer2_pq_add(pe, zbp, d);
				} else {
					zdisk[nz] = d;
					zbps[nz++] = zbp;
				}
			}
		}

		/*
		 * putblk skips the data column of a failed disk.  Write it
		 * here if that disk now takes writes: it is being rebuilt,
		 * or it came back online since the putblk.
		 */
		for (d = 0; d < ndisks; d++) {
			int werr;

			if (r->drop_data[d] == NULL)
				continue;
			if (!hammer2_raid6_disk_writable(hmp, d))
				continue;
			if (hmp->volumes[d].dev == NULL ||
			    hmp->volumes[d].dev->devvp == NULL)
				continue;
			HAMMER2_RSTAT_WR(hmp, d, HAMMER2_RSC_DATA, bytes);
			werr = hammer2_io_raid6_write_nowait(
			    hmp->volumes[d].dev->devvp, phys_off,
			    r->drop_data[d], (int)bytes);
			if (werr)
				hammer2_raid6_write_failed(hmp, d, werr);
		}

		/*
		 * write_pq auto-fails a member whose P/Q write fails; an
		 * error back means redundancy is exhausted, which
		 * auto_fail_disk has already reported.
		 */
		(void)hammer2_io_raid6_write_pq(hmp, phys_off, r->p_acc,
						r->q_acc, bytes, pe);

		for (i = 0; i < nz; i++) {
			int werr = hammer2_bwrite_wait(zbps[i]);

			if (werr)
				hammer2_raid6_write_failed(hmp, zdisk[i],
							   werr);
		}
	}
	lockmgr(&hmp->rebuild_lk, LK_RELEASE);
	if (zbuf)
		kfree(zbuf, M_HAMMER2);
	if (pe)
		hammer2_pq_handoff(hmp, pe);
	nanouptime(&ts1);
	atomic_add_long(&hammer2_rz_seal_ns,
	    (long)((ts1.tv_sec - ts0.tv_sec) * 1000000000L +
		   (ts1.tv_nsec - ts0.tv_nsec)));
	atomic_add_long(&hammer2_rz_seal_cnt, 1);
	return pe != NULL;
}

/*
 * Take a row off every list and index.  Caller holds stripe_bitmap_spin.
 * The row's entry is free for the caller to reuse; its P/Q and dropped
 * columns stay in it for hammer2_raid6_row_write_free().
 */
static void
hammer2_raid6_open_row_unlink_locked(hammer2_dev_t *hmp,
				     struct hammer2_open_row *r)
{
	TAILQ_REMOVE(&hmp->open_rows, r, entry);
	RB_REMOVE(hammer2_orow_tree, &hmp->open_rows_tree, r);
	if (r->packable) {
		TAILQ_REMOVE(&hmp->open_rows_pack, r, pentry);
		r->packable = 0;
	}
	hmp->open_rows_count--;
	clrbit(hmp->stripe_open, r->row_id);
	/* until its write is done the media holds no P/Q of this row yet */
	atomic_add_int(&hmp->rz_sealing, 1);
}

/*
 * A column was put twice (rz_put_anomaly), so p_acc/q_acc hold a stale
 * copy of it: recompute them from the columns as they will be on the
 * media, i.e. the buffer cache (each column's latest put was bdwrite'n
 * there) or drop_data for a column putblk did not write.  Best effort:
 * a column that cannot be read is left out and counted.  The row is
 * unlinked, so nothing folds into it any more.
 */
static void
hammer2_raid6_row_refold(hammer2_dev_t *hmp, struct hammer2_open_row *r)
{
	size_t bytes = r->bytes;
	struct buf *bp;
	const void *src;
	uint8_t coef;
	int first = 1;
	int d, error;

	atomic_add_long(&hammer2_rz_refold, 1);
	if (r->p_acc == NULL)
		r->p_acc = hammer2_raid6_acc_get(hmp);
	if (r->q_acc == NULL)
		r->q_acc = hammer2_raid6_acc_get(hmp);
	bzero(r->p_acc, bytes);
	bzero(r->q_acc, bytes);
	for (d = 0; d < hmp->raid_config.ndisks; d++) {
		if ((r->done_mask & ~r->zero_mask & (1U << d)) == 0)
			continue;
		bp = NULL;
		src = r->drop_data[d];
		if (src == NULL) {
			if (hmp->volumes[d].dev == NULL ||
			    hmp->volumes[d].dev->devvp == NULL) {
				atomic_add_long(&hammer2_rz_refold_err, 1);
				continue;
			}
			error = bread(hmp->volumes[d].dev->devvp,
				      r->phys_off, (int)bytes, &bp);
			if (error) {
				brelse(bp);
				atomic_add_long(&hammer2_rz_refold_err, 1);
				continue;
			}
			src = bp->b_data;
		}
		coef = hammer2_gf_exp[hammer2_raid6_lcol(d, r->p_disk,
		    r->q_disk, r->ndata) % 255];
		hammer2_raid6_mul(r->p_acc, src, bytes, 1, !first);
		hammer2_raid6_mul(r->q_acc, src, bytes, coef, !first);
		first = 0;
		if (bp)
			bqrelse(bp);
	}
	r->nfolded = first ? 0 : 1;
	r->refold = 0;
}

/*
 * Write an unlinked row's columns and P/Q, free its buffers and the
 * row.  Called without the spin; sleeps.
 */
static void
hammer2_raid6_row_write_free(hammer2_dev_t *hmp, struct hammer2_open_row *r)
{
	int handed;
	int d;

	if (r->refold || hammer2_rz_refold_test)
		hammer2_raid6_row_refold(hmp, r);
	handed = hammer2_raid6_row_io(hmp, r);
	hammer2_raid6_acc_put(hmp, r->p_acc);
	hammer2_raid6_acc_put(hmp, r->q_acc);
	for (d = 0; d < hmp->raid_config.ndisks; d++) {
		if (r->drop_data[d])
			kfree(r->drop_data[d], M_HAMMER2);
	}
	kfree(r, M_HAMMER2);
	if (!handed)
		atomic_add_int(&hmp->rz_sealing, -1);
}

/*
 * Seal a row: unlink it and write it.  Caller holds stripe_bitmap_spin
 * and has checked that every reserved column has its data; the spin is
 * released around the (sleeping) I/O and re-acquired before returning.
 */
static void
hammer2_raid6_seal_row_locked_to_unlocked(hammer2_dev_t *hmp,
					  struct hammer2_open_row *r)
{
	hammer2_raid6_open_row_unlink_locked(hmp, r);
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	hammer2_raid6_row_write_free(hmp, r);
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
}

/*
 * Every reserved column of the row is folded and its buffer disposed.
 */
static int
hammer2_raid6_row_complete(hammer2_dev_t *hmp, struct hammer2_open_row *r)
{
	return (r->alloc_mask & ~r->done_mask) == 0;
}

/*
 * Can the row take another column?  Used for the packable list and by
 * the put that fills a row.
 */
static int
hammer2_raid6_row_can_take(hammer2_dev_t *hmp, struct hammer2_open_row *r)
{
	return r->n_alloc < hmp->raid_config.ndata;
}

/*
 * Walk the packable rows (current generation, room for a column) for
 * one with a free data disk that isn't p_disk/q_disk/failed/already
 * allocated.  On success, mark the disk as allocated, return
 * phys_off + disk_idx.  Caller already holds stripe_bitmap_spin.
 *
 * Returns 1 on success, 0 if no open row could absorb.  next_disk is
 * advanced on success to spread chains across disks.  A row that
 * cannot take a column leaves the list.
 */
static int
hammer2_raid6_open_row_pack_locked(hammer2_dev_t *hmp,
				   hammer2_off_t *phys_off_out,
				   int *disk_idx_out,
				   struct hammer2_open_row **row_out)
{
	struct hammer2_open_row *r;
	struct hammer2_open_row *nr;
	uint32_t failed_mask = 0;
	int d, candidate;

	if (!hmp->open_rows_inited)
		return 0;

	for (d = 0; d < hmp->raid_config.ndisks; d++) {
		if (hmp->raid_failed[d])
			failed_mask |= 1U << d;
	}

	TAILQ_FOREACH_MUTABLE(r, &hmp->open_rows_pack, pentry, nr) {
		if (!hammer2_raid6_row_can_take(hmp, r)) {
			TAILQ_REMOVE(&hmp->open_rows_pack, r, pentry);
			r->packable = 0;
			continue;
		}
		candidate = hammer2_raid6_pick_data_disk(hmp, r->p_disk,
		    r->q_disk, failed_mask | r->alloc_mask);
		if (candidate < 0) {
			/* every writable data disk is taken: the row is full */
			TAILQ_REMOVE(&hmp->open_rows_pack, r, pentry);
			r->packable = 0;
			continue;
		}
		r->alloc_mask |= (1U << candidate);
		r->n_alloc++;
		if (!hammer2_raid6_row_can_take(hmp, r)) {
			TAILQ_REMOVE(&hmp->open_rows_pack, r, pentry);
			r->packable = 0;
		}
		*phys_off_out = r->phys_off;
		*disk_idx_out = candidate;
		*row_out = r;
		return 1;
	}
	return 0;
}

/*
 * Place a freshly-allocated row into open_rows[].  Called from
 * stripe_alloc after the bitmap scan with stripe_bitmap_spin held, so
 * the caller allocates the entry `r` (zeroed) before taking the lock.
 */
static void
hammer2_raid6_open_row_register_locked(hammer2_dev_t *hmp,
				       struct hammer2_open_row *r,
				       uint64_t row_id,
				       hammer2_off_t phys_off,
				       int disk_idx)
{
	hammer2_raid_config_t *rc = &hmp->raid_config;
	int ndata = rc->ndata;
	int p_disk, q_disk;

	hammer2_raid6_pq(row_id, rc->ndisks, &p_disk, &q_disk);

	/*
	 * TAILQ-backed tracker — never force-seal.  Each new row
	 * has its own entry; entries are freed at seal time.
	 * Memory is bounded by (in-flight rows) × (per-entry metadata
	 * + P/Q accumulators); typical TXG flushes drain everything
	 * via hammer2_raid6_seal_all_open_rows.
	 */
	r->phys_off   = phys_off;
	r->gen        = hmp->rz_gen;
	r->row_id     = row_id;
	r->p_disk     = p_disk;
	r->q_disk     = q_disk;
	r->alloc_mask = (1U << disk_idx);
	r->n_alloc    = 1;
	r->ndata      = ndata;
	r->bytes      = rc->stripe_unit;

	TAILQ_INSERT_TAIL(&hmp->open_rows, r, entry);
	RB_INSERT(hammer2_orow_tree, &hmp->open_rows_tree, r);
	if (hammer2_raid6_row_can_take(hmp, r)) {
		TAILQ_INSERT_TAIL(&hmp->open_rows_pack, r, pentry);
		r->packable = 1;
	}
	setbit(hmp->stripe_open, row_id);
	hmp->open_rows_count++;
	if (hmp->open_rows_count > hmp->open_rows_high)
		hmp->open_rows_high = hmp->open_rows_count;
	if (hmp->open_rows_count > hammer2_rz_open_high)
		hammer2_rz_open_high = hmp->open_rows_count;
}

/*
 * Return 1 if the column bref names cannot take another put in place:
 * its row has sealed (no open row) or the column's data is already in
 * the row.  Return 0 if it is still pending, i.e. a put is on its way
 * and a new put coalesces into it.  A column in a sealed row sits under
 * P/Q that are already on disk, and an arrived one may be sealed by
 * another chain's put at any moment, so a chain that rewrites it in the
 * same TXG must take a fresh slot (oct-review.md §10.3).  A pending
 * column keeps its row open, so this cannot race a seal.
 */
int
hammer2_raid6_col_arrived(hammer2_dev_t *hmp, const hammer2_blockref_t *bref)
{
	struct hammer2_open_row *r;
	uint64_t slot;
	int arrived = 1;

	if (!hammer2_raid6_bref_slot(hmp, bref, &slot))
		return 0;
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	if (isset(hmp->stripe_open, slot)) {
		r = hammer2_raid6_open_row_find(hmp, slot);
		if (r)
			arrived = (r->put_mask >> bref->copyid) & 1;
	}
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	return arrived;
}

/*
 * The open row holding the column at phys_off; panics if there is none.
 * Every chain that makes it through stripe_alloc has a row registered
 * before its bp's putblk can fold, and a row leaves the list only once
 * all its reserved columns are done.  A miss means a chain bypassed the
 * allocator's register path, or put again after its row sealed, and we
 * would otherwise silently drop its bytes from P/Q.  Caller holds
 * stripe_bitmap_spin; it is released before the panic.
 */
static struct hammer2_open_row *
hammer2_raid6_open_row_get_locked(hammer2_dev_t *hmp, hammer2_off_t phys_off,
				  int disk_idx, size_t bytes)
{
	struct hammer2_open_row *r;

	r = hammer2_raid6_open_row_find(hmp, hammer2_raid6_slot(phys_off,
					     hmp->raid_config.stripe_unit));
	if (r == NULL) {
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		panic("hammer2: v3 putblk for a row not open: phys %016jx "
		      "disk %d", (uintmax_t)phys_off, disk_idx);
	}
	KKASSERT(r->phys_off == phys_off && r->bytes == bytes);
	KKASSERT(disk_idx >= 0 && disk_idx < hmp->raid_config.ndisks);
	KKASSERT(r->alloc_mask & (1U << disk_idx));
	return r;
}

/*
 * Putblk, first half (S3): fold the column at src (the dirty buffer,
 * before putblk disposes of it) into the row's P/Q.  No copy is kept
 * unless the column is dropped (its disk failed, putblk will not write
 * it): row_io writes that copy if the disk takes writes again.
 *
 * Folds into one row are serialized by r->folding; the fold itself runs
 * without the spinlock.  The row cannot seal meanwhile: the column is
 * not done until hammer2_raid6_open_row_put_done(), which the caller
 * must call after disposing of the buffer.
 *
 * A column is put once.  chain_modify gives a chain whose column has
 * arrived a fresh slot (hammer2_raid6_col_arrived), so a second put
 * means a dio dirtied again without a modify.  Its old bytes are
 * already in P/Q and cannot be taken out, so the row is marked for a
 * refold at the seal, which is only right while the row stays open; it
 * is counted (vfs.hammer2.rz_put_anomaly).
 */
void
hammer2_raid6_open_row_fold(hammer2_dev_t *hmp, hammer2_off_t phys_off,
			    int disk_idx, const void *src, size_t bytes,
			    int dropped)
{
	struct hammer2_open_row *r;
	struct timespec ts0, ts1;
	uint32_t bit = 1U << disk_idx;
	void *copy = NULL;
	void *old;
	uint8_t coef;
	int first;

	KKASSERT(hmp->open_rows_inited);
	if (dropped) {
		copy = kmalloc(bytes, M_HAMMER2, M_WAITOK);
		bcopy(src, copy, bytes);
	}

	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	r = hammer2_raid6_open_row_get_locked(hmp, phys_off, disk_idx, bytes);
	old = r->drop_data[disk_idx];
	r->drop_data[disk_idx] = copy;
	if (r->put_mask & bit) {
		hammer2_rz_put_anomaly++;
		r->refold = 1;
		r->zero_mask &= ~bit;	/* a released column put after all */
		r->done_mask &= ~bit;	/* until this put's put_done */
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		if (old)
			kfree(old, M_HAMMER2);
		return;
	}
	r->put_mask |= bit;
	if (r->folding) {
		hammer2_rz_fold_wait++;
		while (r->folding) {
			r->fold_waiters++;
			ssleep(&r->folding, &hmp->stripe_bitmap_spin, 0,
			       "h2fold", 0);
			r->fold_waiters--;
		}
	}
	r->folding = 1;
	first = (r->nfolded == 0);
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	KKASSERT(old == NULL);

	/* only the folder touches p_acc/q_acc, and the row stays open */
	if (r->p_acc == NULL)
		r->p_acc = hammer2_raid6_acc_get(hmp);
	if (r->q_acc == NULL)
		r->q_acc = hammer2_raid6_acc_get(hmp);
	nanouptime(&ts0);
	coef = hammer2_gf_exp[hammer2_raid6_lcol(disk_idx, r->p_disk,
						 r->q_disk, r->ndata) % 255];
	hammer2_raid6_mul(r->p_acc, src, bytes, 1, !first);
	hammer2_raid6_mul(r->q_acc, src, bytes, coef, !first);
	nanouptime(&ts1);
	atomic_add_long(&hammer2_rz_fold_ns,
	    (long)((ts1.tv_sec - ts0.tv_sec) * 1000000000L +
		   (ts1.tv_nsec - ts0.tv_nsec)));
	atomic_add_long(&hammer2_rz_fold_cols, 1);

	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	r->nfolded++;
	r->folding = 0;
	if (r->fold_waiters)
		wakeup_one(&r->folding);
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
}

/*
 * A column of r is done.  If every reserved column is then done and the
 * row is full, seal it; a complete row of an older generation is left
 * to the flush, which is woken.  Called with stripe_bitmap_spin held,
 * which may be dropped and re-acquired around the seal; r must not be
 * used after this returns.
 */
static void
hammer2_raid6_col_done_locked(hammer2_dev_t *hmp, struct hammer2_open_row *r,
			      int *wakep)
{
	if (!hammer2_raid6_row_complete(hmp, r))
		return;
	if (r->gen != hmp->rz_gen && hmp->rz_gen_waiting)
		*wakep = 1;
	if (r->n_alloc >= r->ndata) {
		hammer2_rz_seal_full++;
		atomic_add_64(&hmp->rs_seal_full, 1);
		hammer2_raid6_seal_row_locked_to_unlocked(hmp, r);
	}
}

/*
 * Putblk, second half: the column's buffer has been disposed (bdwrite'n
 * or, if dropped, released).  Mark it done and seal the row if that
 * completes it.
 */
void
hammer2_raid6_open_row_put_done(hammer2_dev_t *hmp, hammer2_off_t phys_off,
				int disk_idx)
{
	struct hammer2_open_row *r;
	int wake = 0;

	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	r = hammer2_raid6_open_row_get_locked(hmp, phys_off, disk_idx,
					      hmp->raid_config.stripe_unit);
	KKASSERT(r->put_mask & (1U << disk_idx));
	r->done_mask |= 1U << disk_idx;
	hammer2_raid6_col_done_locked(hmp, r, &wake);
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	if (wake)
		wakeup(&hmp->open_rows);
}

/*
 * Release a reservation whose column will never be put: the write
 * failed between stripe_alloc and putblk (the dio was errored, so
 * putblk had no data to hand over).  The column is put as a zero
 * buffer flagged dropped, so the row seals with zero in that column
 * (on disk and in P/Q) instead of making every later flush wait for it.
 * Nothing happens if the row is gone or the column already arrived.
 * Counted in vfs.hammer2.rz_col_released.
 */
void
hammer2_raid6_col_release(hammer2_dev_t *hmp, hammer2_off_t phys_off,
			  int disk_idx)
{
	struct hammer2_open_row *r;
	uint32_t bit;
	int wake = 0;

	if (!hmp->open_rows_inited || disk_idx < 0 ||
	    disk_idx >= hmp->raid_config.ndisks)
		return;
	bit = 1U << disk_idx;
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	r = hammer2_raid6_open_row_find(hmp, hammer2_raid6_slot(phys_off,
					     hmp->raid_config.stripe_unit));
	if (r && (r->alloc_mask & bit) && (r->put_mask & bit) == 0) {
		hammer2_rz_col_released++;
		r->put_mask |= bit;
		r->zero_mask |= bit;
		r->done_mask |= bit;
		hammer2_raid6_col_done_locked(hmp, r, &wake);
	}
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	if (wake)
		wakeup(&hmp->open_rows);
}

/*
 * Seal the open rows at a TXG flush, before VOP_FSYNC and the volume
 * header (oct-review.md §10.2).  Called after the last chain flush has
 * returned: every chain the header can commit was allocated before this
 * point, so its row is of the current generation or an older one.
 *
 * Advance rz_gen, which closes every existing row to new reservations
 * (packing takes only rows of the current generation), then seal each
 * older row once its reserved columns have all arrived.  A column is
 * pending only between the allocation and the put of one strategy
 * write, so the wait is short; the row is sealed in full, never with a
 * column missing.
 *
 * If no column arrives for vfs.hammer2.raid6_gen_wait_ms the flush
 * fails with EAGAIN: the caller must not write the volume header.  The
 * rows stay on the list and the next flush waits for them again.
 *
 * One pass over the older rows (they are the head of open_rows, which
 * is in registration order) moves every complete one to a private
 * list; they are then written with the spinlock dropped.  Writing a
 * row counts as progress and restarts the wait.
 */
int
hammer2_raid6_seal_all_open_rows(hammer2_dev_t *hmp)
{
	TAILQ_HEAD(, hammer2_open_row) sealq = TAILQ_HEAD_INITIALIZER(sealq);
	struct hammer2_open_row *r;
	struct hammer2_open_row *nr;
	struct hammer2_open_row *stuck;
	struct hammer2_subcol *sc;
	hammer2_io_t *dio;
	int deadline;
	int d;

	if (!hmp->open_rows_inited)
		return 0;

	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	hmp->rz_gen++;
	while ((r = TAILQ_FIRST(&hmp->open_rows_pack)) != NULL) {
		TAILQ_REMOVE(&hmp->open_rows_pack, r, pentry);
		r->packable = 0;
	}
	/*
	 * Close the open sub-column (always of the generation that just
	 * ended) and drop its pin if no chain is mid-write; the last
	 * chain's subcol_done drops it otherwise.  The column then arrives
	 * and the row wait below covers it, with the same timeout.
	 */
	if ((sc = hmp->sc_open) != NULL) {
		dio = hammer2_raid6_subcol_close_locked(hmp, sc);
		if (dio) {
			hammer2_spin_unex(&hmp->stripe_bitmap_spin);
			hammer2_raid6_subcol_drop(sc, dio);
			hammer2_spin_ex(&hmp->stripe_bitmap_spin);
		}
	}
	deadline = ticks + (int)((long)hz * hammer2_raid6_gen_wait_ms / 1000);
	for (;;) {
		stuck = NULL;
		TAILQ_FOREACH_MUTABLE(r, &hmp->open_rows, entry, nr) {
			if (r->gen == hmp->rz_gen)
				break;
			if (!hammer2_raid6_row_complete(hmp, r)) {
				if (stuck == NULL)
					stuck = r;
				continue;
			}
			hammer2_rz_seal_flush++;
			atomic_add_64(&hmp->rs_seal_flush, 1);
			if (r->n_alloc < r->ndata) {
				hammer2_rz_seal_flush_short++;
				atomic_add_64(&hmp->rs_seal_partial, 1);
			}
			hammer2_raid6_open_row_unlink_locked(hmp, r);
			TAILQ_INSERT_TAIL(&sealq, r, entry);
		}
		if (!TAILQ_EMPTY(&sealq)) {
			hammer2_spin_unex(&hmp->stripe_bitmap_spin);
			while ((r = TAILQ_FIRST(&sealq)) != NULL) {
				TAILQ_REMOVE(&sealq, r, entry);
				hammer2_raid6_row_write_free(hmp, r);
			}
			hammer2_spin_ex(&hmp->stripe_bitmap_spin);
			/* progress: the wait starts over */
			deadline = ticks +
			    (int)((long)hz * hammer2_raid6_gen_wait_ms / 1000);
			continue;
		}
		if (stuck == NULL)
			break;
		if ((int)(ticks - deadline) >= 0) {
			uint32_t pend = 0;
			uint64_t row_id = stuck->row_id;
			hammer2_off_t phys_off = stuck->phys_off;
			uint32_t gen = stuck->gen;
			uint32_t now = hmp->rz_gen;

			for (d = 0; d < hmp->raid_config.ndisks; d++) {
				if ((stuck->alloc_mask & (1U << d)) &&
				    (stuck->done_mask & (1U << d)) == 0)
					pend |= 1U << d;
			}
			hammer2_rz_gen_wait_fail++;
			hammer2_spin_unex(&hmp->stripe_bitmap_spin);
			kprintf("hammer2: v3 flush failed: row %ju phys %016jx "
				"gen %u (now %u) still waits for columns "
				"%08x after %d ms\n",
				(uintmax_t)row_id, (uintmax_t)phys_off, gen,
				now, pend, hammer2_raid6_gen_wait_ms);
			return EAGAIN;
		}
		hmp->rz_gen_waiting++;
		ssleep(&hmp->open_rows, &hmp->stripe_bitmap_spin, 0,
		       "h2rzgen", hz / 10 ? hz / 10 : 1);
		hmp->rz_gen_waiting--;
	}
	hammer2_rz_open_left = hmp->open_rows_count;
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	return 0;
}

/*
 * Return 1 if stripe slot `slot` may hold a parity row.  Everything up
 * to the end of metadata extent 0 (space map, aux area, metadata zone),
 * the reserved segment at the start of every 2 GB zone (volume header
 * backups, freemap blocks) and any further metadata extent hold per-disk
 * or mirrored data instead (docs/capacity.md): the allocator never
 * places a row there, and the resilver must not rebuild one there from
 * parity.
 */
int
hammer2_raid6_slot_is_data(hammer2_dev_t *hmp, uint64_t slot)
{
	uint64_t stripe_unit = hmp->raid_config.stripe_unit;
	hammer2_off_t off = HAMMER2_ZONE_SEG64 + slot * stripe_unit;
	hammer2_off_t zoff = off & HAMMER2_ZONE_MASK64;
	uint32_t ex;

	if (slot >= hmp->stripe_num_slots)
		return 0;
	if (zoff < HAMMER2_ZONE_SEG64 ||
	    zoff + stripe_unit > HAMMER2_ZONE_BYTES64)
		return 0;
	if (off < hmp->md_extents[0].md_off + hmp->md_extents[0].md_size)
		return 0;
	for (ex = 1; ex < hmp->md_nextents; ex++) {
		hammer2_off_t mo = hmp->md_extents[ex].md_off;
		hammer2_off_t ms = hmp->md_extents[ex].md_size;
		if (off + stripe_unit > mo && off < mo + ms)
			return 0;
	}
	return 1;
}

/*
 * Usable size and free space of a v3 array for statfs.  The freemap only
 * covers metadata on v3 (data rows live in the stripe bitmap), and it
 * spans the raw size of every disk, so allocator_size/free mean nothing
 * to the user.  Report the rows (ndata columns each) plus the metadata
 * zone, counted once because it is mirrored.  A partly packed row counts
 * as full, so free space is never overstated.
 */
void
hammer2_raid6_space(hammer2_dev_t *hmp, hammer2_off_t *totalp,
		    hammer2_off_t *freep)
{
	hammer2_off_t dtotal, dfree, mtotal, mfree;

	hammer2_raid6_space_split(hmp, &dtotal, &dfree, &mtotal, &mfree);
	*totalp = dtotal + mtotal;
	*freep = dfree + mfree;
}

/*
 * The same, split into the data rows and the (mirrored) metadata zone.
 * Both limits matter: a flush that cannot get a metadata block fails just
 * as a data write that finds no free row does.
 */
void
hammer2_raid6_space_split(hammer2_dev_t *hmp, hammer2_off_t *dtotalp,
		    hammer2_off_t *dfreep, hammer2_off_t *mtotalp,
		    hammer2_off_t *mfreep)
{
	hammer2_off_t row_bytes;
	hammer2_off_t md_size = 0;
	hammer2_off_t md_used;
	uint64_t slot;
	uint64_t used;
	uint32_t ex;
	size_t i;

	row_bytes = hmp->raid_config.stripe_unit * hmp->raid_config.ndata;
	for (ex = 0; ex < hmp->md_nextents; ex++)
		md_size += hmp->md_extents[ex].md_size;

	if (hmp->stripe_bitmap == NULL) {
		*dtotalp = 0;
		*dfreep = 0;
		*mtotalp = md_size;
		*mfreep = 0;
		return;
	}
	if (hmp->stripe_data_slots == 0) {
		for (slot = 0; slot < hmp->stripe_num_slots; slot++) {
			if (hammer2_raid6_slot_is_data(hmp, slot))
				++hmp->stripe_data_slots;
		}
	}

	/*
	 * Counting is unlocked; a racing allocation only makes the figure
	 * slightly stale.  Recount at most once a second.
	 */
	if (hmp->stripe_used_ticks == 0 ||
	    (u_int)(ticks - hmp->stripe_used_ticks) >= (u_int)hz) {
		used = 0;
		for (i = 0; i < hmp->stripe_bitmap_size; i++)
			used += bitcount32(hmp->stripe_bitmap[i]);
		hmp->stripe_used_slots = used;
		hmp->stripe_used_ticks = ticks ? ticks : 1;
	}
	used = hmp->stripe_used_slots;
	if (used > hmp->stripe_data_slots)
		used = hmp->stripe_data_slots;

	/*
	 * Every freemap allocation on v3 is metadata.
	 */
	md_used = hmp->voldata.allocator_size - hmp->voldata.allocator_free;
	if (md_used > md_size)
		md_used = md_size;

	*dtotalp = hmp->stripe_data_slots * row_bytes;
	*dfreep = (hmp->stripe_data_slots - used) * row_bytes;
	*mtotalp = md_size;
	*mfreep = md_size - md_used;
}

/*
 * Find the first free data slot in [from, to): a clear bit in
 * stripe_bitmap that is set in stripe_data_mask (slots outside the
 * metadata extents, see hammer2_raid6_slot_is_data).  Scans 64 slots
 * at a time; bit n of byte j is slot 8j+n, which on a little-endian
 * machine is bit (slot % 64) of word slot / 64.  Caller holds
 * stripe_bitmap_spin.
 */
static int
hammer2_raid6_find_free_slot(hammer2_dev_t *hmp, uint64_t from, uint64_t to,
			     uint64_t *slotp)
{
	const uint64_t *bm = (const uint64_t *)hmp->stripe_bitmap;
	const uint64_t *dm = (const uint64_t *)hmp->stripe_data_mask;
	uint64_t avail;
	uint64_t wi;

	while (from < to) {
		wi = from / 64;
		avail = dm[wi] & ~bm[wi];
		avail &= ~(uint64_t)0 << (from % 64);
		if ((to - 1) / 64 == wi && (to % 64) != 0)
			avail &= ((uint64_t)1 << (to % 64)) - 1;
		if (avail) {
			*slotp = wi * 64 + (uint64_t)(ffsl((long)avail) - 1);
			return 1;
		}
		from = (wi + 1) * 64;
	}
	return 0;
}

/*
 * Sub-offset of a chain of `bytes` inside its column, for the test hook
 * vfs.hammer2.raid6_subcol_test (oct-review.md section 11.5 step 2).  The
 * column stays private to the chain; only data_off gains an offset, so
 * the read, scrub, degraded read, self-heal and resilver paths see what
 * a shared column will give them.  A power-of-two size is placed at a
 * multiple of itself, as the packing allocator will place it.  64 KB
 * chains, and everything when the hook is off, stay at 0.
 */
static uint32_t
hammer2_raid6_test_off(uint64_t slot, size_t bytes)
{
	uint32_t n;

	if (hammer2_raid6_subcol_test == 0 || bytes >= HAMMER2_PBUFSIZE ||
	    bytes < HAMMER2_ALLOC_MIN)
		return 0;
	n = (uint32_t)(HAMMER2_PBUFSIZE / bytes);
	if (hammer2_raid6_subcol_test == 1)
		return (uint32_t)(HAMMER2_PBUFSIZE - bytes);
	return (uint32_t)(bytes * (1 + (slot * 2654435761U + bytes) % (n - 1)));
}

/*
 * The chain's column is still pending and private (nothing else lives in
 * it), so a resize may move the chain inside it.  Keep the offset if the
 * new size is aligned to it and fits, else pick a new one.  Only the
 * offset bits of data_off change; the caller sets the radix.
 */
static void
hammer2_raid6_replace_private(hammer2_chain_t *chain)
{
	hammer2_blockref_t *bref = &chain->bref;
	hammer2_off_t cur;
	hammer2_off_t base;
	uint64_t slot;
	size_t nbytes = chain->bytes;

	if (!hammer2_raid6_bref_slot(chain->hmp, bref, &slot))
		return;
	base = bref->data_off & ~(hammer2_off_t)(HAMMER2_PBUFSIZE - 1);
	cur = bref->data_off & (HAMMER2_PBUFSIZE - 1) &
	      ~(hammer2_off_t)HAMMER2_OFF_MASK_RADIX;
	if (nbytes == 0 || nbytes > HAMMER2_PBUFSIZE ||
	    ((cur % nbytes) == 0 && cur + nbytes <= HAMMER2_PBUFSIZE))
		return;
	cur = hammer2_raid6_test_off(slot, nbytes);
	bref->data_off = base | cur | (bref->data_off & HAMMER2_OFF_MASK_RADIX);
}

/*
 * Sub-columns (oct-review.md section 11.4).  A sub-column is a column of
 * an open row that several small data chains share.  Its used_mask has
 * one bit per 1 KB; a chain of power-of-two size S takes the first free
 * S-aligned range.  The sub-column holds one ref on the column's dio (the
 * pin), so the column is put exactly once, when the sub-column closes
 * and the last ref goes.  Each chain that has a range and has not yet
 * finished its write holds a ticket (HAMMER2_CHAIN_SUBHELD, counted in
 * npending); the pin is not dropped while any is out.  There is at most
 * one open sub-column (hmp->sc_open), always of the current generation.
 */

/*
 * Mark a sub-column closed to new chains.  Caller holds
 * stripe_bitmap_spin.  If no ticket is out, returns the pin for the
 * caller to drop (hammer2_raid6_subcol_drop(), spin released), else NULL
 * and the last subcol_done drops it.
 */
static hammer2_io_t *
hammer2_raid6_subcol_close_locked(hammer2_dev_t *hmp, struct hammer2_subcol *sc)
{
	hammer2_io_t *dio = NULL;

	sc->closing = 1;
	if (hmp->sc_open == sc)
		hmp->sc_open = NULL;
	if (sc->npending == 0 && sc->pinning == 0 && sc->dio != NULL) {
		dio = sc->dio;
		sc->dio = NULL;
		sc->row->sub[sc->disk] = NULL;
	}
	return dio;
}

/*
 * Drop the pin of a closed sub-column and free it.  The put of the
 * column happens here unless another ref on the dio is still out, in
 * which case it happens at that ref's drop.
 */
static void
hammer2_raid6_subcol_drop(struct hammer2_subcol *sc, hammer2_io_t *dio)
{
	atomic_add_long(&hammer2_rz_subcol_close, 1);
	hammer2_io_putblk(&dio);
	kfree(sc, M_HAMMER2);
}

/*
 * First free range of `units` 1 KB units aligned to `units` (a power of
 * two, 1-32).  Returns 1 and the unit offset, or 0.
 */
static int
hammer2_raid6_subcol_find(uint64_t used, int units, int *offp)
{
	uint64_t want = ((uint64_t)1 << units) - 1;
	int i;

	for (i = 0; i + units <= 64; i += units) {
		if ((used & (want << i)) == 0) {
			*offp = i;
			return 1;
		}
	}
	return 0;
}

/*
 * The chain finished (or abandoned) its write: give back its ticket.
 * Idempotent.  The last ticket of a closed sub-column drops the pin.
 * Called with the chain locked, after its own dio ref is dropped, so
 * that the put of the column (the pin drop) includes its bytes.
 */
void
hammer2_raid6_subcol_done(hammer2_chain_t *chain)
{
	hammer2_dev_t *hmp;
	struct hammer2_open_row *r;
	struct hammer2_subcol *sc = NULL;
	hammer2_io_t *dio = NULL;
	uint64_t slot;

	if ((chain->flags & HAMMER2_CHAIN_SUBHELD) == 0)
		return;
	hmp = chain->hmp;
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	if (chain->flags & HAMMER2_CHAIN_SUBHELD) {
		atomic_clear_int(&chain->flags, HAMMER2_CHAIN_SUBHELD);
		if (hammer2_raid6_bref_slot(hmp, &chain->bref, &slot) &&
		    (r = hammer2_raid6_open_row_find(hmp, slot)) != NULL &&
		    (sc = r->sub[chain->bref.copyid]) != NULL &&
		    sc->npending > 0) {
			sc->npending--;
			if (sc->closing && sc->npending == 0)
				dio = hammer2_raid6_subcol_close_locked(hmp,
									sc);
		} else {
			sc = NULL;
			kprintf("hammer2: v3 sub-column ticket without a "
				"sub-column: data_off %016jx copyid %d\n",
				(uintmax_t)chain->bref.data_off,
				chain->bref.copyid);
		}
	}
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	if (dio)
		hammer2_raid6_subcol_drop(sc, dio);
}

/*
 * Safety net for chains that leave the write paths holding a ticket
 * (chain freed, or cleaned by the flush).  Counted: it should stay 0.
 */
void
hammer2_raid6_subcol_net(hammer2_chain_t *chain)
{
	if (chain->flags & HAMMER2_CHAIN_SUBHELD) {
		atomic_add_long(&hammer2_rz_subcol_stale, 1);
		hammer2_raid6_subcol_done(chain);
	}
}

/*
 * chain_modify could not use the slot it was given (the dio read
 * failed): give it back.  A sub-column chain just returns its ticket,
 * the column is put by the pin as usual and the chain's bytes in it are
 * zero.  A private column that will never be put is released.
 */
void
hammer2_raid6_chain_release(hammer2_dev_t *hmp, hammer2_chain_t *chain)
{
	struct hammer2_open_row *r;
	uint64_t slot;
	int sub = 0;

	if (chain->flags & HAMMER2_CHAIN_SUBHELD) {
		hammer2_raid6_subcol_done(chain);
		return;
	}
	if (hammer2_raid6_bref_slot(hmp, &chain->bref, &slot)) {
		hammer2_spin_ex(&hmp->stripe_bitmap_spin);
		r = hammer2_raid6_open_row_find(hmp, slot);
		if (r && (r->sub_mask & (1U << chain->bref.copyid)))
			sub = 1;
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	}
	if (sub == 0) {
		hammer2_raid6_col_release(hmp, chain->bref.data_off &
		    HAMMER2_RAID6_COLUMN_MASK, chain->bref.copyid);
	}
}

/*
 * Reserve a column for a new chain or sub-column: a column of an open
 * row of the current generation if one has room, else a free slot,
 * registered as a new row.  Caller holds stripe_bitmap_spin and passes
 * a zeroed *newrowp, set to NULL if used (the caller frees it
 * otherwise, after releasing the spin).  Returns the column's per-disk
 * phys_off, its disk and its row.  ENOSPC if there is no free slot.
 */
static int
hammer2_raid6_col_reserve_locked(hammer2_dev_t *hmp,
				 struct hammer2_open_row **newrowp,
				 hammer2_off_t *phys_offp, int *diskp,
				 struct hammer2_open_row **rowp)
{
	hammer2_raid_config_t *rc = &hmp->raid_config;
	uint64_t stripe_unit = rc->stripe_unit;
	uint64_t max_stripes = hmp->stripe_num_slots;
	uint64_t slot;
	uint64_t start;
	uint64_t byte_idx;
	int bit_idx;
	int disk_idx;
	int p_disk, q_disk;
	hammer2_off_t phys_off;
	hammer2_off_t pack_off;
	int pack_disk_idx;
	uint32_t failed_mask = 0;
	int d, tries;

	/*
	 * 6C packing: try to land in an existing open row first so a row
	 * can be filled with up to ndata chains before P/Q is computed.
	 */
	if (hammer2_raid6_open_row_pack_locked(hmp, &pack_off,
	    &pack_disk_idx, rowp)) {
		slot = hammer2_raid6_slot(pack_off, stripe_unit);
		hammer2_raid6_sm_touch(hmp, slot);
		if (hmp->stripe_bf_active)
			setbit(hmp->stripe_bf_new, slot);
		*phys_offp = pack_off;
		*diskp = pack_disk_idx;
		return 0;
	}

	/*
	 * Next free data slot from the cursor, wrapping once, with a data
	 * disk that is not P, Q or failed (round-robin).  A failed disk
	 * gets no data: a column there would only be rebuilt from parity
	 * and discarded.  If P/Q of the slot leave no live data disk (two
	 * data disks down), try the next slot: P/Q rotate, so one of any
	 * ndisks slots has a live data disk unless too many are failed.
	 */
	for (d = 0; d < rc->ndisks; d++) {
		if (hmp->raid_failed[d])
			failed_mask |= 1U << d;
	}
	start = hmp->stripe_cursor;
	if (start >= max_stripes)
		start = 0;
	for (tries = 0; ; tries++) {
		if (tries >= rc->ndisks)
			return ENOSPC;
		if (!hammer2_raid6_find_free_slot(hmp, start, max_stripes,
		    &slot) &&
		    !hammer2_raid6_find_free_slot(hmp, 0, start, &slot))
			return ENOSPC;
		hammer2_raid6_pq(slot, rc->ndisks, &p_disk, &q_disk);
		disk_idx = hammer2_raid6_pick_data_disk(hmp, p_disk, q_disk,
		    failed_mask);
		if (disk_idx >= 0)
			break;
		start = slot + 1;
		if (start >= max_stripes)
			start = 0;
	}
	byte_idx = slot / 8;
	bit_idx  = (int)(slot % 8);
	hmp->stripe_bitmap[byte_idx] |= (uint8_t)(1 << bit_idx);
	hammer2_raid6_sm_touch(hmp, slot);
	if (hmp->stripe_bf_active)
		setbit(hmp->stripe_bf_new, slot);
	hmp->stripe_cursor = slot + 1;

	phys_off = HAMMER2_ZONE_SEG64 + slot * stripe_unit;
	/*
	 * Register the newly-allocated row so subsequent allocations
	 * within the same TXG can pack into it.
	 */
	hammer2_raid6_open_row_register_locked(hmp, *newrowp, slot, phys_off,
					       disk_idx);
	*rowp = *newrowp;
	*newrowp = NULL;
	*phys_offp = phys_off;
	*diskp = disk_idx;
	return 0;
}

/*
 * Place a chain in the open sub-column, opening one in a new column if
 * there is none or the chain finds no aligned range.  Returns 0 with
 * data_off, copyid and a ticket set, ENOSPC, or 1 if the chain could not
 * be placed (the pin failed) and takes a private column instead.
 */
static int
hammer2_raid6_subcol_alloc(hammer2_dev_t *hmp, hammer2_chain_t *chain)
{
	struct hammer2_open_row *newrow;
	struct hammer2_open_row *row;
	struct hammer2_subcol *newsc;
	struct hammer2_subcol *sc;
	struct hammer2_subcol *oldsc = NULL;
	hammer2_io_t *olddio = NULL;
	hammer2_io_t *dio = NULL;
	hammer2_blockref_t bref;
	hammer2_off_t phys_off;
	int units = (int)(chain->bytes >> 10);
	int radix = 0;
	int disk;
	int off;
	int error;
	int n;

	for (n = (int)chain->bytes; n > 1; n >>= 1)
		radix++;
	newrow = kmalloc(sizeof(*newrow), M_HAMMER2, M_WAITOK | M_ZERO);
	newsc = kmalloc(sizeof(*newsc), M_HAMMER2, M_WAITOK | M_ZERO);

	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
again:
	sc = hmp->sc_open;
	if (sc != NULL) {
		if (sc->pinning) {
			/* its creator is still getting the dio */
			ssleep(&hmp->sc_open, &hmp->stripe_bitmap_spin, 0,
			       "h2rzsc", hz);
			goto again;
		}
		if (sc->row->gen == hmp->rz_gen &&
		    hammer2_raid6_subcol_find(sc->used_mask, units, &off)) {
			sc->used_mask |= (((uint64_t)1 << units) - 1) << off;
			sc->npending++;
			atomic_set_int(&chain->flags, HAMMER2_CHAIN_SUBHELD);
			phys_off = sc->row->phys_off;
			disk = sc->disk;
			if (sc->used_mask == ~(uint64_t)0)
				(void)hammer2_raid6_subcol_close_locked(hmp,
									sc);
			hammer2_spin_unex(&hmp->stripe_bitmap_spin);
			kfree(newrow, M_HAMMER2);
			kfree(newsc, M_HAMMER2);
			chain->bref.data_off = phys_off |
			    ((hammer2_off_t)off << 10) | (hammer2_off_t)radix;
			chain->bref.copyid = (uint8_t)disk;
			atomic_add_long(&hammer2_rz_subcol_chains, 1);
			return 0;
		}
		/* full, or no aligned range: close it and open the next */
		atomic_add_long(&hammer2_rz_subcol_nofit, 1);
		olddio = hammer2_raid6_subcol_close_locked(hmp, sc);
		oldsc = sc;
	}

	error = hammer2_raid6_col_reserve_locked(hmp, &newrow, &phys_off,
						 &disk, &row);
	if (error) {
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		if (olddio)
			hammer2_raid6_subcol_drop(oldsc, olddio);
		if (newrow)
			kfree(newrow, M_HAMMER2);
		kfree(newsc, M_HAMMER2);
		return error;
	}
	sc = newsc;
	newsc = NULL;
	sc->row = row;
	sc->disk = disk;
	sc->pinning = 1;
	sc->npending = 1;
	sc->used_mask = (((uint64_t)1 << units) - 1);	/* at offset 0 */
	row->sub_mask |= 1U << disk;
	row->sub[disk] = sc;
	hmp->sc_open = sc;
	atomic_set_int(&chain->flags, HAMMER2_CHAIN_SUBHELD);
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	if (newrow)
		kfree(newrow, M_HAMMER2);
	if (olddio)
		hammer2_raid6_subcol_drop(oldsc, olddio);
	atomic_add_long(&hammer2_rz_cols_alloc, 1);
	atomic_add_long(&hammer2_rz_subcol_open, 1);

	/*
	 * The pin: the whole column, NEW, so the buffer is zero-filled once
	 * and every chain that follows finds the dio good and takes its own
	 * ref.  Other allocators wait for pinning to clear.
	 */
	bzero(&bref, sizeof(bref));
	bref.type = HAMMER2_BREF_TYPE_DATA;
	bref.copyid = (uint8_t)disk;
	error = hammer2_io_new(hmp, HAMMER2_BREF_TYPE_DATA,
			       phys_off | HAMMER2_PBUFRADIX,
			       HAMMER2_PBUFSIZE, &dio, &bref);

	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	sc->pinning = 0;
	if (error == 0) {
		sc->dio = dio;
	} else {
		/* give the reservation up; the chain takes a private column */
		sc->closing = 1;
		sc->npending--;
		if (hmp->sc_open == sc)
			hmp->sc_open = NULL;
		row->sub[disk] = NULL;
		atomic_clear_int(&chain->flags, HAMMER2_CHAIN_SUBHELD);
	}
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	wakeup(&hmp->sc_open);
	if (error) {
		hammer2_io_putblk(&dio);
		hammer2_raid6_col_release(hmp, phys_off, disk);
		kfree(sc, M_HAMMER2);
		return 1;
	}
	chain->bref.data_off = phys_off | (hammer2_off_t)radix;
	chain->bref.copyid = (uint8_t)disk;
	atomic_add_long(&hammer2_rz_subcol_chains, 1);
	return 0;
}

/*
 * A chain modified again while MODIFIED: should it take a fresh slot
 * (return 1) or reuse its column (0)?  The column of a chain that has
 * arrived, or whose row has sealed, is not ours any more.  A pending
 * private one is, and the chain may have a new size
 * (hammer2_chain_resize sets chain->bytes first), so it is re-placed
 * inside the column.
 *
 * A pending sub-column column is shared.  While the sub-column is open
 * (nothing of it has been put) the chain keeps its range if the new
 * size fits it and otherwise takes a free aligned range of the same
 * column; if there is none, or the sub-column is closed, it takes a
 * fresh slot and the old range stays a hole (oct-review.md section 11.4,
 * "Arrived").
 */
int
hammer2_raid6_col_rewrite(hammer2_dev_t *hmp, hammer2_chain_t *chain)
{
	struct hammer2_open_row *r;
	struct hammer2_subcol *sc;
	hammer2_io_t *dio = NULL;
	hammer2_off_t doff;
	uint64_t slot;
	int d = chain->bref.copyid;
	int units, ounits, off;

	if (!hammer2_raid6_bref_slot(hmp, &chain->bref, &slot))
		return 0;
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	r = isset(hmp->stripe_open, slot) ?
	    hammer2_raid6_open_row_find(hmp, slot) : NULL;
	if (r == NULL || (r->put_mask & (1U << d))) {
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		return 1;
	}
	if ((r->sub_mask & (1U << d)) == 0) {
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		hammer2_raid6_replace_private(chain);
		return 0;
	}
	sc = r->sub[d];
	if (sc == NULL || sc->closing || sc->pinning) {
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		return 1;
	}
	units = (int)(chain->bytes >> 10);
	ounits = (chain->bref.data_off & HAMMER2_OFF_MASK_RADIX) ?
	    (int)((1U << (int)(chain->bref.data_off &
	    HAMMER2_OFF_MASK_RADIX)) >> 10) : 0;
	if (units > 32 || units == 0) {
		/* not a sub-column size any more: a private column */
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		return 1;
	}
	if (units <= ounits) {
		/* the range it has is big enough; the radix shrinks */
		if ((chain->flags & HAMMER2_CHAIN_SUBHELD) == 0) {
			sc->npending++;
			atomic_set_int(&chain->flags, HAMMER2_CHAIN_SUBHELD);
		}
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		atomic_add_long(&hammer2_rz_subcol_inplace, 1);
		return 0;
	}
	if (hammer2_raid6_subcol_find(sc->used_mask, units, &off)) {
		sc->used_mask |= (((uint64_t)1 << units) - 1) << off;
		if ((chain->flags & HAMMER2_CHAIN_SUBHELD) == 0) {
			sc->npending++;
			atomic_set_int(&chain->flags, HAMMER2_CHAIN_SUBHELD);
		}
		doff = chain->bref.data_off;
		doff &= ~(hammer2_off_t)((HAMMER2_PBUFSIZE - 1) &
					 ~HAMMER2_OFF_MASK_RADIX);
		chain->bref.data_off = doff | ((hammer2_off_t)off << 10);
		if (sc->used_mask == ~(uint64_t)0)
			dio = hammer2_raid6_subcol_close_locked(hmp, sc);
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		if (dio)
			hammer2_raid6_subcol_drop(sc, dio);
		atomic_add_long(&hammer2_rz_subcol_chains, 1);
		return 0;
	}
	/* no room to grow: close it, the chain takes a fresh slot */
	atomic_add_long(&hammer2_rz_subcol_nofit, 1);
	dio = hammer2_raid6_subcol_close_locked(hmp, sc);
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	if (dio)
		hammer2_raid6_subcol_drop(sc, dio);
	return 1;
}

/*
 * Allocate a physical stripe slot for a RAIDZ2-native (v3) data column.
 * Sets chain->bref.data_off to the physical column offset on the chosen disk
 * and chain->bref.copyid to the disk index (0..ndisks-1).
 *
 * Returns 0 on success, ENOSPC if no free stripe slot is available.
 *
 * The caller holds the chain in the appropriate state for modification.
 * The stripe bitmap spinlock protects concurrent alloc/free.
 *
 * With vfs.hammer2.raid6_subcol_max set, a DATA chain of that size or
 * less shares a column (hammer2_raid6_subcol_alloc); otherwise, and for
 * everything else, every chain takes a column of its own.
 */
int
hammer2_raid6_stripe_alloc(hammer2_dev_t *hmp, hammer2_chain_t *chain)
{
	hammer2_raid_config_t *rc = &hmp->raid_config;
	struct hammer2_open_row *newrow;
	struct hammer2_open_row *row;
	hammer2_off_t phys_off;
	int disk_idx;
	int radix;
	int error;
	int n;

	/*
	 * The chain is moving to a new range: it gives back a ticket it
	 * still holds in the column it is leaving.
	 */
	if (chain->flags & HAMMER2_CHAIN_SUBHELD)
		hammer2_raid6_subcol_done(chain);

	if (hammer2_raid6_subcol_max >= HAMMER2_ALLOC_MIN &&
	    chain->bref.type == HAMMER2_BREF_TYPE_DATA &&
	    chain->bytes >= HAMMER2_ALLOC_MIN &&
	    chain->bytes <= 32768 &&
	    chain->bytes <= (size_t)hammer2_raid6_subcol_max &&
	    (chain->bytes & (chain->bytes - 1)) == 0) {
		error = hammer2_raid6_subcol_alloc(hmp, chain);
		if (error <= 0)
			return error;
	}

	/*
	 * The open_rows entry for a new row, allocated here because
	 * kmalloc(M_WAITOK) may sleep and the scan holds a spinlock.
	 */
	newrow = kmalloc(sizeof(*newrow), M_HAMMER2, M_WAITOK | M_ZERO);
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	error = hammer2_raid6_col_reserve_locked(hmp, &newrow, &phys_off,
						 &disk_idx, &row);
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	if (newrow)
		kfree(newrow, M_HAMMER2);
	if (error)
		return error;

	/* Compute radix (log2 of chain->bytes) */
	radix = 0;
	n = chain->bytes;
	while (n > 1) { n >>= 1; radix++; }

	/*
	 * v3 encoding: bref.data_off holds only per-disk phys_off | radix.
	 * Disk identity lives exclusively in bref.copyid.  The DIO cache
	 * synthesizes a (disk_idx<<56)|phys_off key at lookup time to keep
	 * per-disk entries distinct.
	 */
	chain->bref.data_off = phys_off |
	    hammer2_raid6_test_off(hammer2_raid6_slot(phys_off,
	    rc->stripe_unit), chain->bytes) | (hammer2_off_t)radix;
	chain->bref.copyid   = (uint8_t)disk_idx;
	atomic_add_long(&hammer2_rz_cols_alloc, 1);

	return 0;
}

/*
 * v3 bulkfree (docs/capacity.md, Freeing).
 *
 * Data slots are never freed when a chain is modified or deleted: a
 * snapshot may still reference the old block, and the tree that drops
 * it may not be committed yet.  Instead the bulkfree ioctl scans a
 * snapshot of the committed topology, every PFS and snapshot included,
 * and hammer2_raid6_bf_mark() records each data slot it references.
 *
 * Flushes do not wait for frontend transactions, so a slot allocated
 * just before the pass may be in no committed tree yet.  Freeing is
 * therefore two-stage, as in the freemap: a slot that a pass finds
 * unreferenced is staged, and freed by the next pass if that one finds
 * it unreferenced too.  A slot allocated while a pass runs
 * (stripe_bf_new) is kept and unstaged.  The bulkfree ioctl syncs
 * before every pass, so the two scans see different commits.
 *
 * The staged set is in memory only; after a remount the first pass
 * stages again.
 *
 * Liveness is kept per column.  The space map stays per row (one
 * in-use byte per slot, v1 format, unchanged), because a sealed row's
 * P/Q cover all its columns and a dead column cannot be reused without
 * a read-modify-write; so a row is freed when no column of it is live,
 * exactly as before.  Several chains share a column (sub-columns), and
 * the column, hence the row, stays until the last of them is gone: the
 * scan ORs a bit per column (the chain's disk, copyid) into
 * stripe_bf_seen[slot], and a chain dying only drops out of the next
 * scan.  The mask is rebuilt by every scan and never written to disk,
 * so a crash cannot leave it stale and the on-disk map keeps its meaning
 * for an older kernel.  It gives the count of live and dead columns
 * (vfs.hammer2.rz_bf_*) and is what a later resilver or scrub can use to
 * skip dead columns.
 */
void
hammer2_raid6_bf_begin(hammer2_dev_t *hmp)
{
	bzero(hmp->stripe_bf_seen, (size_t)hmp->stripe_num_slots);
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	bzero(hmp->stripe_bf_new, hmp->stripe_bitmap_size);
	hmp->stripe_bf_active = 1;
	hmp->stripe_bf_complete = 0;
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);
}

/*
 * Scan callback: record a referenced data slot and return 1, or return
 * 0 if the blockref is not a v3 data slot.  Only the scan writes
 * stripe_bf_seen.
 */
int
hammer2_raid6_bf_mark(hammer2_dev_t *hmp, const hammer2_blockref_t *bref)
{
	uint64_t slot;

	if (!hammer2_raid6_bref_slot(hmp, bref, &slot))
		return 0;
	hmp->stripe_bf_seen[slot] |= HAMMER2_RAID6_BF_COLBIT(bref->copyid);
	return 1;
}

/*
 * End a pass.  If the scan covered the whole committed tree
 * (stripe_bf_complete, set by hammer2_bulkfree_pass), apply it to the
 * space map one page at a time.
 */
void
hammer2_raid6_bf_end(hammer2_dev_t *hmp)
{
	uint64_t nslots = hmp->stripe_num_slots;
	uint64_t base;
	uint64_t slot;
	uint64_t end;
	long nfreed = 0;
	long nstaged = 0;
	long nfixed = 0;
	long nrows = 0;
	long ncols = 0;
	long nheld = 0;
	uint8_t *dmap = NULL;

	if (hmp->stripe_bf_complete == 0) {
		hammer2_spin_ex(&hmp->stripe_bitmap_spin);
		hmp->stripe_bf_active = 0;
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
		kprintf("hammer2: v3 bulkfree: scan incomplete, "
			"space map unchanged\n");
		return;
	}

	/*
	 * Discard (vfs.hammer2.discard): rows this pass frees stay
	 * allocated in the map, marked in dmap, until their deletes are
	 * done; see hammer2_raid6_discard().
	 */
	if (hammer2_discard && hmp->raid_nfailed == 0 &&
	    hmp->rebuild_active == 0 && hmp->ronly == 0)
		dmap = kmalloc(hmp->stripe_bitmap_size, M_HAMMER2,
			       M_WAITOK | M_ZERO);

	for (base = 0; base < nslots; base += HAMMER2_SM_PAGE_SLOTS) {
		end = base + HAMMER2_SM_PAGE_SLOTS;
		if (end > nslots)
			end = nslots;
		hammer2_spin_ex(&hmp->stripe_bitmap_spin);
		for (slot = base; slot < end; slot++) {
			/*
			 * A row that is still open has columns in flight
			 * that no committed tree references yet: neither
			 * free it nor stage it.
			 */
			if (isset(hmp->stripe_open, slot))
				continue;
			if (hmp->stripe_bf_seen[slot] ||
			    isset(hmp->stripe_bf_new, slot)) {
				clrbit(hmp->stripe_bf_staged, slot);
				if (hmp->stripe_bf_seen[slot]) {
					++nrows;
					ncols += bitcount32(
					    hmp->stripe_bf_seen[slot]);
				}
				/*
				 * Referenced by the committed tree but
				 * free in the map: take it back.
				 */
				if (isclr(hmp->stripe_bitmap, slot) &&
				    isclr(hmp->stripe_bf_new, slot) &&
				    hammer2_raid6_slot_is_data(hmp, slot)) {
					setbit(hmp->stripe_bitmap, slot);
					hammer2_raid6_sm_touch(hmp, slot);
					++nfixed;
				}
				continue;
			}
			if (isclr(hmp->stripe_bitmap, slot)) {
				clrbit(hmp->stripe_bf_staged, slot);
				continue;
			}
			if (isset(hmp->stripe_bf_staged, slot)) {
				clrbit(hmp->stripe_bf_staged, slot);
				if (dmap && hammer2_raid6_slot_is_data(hmp, slot)) {
					setbit(dmap, slot);
					++nheld;
				} else {
					clrbit(hmp->stripe_bitmap, slot);
					hmp->rz_free_epoch++;
					hammer2_raid6_sm_touch(hmp, slot);
				}
				++nfreed;
			} else {
				setbit(hmp->stripe_bf_staged, slot);
				++nstaged;
			}
		}
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);
	}
	hammer2_spin_ex(&hmp->stripe_bitmap_spin);
	hmp->stripe_bf_active = 0;
	hmp->stripe_used_ticks = 0;
	hammer2_spin_unex(&hmp->stripe_bitmap_spin);

	/*
	 * A row referenced by the committed tree holds ndata columns, of
	 * which popcount(mask) are live.  The others are dead: no chain
	 * is in them (or the row was sealed short), and they stay held
	 * until the row's last live column dies (no hole reuse, 11.6).
	 */
	hammer2_rz_bf_rows_freed += nfreed;
	hammer2_rz_bf_reclaimed += nfixed;
	hammer2_rz_bf_rows_live = nrows;
	hammer2_rz_bf_cols_live = ncols;
	hammer2_rz_bf_cols_dead =
	    nrows * (long)hmp->raid_config.ndata - ncols;
	kprintf("hammer2: v3 bulkfree: %ld rows freed, %ld staged, "
		"%ld reclaimed; %ld rows live, %ld columns live, "
		"%ld dead\n", nfreed, nstaged, nfixed, nrows, ncols,
		hammer2_rz_bf_cols_dead);
	if (dmap) {
		if (nheld)
			hammer2_raid6_discard(hmp, dmap);
		kfree(dmap, M_HAMMER2);
	}
}

/*
 * Return 1 if member d takes deletes.  A zero-length DAIOCTRIM is the
 * query: da(4) answers 0 when it has a delete method (UNMAP or ATA
 * TRIM), EOPNOTSUPP when not, and other drivers ENOTTY.  Only da(4) is
 * asked to delete, so a driver that does not handle BUF_CMD_FREEBLKS
 * (virtio_blk asserts on it) never sees one.
 */
static int
hammer2_raid6_discard_ok(hammer2_dev_t *hmp, int d)
{
	off_t del[2] = { 0, 0 };
	struct vnode *devvp;

	if (hmp->raid_failed[d] || !hammer2_raid6_disk_writable(hmp, d) ||
	    hmp->volumes[d].dev == NULL ||
	    (devvp = hmp->volumes[d].dev->devvp) == NULL)
		return 0;
	return (VOP_IOCTL(devvp, DAIOCTRIM, (void *)del, 0, curthread->td_ucred,
			  NULL) == 0);
}

/*
 * Return 1 if a member has a delayed write cached for one of the rows
 * [phys, phys + n * su): something still means to write there, so the
 * rows are not discarded.  A clean cached buffer is harmless: a reused
 * row is written whole (data, zeroed unused columns, P/Q) from memory.
 */
static int
hammer2_raid6_discard_busy(hammer2_dev_t *hmp, hammer2_off_t phys,
			   uint64_t n)
{
	uint64_t su = hmp->raid_config.stripe_unit;
	struct buf *bp;
	uint64_t i;
	int d;

	for (d = 0; d < hmp->raid_config.ndisks; d++) {
		if (hmp->volumes[d].dev == NULL ||
		    hmp->volumes[d].dev->devvp == NULL)
			continue;
		for (i = 0; i < n; i++) {
			bp = findblk(hmp->volumes[d].dev->devvp,
				     phys + i * su, FINDBLK_TEST);
			if (bp && (bp->b_flags & B_DELWRI))
				return 1;
		}
	}
	return 0;
}

/*
 * Delete the rows a bulkfree pass just freed (dmap) on every member,
 * then hand them to the allocator.  Design: oct-review.md section 13.
 *
 * A row is one stripe_unit at the same offset on every member: its P, Q
 * and data columns.  Once the whole row is free nothing in any column is
 * needed, so the member range of a run of free rows is simply
 * [phys, phys + run * su) on each disk, whatever the P/Q rotation.
 * Reserved and metadata areas are never data slots, so they break runs.
 *
 * The rows stay set in the stripe bitmap until their deletes have
 * completed, so the allocator cannot hand one out while a delete for it
 * is in flight (which would destroy the new data).  Called with bflock
 * held at the end of a pass, so no other pass runs.  Rows that cannot
 * be deleted (a member failed or is rebuilding, unmount, the sysctl
 * turned off, a delayed write still cached) are released without a
 * delete.  Rate limited by vfs.hammer2.discard_rate.
 */
void
hammer2_raid6_discard(hammer2_dev_t *hmp, uint8_t *dmap)
{
	uint64_t su = hmp->raid_config.stripe_unit;
	uint64_t nslots = hmp->stripe_num_slots;
	int ndisks = hmp->raid_config.ndisks;
	struct buf *bps[HAMMER2_MAX_VOLUMES];
	int can[HAMMER2_MAX_VOLUMES];
	hammer2_off_t phys;
	uint64_t slot, run, i, batch;
	long nrows = 0, ncmds = 0, nerr = 0, nskip = 0;
	int d, go, nmem = 0, nmem0;

	for (d = 0; d < ndisks; d++) {
		can[d] = hammer2_raid6_discard_ok(hmp, d);
		nmem += can[d];
	}
	nmem0 = nmem;
	batch = hammer2_discard_batch > 0 ? hammer2_discard_batch : 1;
	if (batch * su > 0x40000000)		/* b_bcount is an int */
		batch = 0x40000000 / su;

	for (slot = 0; slot < nslots; slot += run) {
		run = 1;
		if (isclr(dmap, slot))
			continue;
		while (slot + run < nslots && run < batch &&
		       isset(dmap, slot + run))
			run++;
		phys = HAMMER2_ZONE_SEG64 + slot * su;

		go = (nmem > 0 && hammer2_discard && hmp->raid_abort == 0 &&
		      hmp->raid_nfailed == 0 && hmp->rebuild_active == 0);
		if (go) {
			for (i = 0; i < run; i++)
				hammer2_pq_wait_slot(hmp, phys + i * su);
			/* keeps a scrub repair (exclusive) out meanwhile */
			lockmgr(&hmp->rebuild_lk, LK_SHARED);
			if (hammer2_raid6_discard_busy(hmp, phys, run)) {
				lockmgr(&hmp->rebuild_lk, LK_RELEASE);
				go = 0;
			}
		}
		if (go) {
			for (d = 0; d < ndisks; d++) {
				struct buf *bp;

				bps[d] = NULL;
				if (!can[d])
					continue;
				bp = getpbuf(NULL);
				bp->b_cmd = BUF_CMD_FREEBLKS;
				bp->b_bio1.bio_offset = phys;
				bp->b_bcount = (int)(run * su);
				bp->b_bio1.bio_flags |= BIO_SYNC;
				bp->b_bio1.bio_done = biodone_sync;
				bps[d] = bp;
				vn_strategy(hmp->volumes[d].dev->devvp,
					    &bp->b_bio1);
			}
			for (d = 0; d < ndisks; d++) {
				struct buf *bp = bps[d];

				if (bp == NULL)
					continue;
				biowait(&bp->b_bio1, "h2disc");
				if (bp->b_flags & B_ERROR) {
					++nerr;
					if (bp->b_error == EOPNOTSUPP) {
						can[d] = 0;
						--nmem;
					}
				} else {
					++ncmds;
				}
				relpbuf(bp, NULL);
			}
			lockmgr(&hmp->rebuild_lk, LK_RELEASE);
			nrows += run;
		} else {
			nskip += run;
		}

		hammer2_spin_ex(&hmp->stripe_bitmap_spin);
		for (i = 0; i < run; i++) {
			clrbit(hmp->stripe_bitmap, slot + i);
			hammer2_raid6_sm_touch(hmp, slot + i);
		}
		hmp->rz_free_epoch++;
		hammer2_spin_unex(&hmp->stripe_bitmap_spin);

		if (go && hammer2_discard_rate > 0) {
			int ticks = (int)(run * hz / hammer2_discard_rate);

			if (ticks > 0)
				tsleep(&hmp->raid_abort, 0, "h2drate", ticks);
		}
	}
	hammer2_rz_discard_rows += nrows;
	hammer2_rz_discard_cmds += ncmds;
	hammer2_rz_discard_errors += nerr;
	hammer2_rz_discard_skipped += nskip;
	kprintf("hammer2: v3 discard: %ld rows on %d members, %ld commands, "
		"%ld errors, %ld rows skipped\n", nrows, nmem0, ncmds, nerr,
		nskip);
}
