/*
 * Copyright (c) 2011-2020 The DragonFly Project.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@dragonflybsd.org>
 * by Venkatesh Srinivas <vsrinivas@dragonflybsd.org>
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
/*
 * Ioctl Functions.
 *
 * WARNING! The ioctl functions which manipulate the connection state need
 *	    to be able to run without deadlock on the volume's chain lock.
 *	    Most of these functions use a separate lock.
 */

#include "hammer2.h"
#include "hammer2_raid6.h"

#include <sys/kern_syscall.h>
#include <sys/nlookup.h>

static int hammer2_ioctl_version_get(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_recluster(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_remote_scan(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_remote_add(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_remote_del(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_remote_rep(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_socket_get(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_socket_set(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_pfs_get(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_pfs_lookup(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_pfs_create(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_pfs_snapshot(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_pfs_delete(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_inode_get(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_inode_set(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_debug_dump(hammer2_inode_t *ip, u_int flags);
static int hammer2_ioctl_emerg_mode(hammer2_inode_t *ip, u_int mode);
static int hammer2_ioctl_growfs(hammer2_inode_t *ip, void *data,
			struct ucred *cred);
//static int hammer2_ioctl_inode_comp_set(hammer2_inode_t *ip, void *data);
//static int hammer2_ioctl_inode_comp_rec_set(hammer2_inode_t *ip, void *data);
//static int hammer2_ioctl_inode_comp_rec_set2(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_bulkfree_scan(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_destroy(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_volume_list(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_raid_replace(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_raid_fail_disk(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_resilver_status(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_raid_scrub(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_raid_long(hammer2_inode_t *ip, void *data,
			int (*func)(hammer2_inode_t *, void *));
static int hammer2_ioctl_raid_scrub_status(hammer2_inode_t *ip, void *data);
static int hammer2_ioctl_raid_stats(hammer2_inode_t *ip, void *data,
			struct ucred *cred);

int
hammer2_ioctl(hammer2_inode_t *ip, u_long com, void *data, int fflag,
	      struct ucred *cred)
{
	int error;

	/*
	 * Standard root cred checks, will be selectively ignored below
	 * for ioctls that do not require root creds.
	 */
	error = caps_priv_check(cred, SYSCAP_NOVFS_IOCTL);

	switch(com) {
	case HAMMER2IOC_VERSION_GET:
		error = hammer2_ioctl_version_get(ip, data);
		break;
	case HAMMER2IOC_RECLUSTER:
		if (error == 0)
			error = hammer2_ioctl_recluster(ip, data);
		break;
	case HAMMER2IOC_REMOTE_SCAN:
		if (error == 0)
			error = hammer2_ioctl_remote_scan(ip, data);
		break;
	case HAMMER2IOC_REMOTE_ADD:
		if (error == 0)
			error = hammer2_ioctl_remote_add(ip, data);
		break;
	case HAMMER2IOC_REMOTE_DEL:
		if (error == 0)
			error = hammer2_ioctl_remote_del(ip, data);
		break;
	case HAMMER2IOC_REMOTE_REP:
		if (error == 0)
			error = hammer2_ioctl_remote_rep(ip, data);
		break;
	case HAMMER2IOC_SOCKET_GET:
		if (error == 0)
			error = hammer2_ioctl_socket_get(ip, data);
		break;
	case HAMMER2IOC_SOCKET_SET:
		if (error == 0)
			error = hammer2_ioctl_socket_set(ip, data);
		break;
	case HAMMER2IOC_PFS_GET:
		if (error == 0)
			error = hammer2_ioctl_pfs_get(ip, data);
		break;
	case HAMMER2IOC_PFS_LOOKUP:
		if (error == 0)
			error = hammer2_ioctl_pfs_lookup(ip, data);
		break;
	case HAMMER2IOC_PFS_CREATE:
		if (error == 0)
			error = hammer2_ioctl_pfs_create(ip, data);
		break;
	case HAMMER2IOC_PFS_DELETE:
		if (error == 0)
			error = hammer2_ioctl_pfs_delete(ip, data);
		break;
	case HAMMER2IOC_PFS_SNAPSHOT:
		if (error == 0)
			error = hammer2_ioctl_pfs_snapshot(ip, data);
		break;
	case HAMMER2IOC_INODE_GET:
		error = hammer2_ioctl_inode_get(ip, data);
		break;
	case HAMMER2IOC_INODE_SET:
		if (error == 0)
			error = hammer2_ioctl_inode_set(ip, data);
		break;
	case HAMMER2IOC_BULKFREE_SCAN:
		error = hammer2_ioctl_bulkfree_scan(ip, data);
		break;
	case HAMMER2IOC_BULKFREE_ASYNC:
		error = hammer2_ioctl_bulkfree_scan(ip, NULL);
		break;
	case HAMMER2IOC_DESTROY:
		if (error == 0)
			error = hammer2_ioctl_destroy(ip, data);
		break;
	case HAMMER2IOC_DEBUG_DUMP:
		error = hammer2_ioctl_debug_dump(ip, *(u_int *)data);
		break;
	case HAMMER2IOC_EMERG_MODE:
		if (error == 0)
			error = hammer2_ioctl_emerg_mode(ip, *(u_int *)data);
		break;
	case HAMMER2IOC_GROWFS:
		if (error == 0)
			error = hammer2_ioctl_growfs(ip, data, cred);
		break;
	case HAMMER2IOC_VOLUME_LIST:
		if (error == 0)
			error = hammer2_ioctl_volume_list(ip, data);
		break;
	case HAMMER2IOC_RAID_REPLACE:
		if (error == 0)
			error = hammer2_ioctl_raid_long(ip, data,
			    hammer2_ioctl_raid_replace);
		break;
	case HAMMER2IOC_RAID_FAIL_DISK:
		if (error == 0)
			error = hammer2_ioctl_raid_fail_disk(ip, data);
		break;
	case HAMMER2IOC_RAID_RESILVER_STATUS:
		/* No privilege required — read-only status query */
		error = hammer2_ioctl_resilver_status(ip, data);
		break;
	case HAMMER2IOC_RAID_SCRUB:
		if (error == 0)
			error = hammer2_ioctl_raid_long(ip, data,
			    hammer2_ioctl_raid_scrub);
		break;
	case HAMMER2IOC_RAID_SCRUB_STATUS:
		/* No privilege required — read-only status query */
		error = hammer2_ioctl_raid_scrub_status(ip, data);
		break;
	case HAMMER2IOC_RAID_STATS:
		/* reading needs no privilege; zeroing is checked inside */
		error = hammer2_ioctl_raid_stats(ip, data, cred);
		break;
	case FIOSEEKDATA:
	case FIOSEEKHOLE:
		if (error == 0)
			error = EOPNOTSUPP;
#if 0
			/* doesn't work correctly yet */
			error = vn_bmap_seekhole(ip->vp, com, (off_t *)data,
			    cred);
#endif
		break;
	default:
		error = EOPNOTSUPP;
		break;
	}
	return (error);
}

/*
 * Retrieve version and basic info
 */
static int
hammer2_ioctl_version_get(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_version_t *version = data;
	hammer2_dev_t *hmp;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp)
		version->version = hmp->voldata.version;
	else
		version->version = -1;
	return 0;
}

static int
hammer2_ioctl_recluster(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_recluster_t *recl = data;
	struct vnode *vproot;
	struct file *fp;
	hammer2_cluster_t *cluster;
	int error;

	fp = holdfp(curthread, recl->fd, -1);
	if (fp) {
		error = VFS_ROOT(ip->pmp->mp, &vproot);
		if (error == 0) {
			cluster = &ip->pmp->iroot->cluster;
			if (cluster->focus != NULL) {
				hammer2_cluster_reconnect(cluster->focus->hmp,
							  fp);
				error = 0;
			} else if (cluster->nchains == 1 &&
				   cluster->array[0].chain != NULL) {
				hammer2_cluster_reconnect(
					cluster->array[0].chain->hmp, fp);
				error = 0;
			} else {
				kprintf("hammer2: recluster: "
					"nchains=%d focus=%p\n",
					cluster->nchains, cluster->focus);
				error = EINVAL;
			}
			vput(vproot);
		}
	} else {
		error = EINVAL;
	}
	return error;
}

/*
 * Retrieve information about a remote
 */
static int
hammer2_ioctl_remote_scan(hammer2_inode_t *ip, void *data)
{
	hammer2_dev_t *hmp;
	hammer2_ioc_remote_t *remote = data;
	int copyid = remote->copyid;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);

	if (copyid < 0 || copyid >= HAMMER2_COPYID_COUNT)
		return (EINVAL);

	hammer2_voldata_lock(hmp);
	remote->copy1 = hmp->voldata.copyinfo[copyid];
	hammer2_voldata_unlock(hmp);

	/*
	 * Adjust nextid (GET only)
	 */
	while (++copyid < HAMMER2_COPYID_COUNT &&
	       hmp->voldata.copyinfo[copyid].copyid == 0) {
		;
	}
	if (copyid == HAMMER2_COPYID_COUNT)
		remote->nextid = -1;
	else
		remote->nextid = copyid;

	return(0);
}

/*
 * Add new remote entry
 */
static int
hammer2_ioctl_remote_add(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_remote_t *remote = data;
	hammer2_pfs_t *pmp = ip->pmp;
	hammer2_dev_t *hmp;
	int copyid = remote->copyid;
	int error = 0;

	hmp = pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);
	if (copyid >= HAMMER2_COPYID_COUNT)
		return (EINVAL);

	hammer2_voldata_lock(hmp);
	if (copyid < 0) {
		for (copyid = 1; copyid < HAMMER2_COPYID_COUNT; ++copyid) {
			if (hmp->voldata.copyinfo[copyid].copyid == 0)
				break;
		}
		if (copyid == HAMMER2_COPYID_COUNT) {
			error = ENOSPC;
			goto failed;
		}
	}
	hammer2_voldata_modify(hmp);
	remote->copy1.copyid = copyid;
	hmp->voldata.copyinfo[copyid] = remote->copy1;
	hammer2_volconf_update(hmp, copyid);
failed:
	hammer2_voldata_unlock(hmp);
	return (error);
}

/*
 * Delete existing remote entry
 */
static int
hammer2_ioctl_remote_del(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_remote_t *remote = data;
	hammer2_pfs_t *pmp = ip->pmp;
	hammer2_dev_t *hmp;
	int copyid = remote->copyid;
	int error = 0;

	hmp = pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);
	if (copyid >= HAMMER2_COPYID_COUNT)
		return (EINVAL);
	remote->copy1.path[sizeof(remote->copy1.path) - 1] = 0;
	hammer2_voldata_lock(hmp);
	if (copyid < 0) {
		for (copyid = 1; copyid < HAMMER2_COPYID_COUNT; ++copyid) {
			if (hmp->voldata.copyinfo[copyid].copyid == 0)
				continue;
			if (strcmp(remote->copy1.path,
			    hmp->voldata.copyinfo[copyid].path) == 0) {
				break;
			}
		}
		if (copyid == HAMMER2_COPYID_COUNT) {
			error = ENOENT;
			goto failed;
		}
	}
	hammer2_voldata_modify(hmp);
	hmp->voldata.copyinfo[copyid].copyid = 0;
	hammer2_volconf_update(hmp, copyid);
failed:
	hammer2_voldata_unlock(hmp);
	return (error);
}

/*
 * Replace existing remote entry
 */
static int
hammer2_ioctl_remote_rep(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_remote_t *remote = data;
	hammer2_dev_t *hmp;
	int copyid = remote->copyid;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);
	if (copyid < 0 || copyid >= HAMMER2_COPYID_COUNT)
		return (EINVAL);

	hammer2_voldata_lock(hmp);
	hammer2_voldata_modify(hmp);
	/*hammer2_volconf_update(hmp, copyid);*/
	hammer2_voldata_unlock(hmp);

	return(0);
}

/*
 * Retrieve communications socket
 */
static int
hammer2_ioctl_socket_get(hammer2_inode_t *ip, void *data)
{
	return (EOPNOTSUPP);
}

/*
 * Set communications socket for connection
 */
static int
hammer2_ioctl_socket_set(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_remote_t *remote = data;
	hammer2_dev_t *hmp;
	int copyid = remote->copyid;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);
	if (copyid < 0 || copyid >= HAMMER2_COPYID_COUNT)
		return (EINVAL);

	hammer2_voldata_lock(hmp);
	hammer2_voldata_unlock(hmp);

	return(0);
}

/*
 * Used to scan and retrieve PFS information.  PFS's are directories under
 * the super-root.
 *
 * To scan PFSs pass name_key=0.  The function will scan for the next
 * PFS and set all fields, as well as set name_next to the next key.
 * When no PFSs remain, name_next is set to (hammer2_key_t)-1.
 *
 * To retrieve a particular PFS by key, specify the key but note that
 * the ioctl will return the lowest key >= specified_key, so the caller
 * must verify the key.
 *
 * To retrieve the PFS associated with the file descriptor, pass
 * name_key set to (hammer2_key_t)-1.
 */
static int
hammer2_ioctl_pfs_get(hammer2_inode_t *ip, void *data)
{
	const hammer2_inode_data_t *ripdata;
	hammer2_dev_t *hmp;
	hammer2_ioc_pfs_t *pfs;
	hammer2_chain_t *parent;
	hammer2_chain_t *chain;
	hammer2_key_t key_next;
	hammer2_key_t save_key;
	int error;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);

	pfs = data;
	save_key = pfs->name_key;
	error = 0;

	/*
	 * Setup
	 */
	if (save_key == (hammer2_key_t)-1) {
		hammer2_inode_lock(ip->pmp->iroot, 0);
		parent = NULL;
		chain = hammer2_inode_chain(ip->pmp->iroot, 0,
					    HAMMER2_RESOLVE_ALWAYS |
					    HAMMER2_RESOLVE_SHARED);
	} else {
		hammer2_inode_lock(hmp->spmp->iroot, 0);
		parent = hammer2_inode_chain(hmp->spmp->iroot, 0,
					    HAMMER2_RESOLVE_ALWAYS |
					    HAMMER2_RESOLVE_SHARED);
		chain = hammer2_chain_lookup(&parent, &key_next,
					    pfs->name_key, HAMMER2_KEY_MAX,
					    &error,
					    HAMMER2_LOOKUP_SHARED);
	}

	/*
	 * Locate next PFS
	 */
	while (chain) {
		if (chain->bref.type == HAMMER2_BREF_TYPE_INODE)
			break;
		if (parent == NULL) {
			hammer2_chain_unlock(chain);
			hammer2_chain_drop(chain);
			chain = NULL;
			break;
		}
		chain = hammer2_chain_next(&parent, chain, &key_next,
					    key_next, HAMMER2_KEY_MAX,
					    &error,
					    HAMMER2_LOOKUP_SHARED);
	}
	error = hammer2_error_to_errno(error);

	/*
	 * Load the data being returned by the ioctl.
	 */
	if (chain && chain->error == 0) {
		ripdata = &chain->data->ipdata;
		pfs->name_key = ripdata->meta.name_key;
		pfs->pfs_type = ripdata->meta.pfs_type;
		pfs->pfs_subtype = ripdata->meta.pfs_subtype;
		pfs->pfs_clid = ripdata->meta.pfs_clid;
		pfs->pfs_fsid = ripdata->meta.pfs_fsid;
		KKASSERT(ripdata->meta.name_len < sizeof(pfs->name));
		bcopy(ripdata->filename, pfs->name, ripdata->meta.name_len);
		pfs->name[ripdata->meta.name_len] = 0;
		ripdata = NULL;	/* safety */

		/*
		 * Calculate name_next, if any.  We are only accessing
		 * chain->bref so we can ignore chain->error (if the key
		 * is used later it will error then).
		 */
		if (parent == NULL) {
			pfs->name_next = (hammer2_key_t)-1;
		} else {
			chain = hammer2_chain_next(&parent, chain, &key_next,
						    key_next, HAMMER2_KEY_MAX,
						    &error,
						    HAMMER2_LOOKUP_SHARED);
			if (chain)
				pfs->name_next = chain->bref.key;
			else
				pfs->name_next = (hammer2_key_t)-1;
		}
	} else {
		pfs->name_next = (hammer2_key_t)-1;
		error = ENOENT;
	}

	/*
	 * Cleanup
	 */
	if (chain) {
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	}
	if (parent) {
		hammer2_chain_unlock(parent);
		hammer2_chain_drop(parent);
	}
	if (save_key == (hammer2_key_t)-1) {
		hammer2_inode_unlock(ip->pmp->iroot);
	} else {
		hammer2_inode_unlock(hmp->spmp->iroot);
	}

	return (error);
}

/*
 * Find a specific PFS by name
 */
static int
hammer2_ioctl_pfs_lookup(hammer2_inode_t *ip, void *data)
{
	const hammer2_inode_data_t *ripdata;
	hammer2_dev_t *hmp;
	hammer2_ioc_pfs_t *pfs;
	hammer2_chain_t *parent;
	hammer2_chain_t *chain;
	hammer2_key_t key_next;
	hammer2_key_t lhc;
	int error;
	size_t len;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);

	pfs = data;
	error = 0;

	hammer2_inode_lock(hmp->spmp->iroot, HAMMER2_RESOLVE_SHARED);
	parent = hammer2_inode_chain(hmp->spmp->iroot, 0,
				     HAMMER2_RESOLVE_ALWAYS |
				     HAMMER2_RESOLVE_SHARED);

	pfs->name[sizeof(pfs->name) - 1] = 0;
	len = strlen(pfs->name);
	lhc = hammer2_dirhash(pfs->name, len);

	chain = hammer2_chain_lookup(&parent, &key_next,
					 lhc, lhc + HAMMER2_DIRHASH_LOMASK,
					 &error, HAMMER2_LOOKUP_SHARED);
	while (chain) {
		if (hammer2_chain_dirent_test(chain, pfs->name, len))
			break;
		chain = hammer2_chain_next(&parent, chain, &key_next,
					   key_next,
					   lhc + HAMMER2_DIRHASH_LOMASK,
					   &error, HAMMER2_LOOKUP_SHARED);
	}
	error = hammer2_error_to_errno(error);

	/*
	 * Load the data being returned by the ioctl.
	 */
	if (chain && chain->error == 0) {
		KKASSERT(chain->bref.type == HAMMER2_BREF_TYPE_INODE);
		ripdata = &chain->data->ipdata;
		pfs->name_key = ripdata->meta.name_key;
		pfs->pfs_type = ripdata->meta.pfs_type;
		pfs->pfs_subtype = ripdata->meta.pfs_subtype;
		pfs->pfs_clid = ripdata->meta.pfs_clid;
		pfs->pfs_fsid = ripdata->meta.pfs_fsid;
		ripdata = NULL;

		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	} else if (error == 0) {
		error = ENOENT;
	}
	if (parent) {
		hammer2_chain_unlock(parent);
		hammer2_chain_drop(parent);
	}
	hammer2_inode_unlock(hmp->spmp->iroot);

	return (error);
}

/*
 * Create a new PFS under the super-root
 */
static int
hammer2_ioctl_pfs_create(hammer2_inode_t *ip, void *data)
{
	hammer2_inode_data_t *nipdata;
	hammer2_chain_t *nchain;
	hammer2_dev_t *hmp;
	hammer2_dev_t *force_local;
	hammer2_ioc_pfs_t *pfs;
	hammer2_inode_t *nip;
	hammer2_tid_t mtid;
	int error;

	hmp = ip->pmp->pfs_hmps[0];	/* XXX */
	if (hmp == NULL)
		return (EINVAL);

	pfs = data;
	nip = NULL;

	if (pfs->name[0] == 0)
		return(EINVAL);
	pfs->name[sizeof(pfs->name) - 1] = 0;	/* ensure 0-termination */

	if (hammer2_ioctl_pfs_lookup(ip, pfs) == 0)
		return(EEXIST);

	hammer2_trans_init(hmp->spmp, HAMMER2_TRANS_ISFLUSH);
	mtid = hammer2_trans_sub(hmp->spmp);
	nip = hammer2_inode_create_pfs(hmp->spmp, pfs->name, strlen(pfs->name),
				       &error);
	if (error == 0) {
		atomic_set_int(&nip->flags, HAMMER2_INODE_NOSIDEQ);
		hammer2_inode_modify(nip);
		nchain = hammer2_inode_chain(nip, 0, HAMMER2_RESOLVE_ALWAYS);
		error = hammer2_chain_modify(nchain, mtid, 0, 0);
		KKASSERT(error == 0);
		nipdata = &nchain->data->ipdata;

		nip->meta.pfs_type = pfs->pfs_type;
		nip->meta.pfs_subtype = pfs->pfs_subtype;
		nip->meta.pfs_clid = pfs->pfs_clid;
		nip->meta.pfs_fsid = pfs->pfs_fsid;
		nip->meta.op_flags |= HAMMER2_OPFLAG_PFSROOT;

		/*
		 * Set default compression and check algorithm.  This
		 * can be changed later.
		 *
		 * Do not allow compression on PFS's with the special name
		 * "boot", the boot loader can't decompress (yet).
		 */
		nip->meta.comp_algo =
			HAMMER2_ENC_ALGO(HAMMER2_COMP_DEFAULT);
		nip->meta.check_algo =
			HAMMER2_ENC_ALGO(HAMMER2_CHECK_DEFAULT);

		if (strcasecmp(pfs->name, "boot") == 0) {
			nip->meta.comp_algo =
				HAMMER2_ENC_ALGO(HAMMER2_COMP_AUTOZERO);
		}

		/*
		 * Super-root isn't mounted, fsync it
		 */
		hammer2_chain_unlock(nchain);
		hammer2_inode_ref(nip);
		hammer2_inode_unlock(nip);
		hammer2_inode_chain_sync(nip);
		hammer2_inode_chain_flush(nip, HAMMER2_XOP_INODE_STOP |
					       HAMMER2_XOP_FSSYNC);
		hammer2_inode_drop(nip);
		/* nip is dead */

		/*
		 * We still have a ref on the chain, relock and associate
		 * with an appropriate PFS.
		 */
		force_local = (hmp->hflags & HMNT2_LOCAL) ? hmp : NULL;

		hammer2_chain_lock(nchain, HAMMER2_RESOLVE_ALWAYS);
		nipdata = &nchain->data->ipdata;
		kprintf("ADD LOCAL PFS (IOCTL): %s\n", nipdata->filename);
		hammer2_pfsalloc(nchain, nipdata, force_local);

		hammer2_chain_unlock(nchain);
		hammer2_chain_drop(nchain);
	}
	hammer2_trans_done(hmp->spmp, HAMMER2_TRANS_ISFLUSH |
				      HAMMER2_TRANS_SIDEQ);

	return (error);
}

/*
 * Destroy an existing PFS under the super-root
 */
static int
hammer2_ioctl_pfs_delete(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_pfs_t *pfs = data;
	hammer2_dev_t	*hmp;
	hammer2_pfs_t	*spmp;
	hammer2_pfs_t	*pmp;
	hammer2_xop_unlink_t *xop;
	hammer2_inode_t *dip;
	int error;
	int i;

	/*
	 * The PFS should be probed, so we should be able to
	 * locate it.  We only delete the PFS from the
	 * specific H2 block device (hmp), not all of
	 * them.  We must remove the PFS from the cluster
	 * before we can destroy it.
	 */
	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);

	pfs->name[sizeof(pfs->name) - 1] = 0;	/* ensure termination */

	lockmgr(&hammer2_mntlk, LK_EXCLUSIVE);

	TAILQ_FOREACH(pmp, &hammer2_pfslist, mntentry) {
		for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
			if (pmp->pfs_hmps[i] != hmp)
				continue;
			if (pmp->pfs_names[i] &&
			    strcmp(pmp->pfs_names[i], pfs->name) == 0) {
				break;
			}
		}
		if (i != HAMMER2_MAXCLUSTER)
			break;
	}

	if (pmp == NULL) {
		lockmgr(&hammer2_mntlk, LK_RELEASE);
		return ENOENT;
	}
	if (pmp->mp) {
		lockmgr(&hammer2_mntlk, LK_RELEASE);
		return EBUSY;
	}

	/*
	 * Ok, we found the pmp and we have the index.  Permanently remove
	 * the PFS from the cluster
	 */
	kprintf("FOUND PFS %s CLINDEX %d\n", pfs->name, i);
	hammer2_pfsdealloc(pmp, i, 1);

	lockmgr(&hammer2_mntlk, LK_RELEASE);

	/*
	 * Now destroy the PFS under its device using the per-device
	 * super-root.
	 */
	spmp = hmp->spmp;
	dip = spmp->iroot;
	hammer2_trans_init(spmp, 0);
	hammer2_inode_lock(dip, 0);

	xop = hammer2_xop_alloc(dip, HAMMER2_XOP_MODIFYING);
	hammer2_xop_setname(&xop->head, pfs->name, strlen(pfs->name));
	xop->isdir = 2;
	xop->dopermanent = H2DOPERM_PERMANENT | H2DOPERM_FORCE;
	hammer2_xop_start(&xop->head, &hammer2_unlink_desc);

	error = hammer2_xop_collect(&xop->head, 0);

	hammer2_inode_unlock(dip);

#if 0
	if (error == 0) {
	        ip = hammer2_inode_get(dip->pmp, &xop->head, -1, -1);
	        hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
	        if (ip) {
	                hammer2_inode_unlink_finisher(ip, NULL);
	                hammer2_inode_unlock(ip);
	        }
	} else {
	        hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
	}
#endif
	hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);

	hammer2_trans_done(spmp, HAMMER2_TRANS_SIDEQ);

	return (hammer2_error_to_errno(error));
}

static int
hammer2_ioctl_pfs_snapshot(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_pfs_t *pfs = data;
	hammer2_dev_t	*hmp;
	hammer2_pfs_t	*pmp;
	hammer2_chain_t	*chain;
	hammer2_inode_t *nip;
	hammer2_tid_t	mtid;
	size_t name_len;
	int error;
#if 0
	uuid_t opfs_clid;
#endif

	if (pfs->name[0] == 0)
		return(EINVAL);
	if (pfs->name[sizeof(pfs->name)-1] != 0)
		return(EINVAL);

	pmp = ip->pmp;
	ip = pmp->iroot;

	hmp = pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);

	lockmgr(&hmp->bulklk, LK_EXCLUSIVE);

	/*
	 * NOSYNC is for debugging.  We skip the filesystem sync and use
	 * a normal transaction (which is less likely to stall).  used for
	 * testing filesystem consistency.
	 *
	 * In normal mode we sync the filesystem and use a flush transaction.
	 */
	if (pfs->pfs_flags & HAMMER2_PFSFLAGS_NOSYNC) {
		hammer2_trans_init(pmp, 0);
	} else {
		hammer2_vfs_sync(pmp->mp, MNT_WAIT);
		hammer2_trans_init(pmp, HAMMER2_TRANS_ISFLUSH);
	}
	mtid = hammer2_trans_sub(pmp);
	hammer2_inode_lock(ip, 0);
	hammer2_inode_modify(ip);
	ip->meta.pfs_lsnap_tid = mtid;

	/* XXX cluster it! */
	chain = hammer2_inode_chain(ip, 0, HAMMER2_RESOLVE_ALWAYS);

	name_len = strlen(pfs->name);
	hmp = chain->hmp;

	/*
	 * Create the snapshot directory under the super-root
	 *
	 * Set PFS type, generate a unique filesystem id, and generate
	 * a cluster id.  Use the same clid when snapshotting a PFS root,
	 * which theoretically allows the snapshot to be used as part of
	 * the same cluster (perhaps as a cache).
	 *
	 * Note that pfs_lsnap_tid must be set in the snapshot as well,
	 * ensuring that any nocrc/nocomp file data modifications force
	 * a copy-on-write.
	 *
	 * Copy the (flushed) blockref array.  Theoretically we could use
	 * chain_duplicate() but it becomes difficult to disentangle
	 * the shared core so for now just brute-force it.
	 */
	hammer2_chain_unlock(chain);
	nip = hammer2_inode_create_pfs(hmp->spmp, pfs->name, name_len, &error);
	hammer2_chain_lock(chain, HAMMER2_RESOLVE_ALWAYS);

	if (nip) {
		hammer2_dev_t *force_local;
		hammer2_chain_t *nchain;
		hammer2_inode_data_t *wipdata;
		hammer2_tid_t starting_inum;

		atomic_set_int(&nip->flags, HAMMER2_INODE_NOSIDEQ);
		hammer2_inode_modify(nip);
		nchain = hammer2_inode_chain(nip, 0, HAMMER2_RESOLVE_ALWAYS);
		error = hammer2_chain_modify(nchain, mtid, 0, 0);
		KKASSERT(error == 0);
		wipdata = &nchain->data->ipdata;

		starting_inum = ip->pmp->inode_tid + 1;
		nip->meta.pfs_inum = starting_inum;
		nip->meta.pfs_type = HAMMER2_PFSTYPE_MASTER;
		nip->meta.pfs_subtype = HAMMER2_PFSSUBTYPE_SNAPSHOT;
		nip->meta.op_flags |= HAMMER2_OPFLAG_PFSROOT;
		nip->meta.pfs_lsnap_tid = mtid;
		nchain->bref.embed.stats = chain->bref.embed.stats;

		kern_uuidgen(&nip->meta.pfs_fsid, 1);

#if 0
		/*
		 * Give the snapshot its own private cluster id.  As a
		 * snapshot no further synchronization with the original
		 * cluster will be done.
		 */
		if (chain->flags & HAMMER2_CHAIN_PFSBOUNDARY)
			nip->meta.pfs_clid = opfs_clid;
		else
			kern_uuidgen(&nip->meta.pfs_clid, 1);
#endif
		kern_uuidgen(&nip->meta.pfs_clid, 1);
		nchain->bref.flags |= HAMMER2_BREF_FLAG_PFSROOT;

		/* XXX hack blockset copy */
		/* XXX doesn't work with real cluster */
		wipdata->meta = nip->meta;
		hammer2_spin_ex(&pmp->blockset_spin);
		wipdata->u.blockset = pmp->pfs_iroot_blocksets[0];
		hammer2_spin_unex(&pmp->blockset_spin);

		KKASSERT(wipdata == &nchain->data->ipdata);

		hammer2_chain_unlock(nchain);
		hammer2_inode_ref(nip);
		hammer2_inode_unlock(nip);
		hammer2_inode_chain_sync(nip);
		hammer2_inode_chain_flush(nip, HAMMER2_XOP_INODE_STOP |
					       HAMMER2_XOP_FSSYNC);
					       /* XXX | HAMMER2_XOP_VOLHDR */
		hammer2_inode_drop(nip);
		/* nip is dead */

		force_local = (hmp->hflags & HMNT2_LOCAL) ? hmp : NULL;

		hammer2_chain_lock(nchain, HAMMER2_RESOLVE_ALWAYS);
		wipdata = &nchain->data->ipdata;
		kprintf("SNAPSHOT LOCAL PFS (IOCTL): %s\n", wipdata->filename);
		hammer2_pfsalloc(nchain, wipdata, force_local);
		nchain->pmp->inode_tid = starting_inum;

		hammer2_chain_unlock(nchain);
		hammer2_chain_drop(nchain);
	}

	hammer2_chain_unlock(chain);
	hammer2_chain_drop(chain);

	hammer2_inode_unlock(ip);
	if (pfs->pfs_flags & HAMMER2_PFSFLAGS_NOSYNC) {
		hammer2_trans_done(pmp, 0);
	} else {
		hammer2_trans_done(pmp, HAMMER2_TRANS_ISFLUSH |
					HAMMER2_TRANS_SIDEQ);
	}

	lockmgr(&hmp->bulklk, LK_RELEASE);

	return (hammer2_error_to_errno(error));
}

/*
 * Retrieve the raw inode structure, non-inclusive of node-specific data.
 */
static int
hammer2_ioctl_inode_get(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_inode_t *ino = data;

	hammer2_inode_lock(ip, HAMMER2_RESOLVE_SHARED);
	ino->data_count = hammer2_inode_data_count(ip);
	ino->inode_count = hammer2_inode_inode_count(ip);

	bzero(&ino->ip_data, sizeof(ino->ip_data));
	ino->ip_data.meta = ip->meta;
	hammer2_inode_unlock(ip);

	return 0;
}

/*
 * Set various parameters in an inode which cannot be set through
 * normal filesystem VNOPS.
 */
static int
hammer2_ioctl_inode_set(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_inode_t *ino = data;

	hammer2_trans_init(ip->pmp, 0);
	hammer2_inode_lock(ip, 0);

	if ((ino->flags & HAMMER2IOC_INODE_FLAG_CHECK) &&
	    ip->meta.check_algo != ino->ip_data.meta.check_algo) {
		hammer2_inode_modify(ip);
		ip->meta.check_algo = ino->ip_data.meta.check_algo;
	}
	if ((ino->flags & HAMMER2IOC_INODE_FLAG_COMP) &&
	    ip->meta.comp_algo != ino->ip_data.meta.comp_algo) {
		hammer2_inode_modify(ip);
		ip->meta.comp_algo = ino->ip_data.meta.comp_algo;
	}

	/* Ignore these flags for now...*/
	if ((ino->flags & HAMMER2IOC_INODE_FLAG_IQUOTA) &&
	    ip->meta.inode_quota != ino->ip_data.meta.inode_quota) {
		hammer2_inode_modify(ip);
		ip->meta.inode_quota = ino->ip_data.meta.inode_quota;
	}
	if ((ino->flags & HAMMER2IOC_INODE_FLAG_DQUOTA) &&
	    ip->meta.data_quota != ino->ip_data.meta.data_quota) {
		hammer2_inode_modify(ip);
		ip->meta.data_quota = ino->ip_data.meta.data_quota;
	}
	if ((ino->flags & HAMMER2IOC_INODE_FLAG_COPIES) &&
	    ip->meta.ncopies != ino->ip_data.meta.ncopies) {
		hammer2_inode_modify(ip);
		ip->meta.ncopies = ino->ip_data.meta.ncopies;
	}
	hammer2_inode_unlock(ip);
	hammer2_trans_done(ip->pmp, HAMMER2_TRANS_SIDEQ);

	return (0);
}

static
int
hammer2_ioctl_debug_dump(hammer2_inode_t *ip, u_int flags)
{
	hammer2_chain_t *chain;
	int count = 100000;
	int i;

	for (i = 0; i < ip->cluster.nchains; ++i) {
		chain = ip->cluster.array[i].chain;
		if (chain == NULL)
			continue;
		kprintf("cluster #%d\n", i);
		hammer2_dump_chain(chain, 0, 0, &count, 'i', flags);
	}
	return 0;
}

/*
 * Turn on or off emergency mode on a filesystem.
 */
static
int
hammer2_ioctl_emerg_mode(hammer2_inode_t *ip, u_int mode)
{
	hammer2_pfs_t *pmp;
	hammer2_dev_t *hmp;
	int i;

	pmp = ip->pmp;
	/*
	 * v3 RAIDZ2-native arrays cannot honor emergency in-place
	 * overwrite without breaking the no-RMW invariant. Refuse.
	 */
	for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
		hmp = pmp->pfs_hmps[i];
		if (hmp == NULL)
			continue;
		if (hammer2_raid6_v3(hmp))
			return (EOPNOTSUPP);
	}
	if (mode) {
		kprintf("hammer2: WARNING: Emergency mode enabled\n");
		atomic_set_int(&pmp->flags, HAMMER2_PMPF_EMERG);
	} else {
		kprintf("hammer2: WARNING: Emergency mode disabled\n");
		atomic_clear_int(&pmp->flags, HAMMER2_PMPF_EMERG);
	}
	for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
		hmp = pmp->pfs_hmps[i];
		if (hmp == NULL)
			continue;
		if (mode)
			atomic_set_int(&hmp->hflags, HMNT2_EMERG);
		else
			atomic_clear_int(&hmp->hflags, HMNT2_EMERG);
	}
	return 0;
}

