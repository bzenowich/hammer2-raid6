# v3 capacity: full-disk stripe space

**Status**: implemented (2026-10-04).
**Replaces**: the zone-41 bitmap and refcount blocks in `stripe_bitmap.md`.

## Problem

The stripe bitmap covers slots in the first 2 GB zone of each disk only
(`hammer2_raid6_bitmap_init`: `usable = HAMMER2_ZONE_BYTES64 - SEG64`), so a
v3 array holds at most 2 GB x ndata of file data. The bitmap and the row
refcount are each one 64 KB block, rewritten whole on every flush. A 1 TB
disk has 16M slots: a 2 MB bitmap and a 16 MB refcount.

Related defects found while mapping the layout:

1. **Frees are not deferred.** `hammer2_chain_modify` frees the old slot
   before the tree that still references it is committed. Once the
   allocator cursor wraps, the slot can be reused and overwritten before
   the new volume header lands; a crash then loses committed data.
   Fixed with defect 7: bulkfree frees only what committed trees no
   longer reference.
2. **The persisted bitmap can run ahead of the tree.** It is written before
   the volume header, and the header does not say which bitmap generation
   it commits. A crash between the two leaves frees from an uncommitted
   TXG on disk.
3. **Overlapping areas on disk 0.** mkfs puts the boot area at 4-68 MB and
   the aux area at 68-324 MB, and its sroot/root inodes at 324 MB, which
   is a data-slot address. The bitmap (164 MB) and the metadata zone
   (168 MB) sit inside the aux area.
4. **Zone reserved segments.** Volume header backups and freemap blocks
   live in the first 4 MB of each 2 GB zone. They line up with per-disk
   offsets only when the volume size is a multiple of 2 GB.
5. **Resilver Phase A** copies the metadata zone but not the zone-0
   reserved segment (freemap blocks).
6. **Packing did not count.** An allocation packed into an open row left
   the row refcount at 1, so freeing any one chain of a packed row freed
   the row under its other live chains. Fixed with the space map: the
   pack path increments the count.
7. **Deletes never free data slots, and COW frees ignore snapshots.**
   The only free is in `hammer2_chain_modify` (COW of a DATA/DIRENT
   chain). Deleting a file frees nothing; upstream bulkfree covers only
   the freemap, which on v3 tracks metadata. A COW of a block that a
   snapshot shares frees a slot the snapshot still references. Neither
   showed while the cursor could not wrap. Fixed: only bulkfree frees
   data slots. See "Freeing" below.

## Layout (per disk, identical on every disk)

```
0            4 MB                     sm_end      md_off           md_end
| reserved   | space map: copy A, B  | aux (8MB) | metadata zone   | data slots ...
| zone 0     | (boot area)           |           | (sroot/root at  |
| volhdr+fm  |                       |           |  md_off)        |
```

- Each 2 GB zone `z` keeps its reserved segment `[z*2GB, z*2GB + 4MB)`.
  Data slots skip it.
- The volume size is truncated to a multiple of 2 GB by mkfs, so the
  logical zones of every volume line up with per-disk offsets.
- The boot area holds the space map (`boot_beg` = 4 MB). The aux area is
  the 8 MB minimum. mkfs's static allocations (sroot, root inodes) start
  at `md_off`, inside the metadata zone.
- `num_slots = (volume size - 4 MB) / stripe_unit`. A slot is a data slot
  unless it lies below the end of metadata extent 0, overlaps a zone
  reserved segment, or overlaps another metadata extent.
- The boot area is sized to hold both copies, rounded up to 8 MB. Metadata
  extent 0 is 5% of the disk (64 MB minimum), rounded down to 8 MB.
  `md_off` must stay under 1 GB, which limits a disk to about 30 TB at a
  64 KB stripe unit (also bounded by `HAMMER2_SM_MAX_PAGES`).

On the 4 GB test disks: space map 4-12 MB, aux 12-20 MB, metadata extent 0
20-220 MB, data from 220 MB (64 KB block 3520, `DATA_BLK` in
`tests/v3/common.sh`).

`raid_config` gains (carved from `reserved[]`):

| field | meaning |
|---|---|
| `rz_layout` | 2 for this layout. A v3 array with anything else is refused at mount (re-mkfs). |
| `rz_num_slots` | slot count |
| `rz_sm_pages` | data pages per copy |
| `rz_sm_off`, `rz_sm_copy` | space map offset and the size of one copy |
| `rz_sm_gen` | the space map generation this volume header commits |

## Space map

Only the row refcount (one byte per slot) is persisted; the bitmap bit is
`refcount != 0` and is derived at load.

One copy, in 64 KB pages (the size of every other device buffer):

```
page 0          header: magic, version, ndisks, stripe_unit, num_slots,
                generation, cursor, npages, copy, header CRC;
                then at byte 128 one icrc32 per data page
pages 1..npages refcount data, 65536 slots per page
```

The header CRC covers the header fields and the CRC table.

Copies A and B alternate: generation `N` is written to copy `N & 1`.

**Write (TXG flush, before the volume header):**

1. `N = rz_sm_gen + 1`, copy `c = N & 1`.
2. Every data page dirty for copy `c`: copy it to a buffer, CRC the buffer,
   write it to every live disk. Clear its dirty bit for `c`.
3. Write the header with generation `N` and the CRC table.
4. The existing `BUF_CMD_FLUSH` before each volume header write makes the
   copy durable; the header then carries `rz_sm_gen = N`.

A change to a page marks it dirty for both copies, so each copy catches up
with what changed since it was last written.

