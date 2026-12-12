#!/bin/sh
# s3fill.sh <label> [N]: N1-style fill (N x 64 MB cp on a full-size array),
# timed every 8 files, with the S3 counters.
SCRIPTDIR=$(dirname "$0")
. "$SCRIPTDIR/common.sh"
PARITY_CHECK=0
LABEL="$1"; NF="${2:-72}"
c() { sysctl -n vfs.hammer2.$1 2>/dev/null || echo -; }
CHUNK=/var/tmp/n_chunk
[ -f $CHUNK ] || head -c 67108864 /dev/urandom > $CHUNK
setup_fresh full
t0=$(date +%s); i=0
while [ $i -lt $NF ]; do
    cp $CHUNK $MNTPT/f$i || break
    i=$((i + 1))
    [ $((i % 8)) = 0 ] && echo "$LABEL $i files +$(( $(date +%s) - t0 ))s open_high $(c rz_open_high) fold_wait $(c rz_fold_wait) acc_miss $(c rz_acc_miss) refold $(c rz_refold) seal_flush $(c rz_seal_flush) seal_full $(c rz_seal_full) dirty $(sysctl -n vfs.dirtybufspace)"
done
sync; sync
echo "$LABEL total $(( $(date +%s) - t0 ))s"
umount $MNTPT