/*
 * Do a bulkfree scan on media related to the PFS.  This routine will
 * flush all PFSs associated with the media before doing the bulkfree
 * scan.
 *
 * This version can only run on non-clustered media.  A new ioctl or a
 * temporary mount of @LOCAL will be needed to run on clustered media.
 */
static
int
hammer2_ioctl_bulkfree_scan(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_bulkfree_t *bfi = data;
	hammer2_dev_t	*hmp;
	hammer2_pfs_t	*pmp;

	pmp = ip->pmp;
	ip = pmp->iroot;

	hmp = pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);
	if (bfi == NULL)
		return (EINVAL);
	return hammer2_bulkfree_run(hmp, bfi, 0);
}

/*
 * One bulkfree pass over hmp: sync every mount of the media, scan a
 * snapshot (or the live topology on ENOSPC) and reconcile the freemaps.
 * From the ioctl (auto == 0), or from hmp's bulkfree thread (auto != 0,
 * auto reclaim): that one does not wait for the lock, since a manual
 * pass holding it freezes the thread, and the thread does not freeze
 * itself.
 */
int
hammer2_bulkfree_run(hammer2_dev_t *hmp, hammer2_ioc_bulkfree_t *bfi,
		     int autorun)
{
	hammer2_pfs_t	*pmp;
	hammer2_chain_t *vchain;
	int error = 0;
	int didsnap;
	int v3;

	/*
	 * Bulkfree has to be serialized to guarantee at least one sync
	 * inbetween bulkfrees.
	 */
	if (autorun)
		error = lockmgr(&hmp->bflock, LK_EXCLUSIVE | LK_NOWAIT);
	else
		error = lockmgr(&hmp->bflock, LK_EXCLUSIVE | LK_PCATCH);
	if (error)
		return error;

	/*
	 * The bulkfree thread must not sleep for hammer2_mntlk: unmount
	 * holds it while it waits for the thread to stop.
	 */
	if (autorun) {
		if (lockmgr(&hammer2_mntlk, LK_EXCLUSIVE | LK_NOWAIT)) {
			lockmgr(&hmp->bflock, LK_RELEASE);
			return EBUSY;
		}
	} else {
		lockmgr(&hammer2_mntlk, LK_EXCLUSIVE);
	}

	/*
	 * v3: start recording stripe allocations before the sync, so a
	 * slot allocated after it, and so missing from the snapshot, is
	 * not taken as unreferenced.
	 */
	v3 = hammer2_raid6_v3(hmp) && hmp->stripe_bitmap != NULL;
	if (v3)
		hammer2_raid6_bf_begin(hmp);

	/*
	 * Sync all mounts related to the media
	 */
	TAILQ_FOREACH(pmp, &hammer2_pfslist, mntentry) {
		int etmp;
		int i;

		for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
			if (pmp->pfs_hmps[i] != hmp)
				continue;
			etmp = hammer2_vfs_sync_pmp(pmp, MNT_WAIT);
			if (etmp && (error == 0 || error == ENOSPC))
				error = etmp;
			break;
		}
	}
	lockmgr(&hammer2_mntlk, LK_RELEASE);

	if (error && error != ENOSPC)
		goto failed;

	/*
	 * If we have an ENOSPC error we have to bulkfree on the live
	 * topology.  Otherwise we can bulkfree on a snapshot.
	 */
	if (error) {
		kprintf("hammer2: WARNING! Bulkfree forced to use live "
			"topology due to ENOSPC\n");
		vchain = &hmp->vchain;
		hammer2_chain_ref(vchain);
		didsnap = 0;
	} else {
		vchain = hammer2_chain_bulksnap(hmp);
		didsnap = 1;
	}

	/*
	 * Normal bulkfree operations do not require a transaction because
	 * they operate on a snapshot, and so can run concurrently with
	 * any operation except another bulkfree.
	 *
	 * If we are running bulkfree on the live topology we have to be
	 * in a FLUSH transaction.
	 */
	if (didsnap == 0)
		hammer2_trans_init(hmp->spmp, HAMMER2_TRANS_ISFLUSH);

	if (autorun) {
		error = hammer2_bulkfree_pass(hmp, vchain, bfi);
	} else {
		hammer2_thr_freeze(&hmp->bfthr);
		error = hammer2_bulkfree_pass(hmp, vchain, bfi);
		hammer2_thr_unfreeze(&hmp->bfthr);
	}
	if (didsnap) {
		hammer2_chain_bulkdrop(vchain);
	} else {
		hammer2_chain_drop(vchain);
		hammer2_trans_done(hmp->spmp, HAMMER2_TRANS_ISFLUSH |
					HAMMER2_TRANS_SIDEQ);
	}
	error = hammer2_error_to_errno(error);