A page that fails to write on any disk stays dirty. If no live disk took
the whole copy, the flush skips the volume headers. The new generation
becomes current only once the headers are written; until then the next
flush rewrites the same copy.

**Load (mount):** read copy `rz_sm_gen & 1`. The CRC table comes from the
first live disk whose header is valid with generation `rz_sm_gen`; each
page is taken from the first disk whose copy matches its CRC. A copy newer
than the volume header is ignored. A page bad on every disk: rebuild with
the blockref walk and mark every page dirty. After a load, every page is
dirty for the other copy, since nothing says what it holds.

**Full writes:** after a walk rebuild, and after a disk is replaced or
re-added (its copies are stale), every page is marked dirty for both
copies, so the next two flushes write both copies whole.

**Consistency without locking:** the copy written for generation `N` may
include allocations made after flush `N` started. After a crash those
slots are leaked (refcount too high), never lost. Frees come only from
bulkfree (below), which never frees a slot a committed tree references.

## Freeing

Data slots are freed only by bulkfree, as HAMMER2 frees everything else.
Modifying or deleting a chain frees nothing: a snapshot may still
reference the old block, and the tree that drops it may not be committed
yet. (The COW free in `hammer2_chain_modify` was defect 7: once the
cursor wrapped, a snapshot read back EIO.)

`hammer2 bulkfree` runs the upstream pass over a snapshot of the
committed topology (`hammer2_chain_bulksnap`), which covers every PFS and
snapshot. The scan callback hands each v3 DATA/DIRENT blockref to
`hammer2_raid6_bf_mark`, which sets the slot in `stripe_bf_seen`; those
blockrefs no longer reach the freemap.

Flushes do not wait for frontend transactions, so a slot allocated just
before the pass may be in no committed tree yet. Freeing is therefore
two-stage, like the freemap's 11 -> 10 -> 00:

| slot | action |
|---|---|
| seen, or allocated during the pass (`stripe_bf_new`) | unstage |
| seen, free in the map, not new | take back (refcount 1) |
| unseen, refcount 0 | nothing |
| unseen, in use, not staged | stage |
| unseen, in use, staged | free (refcount 0, page dirty) |

So a slot is freed by the second of two passes that both find it
unreferenced. Each pass syncs first and holds `bflock`, so the two scans
see different commits. Recording `stripe_bf_new` starts before that
sync. The merge runs a page at a time under `stripe_bitmap_spin`.

The merge runs only after a clean scan of a committed snapshot. A scan
with any error (CRC errors included, since they hide a subtree) changes
nothing, and neither does the live-topology scan the ioctl falls back to
on ENOSPC: its frees could hit slots that the last committed tree still
uses.

The staged set is in memory; after a remount the first pass only
stages. Freed refcounts reach disk with the next flush's space map; a
crash before that leaks the slots until the next two passes.

The refcount is now in use / not in use: nothing decrements it, so the
packing count (defect 6) only matters for which value marks a slot used.

### Auto reclaim (2026-11-26)

Without it a volume under overwrites (a VM disk image, a database) fills
with dead rows and fails with ENOSPC however little it holds: on the Pi,
random 4k writes to an 8 GB image stopped at 59% `df` until two manual
passes ran. Waiting for ENOSPC is too late, since the live-topology scan
frees no rows (above).

Each hmp's bulkfree thread (`bfthr`, idle upstream) now checks every
10 s and runs two passes (`hammer2_bulkfree_run`, the body of the ioctl)
when the data rows or the metadata zone are under
`vfs.hammer2.autoreclaim_pct` free (default 25, 0 = off). The free-space
check that writes go through (`hammer2_vfs_enospace`) kicks the thread
when it sees the same, so a run need not wait for the tick. A run that
gains under 1% of a low zone means the volume really is that full: the
next run waits 5 minutes, or until another 1% of the volume has been
written, so an overwrite burst on a full volume still gets its garbage
back. Each run logs `auto reclaim: data A -> B free, metadata C -> D
free`; `vfs.hammer2.autoreclaim_runs` counts them and
`vfs.hammer2.autoreclaim_debug=1` traces every check.

Locking: the thread takes `bflock` and `hammer2_mntlk` with `LK_NOWAIT`
and skips the run if either is busy. Unmount holds `hammer2_mntlk` while
it stops the thread, and a manual bulkfree holds `bflock` while it
freezes the thread, so the thread must never sleep on either. It does
not freeze itself.

`hammer2_thr_wait_any()` only gave up on `ETIMEDOUT`, but `tsleep()`
times out with `EWOULDBLOCK`: the thread's timed wait never returned (the
upstream thread did nothing on its tick, so nobody noticed). Fixed.

The test suite sets `autoreclaim_pct=0` (`common.sh`): its tests run
bulkfree by hand and count what each pass stages and frees. N4 turns it
on and churns 3x the capacity of a 2 GB-per-disk array past a snapshot
with no manual bulkfree; every write must succeed and the snapshot read
back cold.

## Steps

1. Layout fields, mkfs layout, geometry (`num_slots`, `slot_is_data`),
   resilver range and Phase A reserved segments. (Done.)
2. Space map A/B with dirty pages, `rz_sm_gen`, load, full writes on
   replace and rebuild. (Done.)
3. Freeing: v3 bulkfree, COW free removed (see Freeing). (Done.)
4. Tests: group N (fill past the old limit, two-pass reuse with statfs,
   snapshot across allocator wrap), I3 measures reclaim,
   `crash_host.sh` with `CRASH_CHURN=1` (reuse across a crash).