failed:
	if (v3)
		hammer2_raid6_bf_end(hmp);
	lockmgr(&hmp->bflock, LK_RELEASE);
	return error;
}

/*
 * Unconditionally delete meta-data in a hammer2 filesystem
 */
static
int
hammer2_ioctl_destroy(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_destroy_t *iocd = data;
	hammer2_pfs_t *pmp = ip->pmp;
	int error;

	if (pmp->ronly) {
		error = EROFS;
		return error;
	}

	switch(iocd->cmd) {
	case HAMMER2_DELETE_FILE:
		/*
		 * Destroy a bad directory entry by name.  Caller must
		 * pass the directory as fd.
		 */
		{
		hammer2_xop_unlink_t *xop;

		if (iocd->path[sizeof(iocd->path)-1]) {
			error = EINVAL;
			break;
		}
		if (ip->meta.type != HAMMER2_OBJTYPE_DIRECTORY) {
			error = EINVAL;
			break;
		}
		hammer2_pfs_memory_wait(pmp);
		hammer2_trans_init(pmp, 0);
		hammer2_inode_lock(ip, 0);

		xop = hammer2_xop_alloc(ip, HAMMER2_XOP_MODIFYING);
		hammer2_xop_setname(&xop->head, iocd->path, strlen(iocd->path));
		xop->isdir = -1;
		xop->dopermanent = H2DOPERM_PERMANENT |
				   H2DOPERM_FORCE |
				   H2DOPERM_IGNINO;
		hammer2_xop_start(&xop->head, &hammer2_unlink_desc);

		error = hammer2_xop_collect(&xop->head, 0);
		error = hammer2_error_to_errno(error);
		hammer2_inode_unlock(ip);
		hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
		hammer2_trans_done(pmp, HAMMER2_TRANS_SIDEQ);
		}
		break;
	case HAMMER2_DELETE_INUM:
		/*
		 * Destroy a bad inode by inode number.
		 */
		{
		hammer2_xop_lookup_t *xop;

		if (iocd->inum < 1) {
			error = EINVAL;
			break;
		}
		hammer2_pfs_memory_wait(pmp);
		hammer2_trans_init(pmp, 0);

		xop = hammer2_xop_alloc(pmp->iroot, HAMMER2_XOP_MODIFYING);
		xop->lhc = iocd->inum;
		hammer2_xop_start(&xop->head, &hammer2_delete_desc);
		error = hammer2_xop_collect(&xop->head, 0);
		error = hammer2_error_to_errno(error);
		hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
		hammer2_trans_done(pmp, HAMMER2_TRANS_SIDEQ);
		}
		break;
	default:
		error = EINVAL;
		break;
	}
	return error;
}

/*
 * Grow a filesystem into its partition size
 */
static int
hammer2_ioctl_growfs(hammer2_inode_t *ip, void *data, struct ucred *cred)
{
	hammer2_ioc_growfs_t *grow = data;
	hammer2_dev_t *hmp;
	hammer2_off_t size, delta;
	hammer2_tid_t mtid;
	struct partinfo part;
	struct vattr_lite va;
	struct buf *bp;
	int error;
	int i;

	hmp = ip->pmp->pfs_hmps[0];

	if (hmp->nvolumes > 1) {
		kprintf("hammer2: growfs currently unsupported "
			"with multiple volumes\n");
		return EOPNOTSUPP;
	}
	KKASSERT(hmp->total_size == hmp->voldata.volu_size);

	/*
	 * Extract from disklabel
	 */
	if (VOP_IOCTL(hmp->devvp, DIOCGPART, (void *)&part, 0, cred, NULL) == 0) {
		size = part.media_size;
		kprintf("hammer2: growfs partition-auto to %016jx\n",
			(intmax_t)size);
	} else if (VOP_GETATTR_LITE(hmp->devvp, &va) == 0) {
		size = va.va_size;
		kprintf("hammer2: growfs fstat-auto to %016jx\n",
			(intmax_t)size);
	} else {
		return EINVAL;
	}

	/*
	 * Expand to devvp size unless specified.
	 */
	grow->modified = 0;
	if (grow->size == 0) {
		grow->size = size;
	} else if (grow->size > size) {
		kprintf("hammer2: growfs size %016jx exceeds device size "
			"%016jx\n",
			(intmax_t)grow->size, (intmax_t)size);
		return EINVAL;
	}

	/*
	 * This is typically ~8MB alignment to avoid edge cases accessing
	 * reserved blocks at the base of each 2GB zone.
	 */
	grow->size &= ~HAMMER2_VOLUME_ALIGNMASK64;
	delta = grow->size - hmp->voldata.volu_size;

	/*
	 * Maximum allowed size is 2^63
	 */
	if (grow->size > 0x7FFFFFFFFFFFFFFFLU) {
		kprintf("hammer2: growfs failure, limit is 2^63 - 1 bytes\n");
		return EINVAL;
	}

	/*
	 * We can't shrink a filesystem
	 */
	if (grow->size < hmp->voldata.volu_size) {
		kprintf("hammer2: growfs failure, "
			"would shrink from %016jx to %016jx\n",
			(intmax_t)hmp->voldata.volu_size,
			(intmax_t)grow->size);
		return EINVAL;
	}

	if (delta == 0) {
		kprintf("hammer2: growfs - size did not change\n");
		return 0;
	}

	/*
	 * Clear any new volume header backups that we extend into.
	 * Skip volume headers that are already part of the filesystem.
	 */
	for (i = 0; i < HAMMER2_NUM_VOLHDRS; ++i) {
		if (i * HAMMER2_ZONE_BYTES64 < hmp->voldata.volu_size)
			continue;
		if (i * HAMMER2_ZONE_BYTES64 >= grow->size)
			break;
		kprintf("hammer2: growfs - clear volhdr %d ", i);
		error = bread(hmp->devvp, i * HAMMER2_ZONE_BYTES64,
			      HAMMER2_VOLUME_BYTES, &bp);
		if (error) {
			brelse(bp);
			kprintf("I/O error %d\n", error);
			return EINVAL;
		}
		bzero(bp->b_data, HAMMER2_VOLUME_BYTES);
		error = bwrite(bp);
		if (error) {
			kprintf("I/O error %d\n", error);
			return EINVAL;
		}
		kprintf("\n");
	}

	hammer2_trans_init(hmp->spmp, HAMMER2_TRANS_ISFLUSH);
	mtid = hammer2_trans_sub(hmp->spmp);

	kprintf("hammer2: growfs - expand by %016jx to %016jx mtid %016jx\n",
		(intmax_t)delta, (intmax_t)grow->size, (intmax_t)mtid);


	hammer2_voldata_lock(hmp);
	hammer2_voldata_modify(hmp);

	/*
	 * NOTE: Just adjusting total_size for a single-volume filesystem
	 *	 or for the last volume in a multi-volume filesystem, is
	 *	 fine.  But we can't grow any other partition in a multi-volume
	 *	 filesystem.  For now we just punt (at the top) on any
	 *	 multi-volume filesystem.
	 */
	hmp->voldata.volu_size = grow->size;
	hmp->voldata.total_size += delta;
	hmp->voldata.allocator_size += delta;
	hmp->voldata.allocator_free += delta;
	hmp->total_size += delta;
	hmp->volumes[0].size += delta;	/* note: indexes first (only) volume */

	hammer2_voldata_unlock(hmp);

	hammer2_trans_done(hmp->spmp, HAMMER2_TRANS_ISFLUSH |
				      HAMMER2_TRANS_SIDEQ);
	grow->modified = 1;

	/*
	 * Flush the mess right here and now.  We could just let the
	 * filesystem syncer do it, but this was a sensitive operation
	 * so don't take any chances.
	 */
	hammer2_vfs_sync(ip->pmp->mp, MNT_WAIT);

	return 0;
}

/*
 * Get a list of volumes.
 */
static int
hammer2_ioctl_volume_list(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_volume_list_t *vollist = data;
	hammer2_ioc_volume_t entry;
	hammer2_volume_t *vol;
	hammer2_dev_t *hmp;
	hammer2_pfs_t *pmp;
	int i, error = 0, cnt = 0;

	pmp = ip->pmp;
	hmp = pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);

	hammer2_voldata_lock(hmp);
	for (i = 0; i < hmp->nvolumes; ++i) {
		if (cnt >= vollist->nvolumes)
			break;
		vol = &hmp->volumes[i];
		bzero(&entry, sizeof(entry));
		/* copy hammer2_volume_t fields */
		entry.id = vol->id;
		bcopy(vol->dev->path, entry.path, sizeof(entry.path));
		entry.offset = vol->offset;
		entry.size = vol->size;
		error = copyout(&entry, &vollist->volumes[cnt], sizeof(entry));
		if (error)
			goto failed;
		cnt++;
	}
	vollist->nvolumes = cnt;
	vollist->version = hmp->voldata.version;
	bcopy(pmp->pfs_names[0], vollist->pfs_name, sizeof(vollist->pfs_name));
failed:
	hammer2_voldata_unlock(hmp);

	return error;
}

/*
 * Run a long RAID ioctl (replace, scrub) counted in hmp->raid_ioctls so
 * a forced unmount can stop it and wait for it before closing the
 * devices (see hammer2_vfs_unmount).
 */
static int
hammer2_ioctl_raid_long(hammer2_inode_t *ip, void *data,
			int (*func)(hammer2_inode_t *, void *))
{
	hammer2_dev_t *hmp;
	int error;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return EINVAL;
	atomic_add_int((volatile u_int *)&hmp->raid_ioctls, 1);
	if (hmp->raid_abort)
		error = EINTR;
	else
		error = func(ip, data);
	if (atomic_fetchadd_int((volatile u_int *)&hmp->raid_ioctls,
	    -1) == 1)
		wakeup(__DEVOLATILE(void *, &hmp->raid_ioctls));
	return error;
}

/*
 * Do two devices share media?  Slices of one disk (da0s1, da0s2) do
 * not when their ranges are disjoint; the whole disk overlaps every
 * slice.  When the ranges cannot be read, assume they overlap.
 */
static int
hammer2_raid6_dev_overlap(struct vnode *a, struct vnode *b)
{
	struct partinfo pa;
	struct partinfo pb;

	if (a->v_rdev->si_disk == NULL ||
	    a->v_rdev->si_disk != b->v_rdev->si_disk)
		return 0;
	if (VOP_IOCTL(a, DIOCGPART, (void *)&pa, 0,
		      curthread->td_ucred, NULL) != 0 ||
	    VOP_IOCTL(b, DIOCGPART, (void *)&pb, 0,
		      curthread->td_ucred, NULL) != 0)
		return 1;
	return (pa.media_offset < pb.media_offset + pb.media_size &&
		pb.media_offset < pa.media_offset + pa.media_size);
}

/*
 * Check a device offered to raid replace for failed slot `slot`.  The
 * device is already open (ours); rebuild_lk is held exclusive, so the
 * members cannot change.  Returns 0, or:
 *
 *	EBUSY	another member (same vnode, path or overlapping media), or
 *		mounted or open elsewhere: a resilver onto it would
 *		overwrite a live column
 *	ENOSPC	smaller than the member it replaces
 *
 * The device may be the failed slot's own (a replug: the disk was
 * closed when it went away, or a failed disk is replaced onto itself).
 */
static int
hammer2_raid6_replace_check(hammer2_dev_t *hmp, int slot,
			    struct vnode *new_devvp, const char *new_path)
{
	hammer2_devvp_t *dev;
	struct partinfo part;
	struct vattr_lite va;
	hammer2_off_t need;
	hammer2_off_t have;
	int allowed;
	int i;

	allowed = 1;			/* our own open */
	for (i = 0; i < hmp->nvolumes; i++) {
		dev = hmp->volumes[i].dev;
		if (dev == NULL)
			continue;
		if (i == slot) {
			/* failed but not yet closed: its open is ours too */
			if (dev->open && dev->devvp &&
			    dev->devvp->v_rdev == new_devvp->v_rdev)
				allowed++;
			continue;
		}
		if ((dev->path && strcmp(dev->path, new_path) == 0) ||
		    (dev->devvp && (dev->devvp == new_devvp ||
		     (dev->devvp->v_rdev &&
		      (dev->devvp->v_rdev == new_devvp->v_rdev ||
		       hammer2_raid6_dev_overlap(dev->devvp,
						 new_devvp)))))) {
			kprintf("hammer2: raid replace: %s is already "
				"member %d of the array\n", new_path, i);
			return EBUSY;
		}
	}
	/*
	 * Our own mount marks every member's device mounted, so the
	 * failed slot's own device (a replug, or a failed disk replaced
	 * onto itself) is mounted by us and fine.
	 */
	dev = hmp->volumes[slot].dev;
	if (vfs_mountedon(new_devvp) &&
	    !(dev && dev->devvp && dev->devvp->v_rdev &&
	      dev->devvp->v_rdev == new_devvp->v_rdev)) {
		kprintf("hammer2: raid replace: %s is mounted\n", new_path);
		return EBUSY;
	}
	if (vcount(new_devvp) > allowed) {
		kprintf("hammer2: raid replace: %s is open elsewhere "
			"(%d opens)\n", new_path, vcount(new_devvp));
		return EBUSY;
	}

	/* the size every member has: its own, else any live member's */
	need = hmp->volumes[slot].size;
	for (i = 0; i < hmp->nvolumes && (need == 0 ||
	    need == (hammer2_off_t)-1); i++) {
		if (hmp->volumes[i].dev && hmp->volumes[i].dev->open)
			need = hmp->volumes[i].size;
	}
	have = 0;
	if (VOP_IOCTL(new_devvp, DIOCGPART, (void *)&part, 0,
		      curthread->td_ucred, NULL) == 0) {
		have = part.media_size;
	} else if (VOP_GETATTR_LITE(new_devvp, &va) == 0) {
		have = va.va_size;
	}
	if (need != 0 && need != (hammer2_off_t)-1 && have < need) {
		kprintf("hammer2: raid replace: %s is %ju bytes, smaller "
			"than the %ju the member needs\n", new_path,
			(uintmax_t)have, (uintmax_t)need);
		return ENOSPC;
	}
	return 0;
}

/*
 * RAID 6 disk replacement (online resilver).
 *
 * Identifies the failed disk by matching old_dev against volume paths,
 * opens new_dev, resilvering all data to it, then atomically swaps it
 * into the volume array.
 */
static int
hammer2_ioctl_raid_replace(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_raid_replace_t *rr = data;
	hammer2_dev_t *hmp;
	hammer2_devvp_t *dev;
	struct vnode *new_devvp = NULL;
	struct vnode *old_devvp;
	struct nlookupdata nd;
	int failed_disk_idx = -1;
	int error;
	int i;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return EINVAL;
	if (hmp->raid_type != HAMMER2_RAID_TYPE_RAID6)
		return ENOTSUP;

	/* Ensure path is NUL-terminated */
	rr->old_dev[sizeof(rr->old_dev) - 1] = 0;
	rr->new_dev[sizeof(rr->new_dev) - 1] = 0;

	/* Find which disk index matches old_dev */
	for (i = 0; i < hmp->nvolumes; i++) {
		if (hmp->volumes[i].dev &&
		    hmp->volumes[i].dev->path &&
		    strcmp(hmp->volumes[i].dev->path, rr->old_dev) == 0) {
			failed_disk_idx = i;
			break;
		}
	}
	if (failed_disk_idx < 0) {
		kprintf("hammer2: raid replace: %s not found in array\n",
			rr->old_dev);
		return ENOENT;
	}

	/* Open the replacement device */
	error = nlookup_init(&nd, rr->new_dev, UIO_SYSSPACE, NLC_FOLLOW);
	if (error == 0)
		error = nlookup(&nd);
	if (error == 0)
		error = cache_vref(&nd.nl_nch, nd.nl_cred, &new_devvp);
	nlookup_done(&nd);
	if (error) {
		kprintf("hammer2: raid replace: cannot open %s: %d\n",
			rr->new_dev, error);
		return error;
	}
	if (!vn_isdisk(new_devvp, &error)) {
		vrele(new_devvp);
		return error;
	}

	/* Open the device for writing */
	vn_lock(new_devvp, LK_EXCLUSIVE | LK_RETRY);
	error = VOP_OPEN(new_devvp, FREAD | FWRITE, FSCRED, NULL);
	vn_unlock(new_devvp);
	if (error) {
		vrele(new_devvp);
		kprintf("hammer2: raid replace: cannot open %s: %d\n",
			rr->new_dev, error);
		return error;
	}

	/*
	 * Install the new device before the resilver so that writes made
	 * while it runs reach it (hammer2_raid6_disk_writable).  The disk
	 * stays failed for reads and allocation until the resilver is done.
	 * Taking rebuild_lk exclusive waits out writers that already
	 * decided to skip this disk.
	 */
again:
	lockmgr(&hmp->rebuild_lk, LK_EXCLUSIVE);
	/* parity writes of earlier seals may still be in flight (async_seal) */
	hammer2_pq_drain(hmp);
	if (!hmp->raid_failed[failed_disk_idx] || hmp->rebuild_active) {
		lockmgr(&hmp->rebuild_lk, LK_RELEASE);
		kprintf("hammer2: raid replace: disk %d %s\n", failed_disk_idx,
			hmp->rebuild_active ? "another rebuild is running" :
			"is not failed (fail-disk it first)");
		vn_lock(new_devvp, LK_EXCLUSIVE | LK_RETRY);
		VOP_CLOSE(new_devvp, FREAD | FWRITE, NULL);
		vn_unlock(new_devvp);
		vrele(new_devvp);
		return EBUSY;
	}
	error = hammer2_raid6_replace_check(hmp, failed_disk_idx, new_devvp,
					    rr->new_dev);
	if (error) {
		lockmgr(&hmp->rebuild_lk, LK_RELEASE);
		vn_lock(new_devvp, LK_EXCLUSIVE | LK_RETRY);
		VOP_CLOSE(new_devvp, FREAD | FWRITE, NULL);
		vn_unlock(new_devvp);
		vrele(new_devvp);
		return error;
	}
	dev = hmp->volumes[failed_disk_idx].dev;
	old_devvp = dev->devvp;
	/*
	 * Failed but never closed (auto-fail): release it now.  EAGAIN
	 * (I/O in the driver, or the device vnode locked by a thread that
	 * needs rebuild_lk): not with the lock held, and look again.
	 */
	if (hammer2_raid6_close_member_locked(hmp, failed_disk_idx,
					      NULL) == EAGAIN) {
		lockmgr(&hmp->rebuild_lk, LK_RELEASE);
		tsleep(hmp, 0, "h2close", hz / 10 + 1);
		goto again;
	}
	if (hmp->stripe_bitmap_size)
		hmp->rebuild_done = kmalloc(hmp->stripe_bitmap_size,
					    M_HAMMER2, M_WAITOK | M_ZERO);
	dev->devvp = new_devvp;
	dev->open = 1;
	hammer2_io_retarget_disk(hmp, failed_disk_idx, new_devvp);
	hmp->rebuild_disk = failed_disk_idx;
	hmp->rebuild_werror = 0;
	hmp->rebuild_active = 1;
	lockmgr(&hmp->rebuild_lk, LK_RELEASE);

	kprintf("hammer2: RAID6 resilver disk %d (%s) -> %s\n",
		failed_disk_idx, rr->old_dev, rr->new_dev);

	/* Run the resilver (this may take a long time) */
	error = hammer2_io_raid6_resilver(hmp, ip->pmp, failed_disk_idx, new_devvp);

	lockmgr(&hmp->rebuild_lk, LK_EXCLUSIVE);
	hammer2_pq_drain(hmp);
	hmp->rebuild_active = 0;
	/* writers hold rebuild_lk shared, so rebuild_werror is final */
	if (error == 0 && hmp->rebuild_werror)
		error = hmp->rebuild_werror;
	if (hmp->rebuild_done) {
		kfree(hmp->rebuild_done, M_HAMMER2);
		hmp->rebuild_done = NULL;
	}
	if (error) {
		kprintf("hammer2: resilver failed: %d\n", error);
		dev->devvp = old_devvp;
		dev->open = 0;
		hammer2_io_retarget_disk(hmp, failed_disk_idx, old_devvp);
		lockmgr(&hmp->rebuild_lk, LK_RELEASE);
		/*
		 * VOP_CLOSE on a devfs spec vnode expects the vnode locked
		 * exclusively (devfs_spec_close → vn_lock → upgrade panics
		 * otherwise).  Mirror the VOP_OPEN lock/unlock above.
		 */
		vn_lock(new_devvp, LK_EXCLUSIVE | LK_RETRY);
		VOP_CLOSE(new_devvp, FREAD | FWRITE, NULL);
		vn_unlock(new_devvp);
		vrele(new_devvp);
		return error;
	}

	/*
	 * The new disk is complete.  Bring it online; this is under
	 * rebuild_lk so no seal sees it half-way.
	 */
	hammer2_voldata_lock(hmp);

	if (dev->path)
		kfree(dev->path, M_HAMMER2);
	dev->path = kstrdup(rr->new_dev, M_HAMMER2);

	/* Clear failure state */
	if (hmp->raid_failed[failed_disk_idx]) {
		hmp->raid_failed[failed_disk_idx] = 0;
		atomic_add_int(&hmp->raid_nfailed, -1);
	}

	/*
	 * The new disk holds no space map copy; have the next two
	 * flushes write both copies whole.
	 */
	hammer2_raid6_sm_dirty_all(hmp);

	/* the resume record is done with */
	hmp->voldata.raid_config.rz_rb_id = 0;
	hmp->voldata.raid_config.rz_rb_cursor = 0;

	/* Update on-disk RAID config disk state (both runtime and persisted) */
	hmp->raid_config.disk_state[failed_disk_idx] =
		HAMMER2_RAID6_DISK_ONLINE;
	hmp->voldata.raid_config.disk_state[failed_disk_idx] =
		HAMMER2_RAID6_DISK_ONLINE;
	if (hmp->raid_nfailed == 0) {
		hmp->raid_config.flags &= ~HAMMER2_RAID6_FLAG_DEGRADED;
		hmp->voldata.raid_config.flags &= ~HAMMER2_RAID6_FLAG_DEGRADED;
	}
	hammer2_voldata_modify(hmp);

	hammer2_voldata_unlock(hmp);
	lockmgr(&hmp->rebuild_lk, LK_RELEASE);

	/* The mount's reference to the old vnode; ours moves to dev. */
	if (old_devvp)
		vrele(old_devvp);

	/* Flush the updated config to all disks */
	hammer2_vfs_sync(ip->pmp->mp, MNT_WAIT);

	if (hmp->raid_nfailed == 0) {
		kprintf("hammer2: RAID6 disk %d online; "
			"array fully healthy (%d disks)\n",
			failed_disk_idx, hmp->raid_config.ndisks);
	} else {
		kprintf("hammer2: RAID6 disk %d online; "
			"%d disk(s) still failed\n",
			failed_disk_idx, hmp->raid_nfailed);
	}
	rr->error = 0;
	rr->progress = 100;

	return 0;
}

/*
 * Mark a RAID6 disk as failed from userspace.
 *
 * After this call the kernel stops submitting I/O to that device.
 * The device can then be detached (e.g. vnconfig -u) without EBUSY.
 * Use HAMMER2IOC_RAID_REPLACE to resilver onto a replacement disk.
 */
static int
hammer2_ioctl_raid_fail_disk(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_raid_fail_disk_t *rfd = data;
	hammer2_dev_t *hmp;
	int error;
	int i;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return EINVAL;
	if (hmp->raid_type != HAMMER2_RAID_TYPE_RAID6)
		return ENOTSUP;

	rfd->dev[sizeof(rfd->dev) - 1] = 0;

	for (i = 0; i < hmp->nvolumes; i++) {
		if (hmp->volumes[i].dev == NULL ||
		    hmp->volumes[i].dev->path == NULL)
			continue;
		if (strcmp(hmp->volumes[i].dev->path, rfd->dev) != 0)
			continue;

		if (!hmp->raid_failed[i]) {
			/*
			 * Ensure all pending writes complete before
			 * marking the disk failed.
			 */
			hammer2_vfs_sync_pmp(ip->pmp, MNT_WAIT);
			error = hammer2_raid6_mark_failed(hmp, i, 0);
			if (error) {
				kprintf("hammer2: raid fail-disk: already %d "
					"disk(s) failed, cannot tolerate "
					"more\n", hmp->raid_nfailed);
				return error;
			}
			/* Release the open file reference on the failed disk */
			hammer2_raid6_close_member(hmp, i, NULL);
			kprintf("hammer2: RAID6 disk %d (%s) marked failed; "
				"operating in degraded mode\n",
				i, rfd->dev);
		} else {
			kprintf("hammer2: RAID6 disk %d (%s) already failed\n",
				i, rfd->dev);
		}
		rfd->disk_idx = i;
		return 0;
	}

	kprintf("hammer2: raid fail-disk: %s not found in array\n", rfd->dev);
	return ENOENT;
}

/*
 * Query resilver progress.
 *
 * Returns the current resilver state from hmp without blocking.
 * Safe to call while HAMMER2IOC_RAID_REPLACE is running in another thread.
 * The stripes_done counter is updated by the resilver loop every 256 stripes.
 */
static int
hammer2_ioctl_resilver_status(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_resilver_status_t *rs = data;
	hammer2_dev_t *hmp;
	uint64_t done, total;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return EINVAL;
	if (hmp->raid_type != HAMMER2_RAID_TYPE_RAID6)
		return ENOTSUP;

	/*
	 * Snapshot the volatile counters.  No lock needed: the resilver
	 * loop only writes these fields, we only read them.  A slightly
	 * stale value is acceptable for a progress display.
	 */
	rs->running   = hmp->resilver_running;
	rs->disk_idx  = hmp->resilver_disk_idx;
	done          = hmp->resilver_stripes_done;
	total         = hmp->resilver_stripes_total;
	rs->stripes_done  = done;
	rs->stripes_total = total;
	rs->error     = 0;

	if (total == 0 || !rs->running) {
		rs->progress = rs->running ? 0 : 100;
	} else {
		rs->progress = (int)((done * 100) / total);
		if (rs->progress > 99)
			rs->progress = 99; /* reserve 100 for completion */
	}

	/*
	 * G2: surface persisted per-disk fail-state so `hammer2 raid status`
	 * can prove the fail-disk ioctl survived umount/remount.  Walk the
	 * in-memory raid_failed[] (init_volumes already lifted disk_state[]
	 * out of voldata at mount time) so absent-disk degraded mounts are
	 * reflected too.
	 */
	rs->ndisks = hmp->raid_config.ndisks;
	bzero(rs->disk_state, sizeof(rs->disk_state));
	bzero(rs->cksum_errors, sizeof(rs->cksum_errors));
	bzero(rs->cksum_healed, sizeof(rs->cksum_healed));
	bzero(rs->cksum_unrepairable, sizeof(rs->cksum_unrepairable));
	{
		uint32_t i;
		uint32_t lim = rs->ndisks;
		if (lim > HAMMER2_MAX_VOLUMES)
			lim = HAMMER2_MAX_VOLUMES;
		for (i = 0; i < lim; i++) {
			rs->disk_state[i] = hmp->raid_failed[i] ?
			    HAMMER2_RAID6_DISK_FAILED :
			    HAMMER2_RAID6_DISK_ONLINE;
			rs->cksum_errors[i] = hmp->raid_cksum_errors[i];
			rs->cksum_healed[i] = hmp->raid_cksum_healed[i];
			rs->cksum_unrepairable[i] =
			    hmp->raid_cksum_unrepairable[i];
		}
	}
	rs->selfheal_writes_done = hmp->repair_writes_done;
	rs->selfheal_writes_dropped = hmp->repair_writes_dropped;

	return 0;
}

/*
 * Run a RAID6 scrub: walks every live DATA/DIRENT bref, verifies its
 * CHECK code against the on-disk data, and on mismatch attempts parity
 * repair; then (unless HAMMER2_SCRUB_NOPARITY) checks P and Q of every
 * allocated row.  Blocks until the scrub completes.  Concurrent
 * HAMMER2IOC_RAID_SCRUB_STATUS calls can poll progress.
 */
static int
hammer2_ioctl_raid_scrub(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_raid_scrub_t *rs = data;
	hammer2_dev_t *hmp;
	int error;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return EINVAL;
	if (!hammer2_raid6_v3(hmp))
		return ENOTSUP;

	/* hammer2_io_raid6_scrub() atomically serializes concurrent runs */
	error = hammer2_io_raid6_scrub(hmp, ip->pmp, rs->flags);

	rs->running		= 0;
	rs->error		= error;
	rs->brefs_done		= hmp->scrub_brefs_done;
	rs->brefs_bad		= hmp->scrub_brefs_bad;
	rs->brefs_repaired	= hmp->scrub_brefs_repaired;
	rs->brefs_unrepairable	= hmp->scrub_brefs_unrepairable;
	rs->rows_checked	= hmp->scrub_rows_checked;
	rs->parity_bad		= hmp->scrub_parity_bad;
	rs->parity_repaired	= hmp->scrub_parity_repaired;
	rs->parity_unlocatable	= hmp->scrub_parity_unlocatable;
	rs->rows_skipped	= hmp->scrub_rows_skipped;
	return error;
}

/*
 * Non-blocking scrub-progress poll.  Safe to call while a scrub is in
 * progress in another thread.
 */
static int
hammer2_ioctl_raid_scrub_status(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_raid_scrub_t *rs = data;
	hammer2_dev_t *hmp;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return EINVAL;
	if (hmp->raid_type != HAMMER2_RAID_TYPE_RAID6)
		return ENOTSUP;

	rs->running		= hmp->scrub_running;
	rs->error		= hmp->scrub_error;
	rs->brefs_done		= hmp->scrub_brefs_done;
	rs->brefs_bad		= hmp->scrub_brefs_bad;
	rs->brefs_repaired	= hmp->scrub_brefs_repaired;
	rs->brefs_unrepairable	= hmp->scrub_brefs_unrepairable;
	rs->rows_checked	= hmp->scrub_rows_checked;
	rs->parity_bad		= hmp->scrub_parity_bad;
	rs->parity_repaired	= hmp->scrub_parity_repaired;
	rs->parity_unlocatable	= hmp->scrub_parity_unlocatable;
	rs->rows_skipped	= hmp->scrub_rows_skipped;
	return 0;
}

/*
 * HAMMER2IOC_RAID_STATS: return the per-mount I/O counters (oct-review S6).
 * Read-only unless HAMMER2_RSTAT_ZERO is set, which needs the same
 * privilege as the other mutating ioctls.  Zeroing subtracts what was
 * read, so a concurrent increment is never lost.
 */
#define RSTAT_TAKE(ctr, zero)	({					\
	uint64_t _v = (ctr);						\
	if (zero)							\
		atomic_add_64(&(ctr), (uint64_t)0 - _v);		\
	_v; })

static int
hammer2_ioctl_raid_stats(hammer2_inode_t *ip, void *data, struct ucred *cred)
{
	hammer2_ioc_raid_stats_t *st = data;
	hammer2_dev_t *hmp;
	struct hammer2_raid_stat_disk *tmp;
	uint32_t n, i, c;
	int zero;
	int error = 0;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return EINVAL;
	if (hmp->raid_type != HAMMER2_RAID_TYPE_RAID6)
		return ENOTSUP;
	if (st->version != HAMMER2_RSTAT_VERSION ||
	    st->size != sizeof(*st) ||
	    st->disk_size != sizeof(struct hammer2_raid_stat_disk)) {
		/* tell the tool what this kernel speaks */
		st->version = HAMMER2_RSTAT_VERSION;
		st->size = sizeof(*st);
		st->disk_size = sizeof(struct hammer2_raid_stat_disk);
		return EINVAL;
	}
	zero = (st->flags & HAMMER2_RSTAT_ZERO) != 0;
	if (zero) {
		error = caps_priv_check(cred, SYSCAP_NOVFS_IOCTL);
		if (error)
			return error;
	}
	n = hmp->raid_config.ndisks;
	if (n > HAMMER2_MAX_VOLUMES)
		n = HAMMER2_MAX_VOLUMES;
	if (st->disks_max < n || st->disks == NULL)
		return ENOSPC;

	tmp = kmalloc(sizeof(*tmp) * n, M_HAMMER2, M_WAITOK | M_ZERO);
	for (i = 0; i < n; i++) {
		struct hammer2_raid_stat_disk *d = &hmp->rs_disk[i];

		for (c = 0; c < HAMMER2_RSC_NCLASS; c++) {
			tmp[i].rd_ops[c] = RSTAT_TAKE(d->rd_ops[c], zero);
			tmp[i].rd_bytes[c] = RSTAT_TAKE(d->rd_bytes[c], zero);
			tmp[i].wr_ops[c] = RSTAT_TAKE(d->wr_ops[c], zero);
			tmp[i].wr_bytes[c] = RSTAT_TAKE(d->wr_bytes[c], zero);
		}
	}
	error = copyout(tmp, st->disks, sizeof(*tmp) * n);
	kfree(tmp, M_HAMMER2);
	if (error)
		return error;

	st->ndisks = n;
	st->nclass = HAMMER2_RSC_NCLASS;
	st->new_preread = RSTAT_TAKE(hmp->rs_new_preread, zero);
	st->new_preread_meta = RSTAT_TAKE(hmp->rs_new_preread_meta, zero);
	st->degraded_read_1 = RSTAT_TAKE(hmp->rs_degraded_read[0], zero);
	st->degraded_read_2 = RSTAT_TAKE(hmp->rs_degraded_read[1], zero);
	st->selfheal_queued = RSTAT_TAKE(hmp->rs_selfheal_queued, zero);
	st->selfheal_done = hmp->repair_writes_done;
	st->selfheal_dropped = hmp->repair_writes_dropped;
	st->seal_full = RSTAT_TAKE(hmp->rs_seal_full, zero);
	st->seal_flush = RSTAT_TAKE(hmp->rs_seal_flush, zero);
	st->seal_partial = RSTAT_TAKE(hmp->rs_seal_partial, zero);
	st->seal_reseal = 0;
	st->seal_idle_warn = 0;
	st->open_rows_cur = hmp->open_rows_count;
	st->open_rows_high = hmp->open_rows_high;
	st->resilver_slots_copied = RSTAT_TAKE(hmp->rs_resilver_copied, zero);
	st->resilver_slots_skipped = RSTAT_TAKE(hmp->rs_resilver_skipped, zero);
	if (zero)
		hmp->open_rows_high = hmp->open_rows_count;
	return 0;
}
