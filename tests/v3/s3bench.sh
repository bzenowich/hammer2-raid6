#!/bin/sh
# s3bench.sh <label> [MB]: sequential write A/B for S3 fold-in.  Fresh
# 2 GB array, MB (default 1024, a multiple of 256) of random data, sync; prints
# the elapsed time and the seal/fold counters it moved.
SCRIPTDIR=$(dirname "$0")
. "$SCRIPTDIR/common.sh"
PARITY_CHECK=0
LABEL="$1"; MB="${2:-1024}"
c() { sysctl -n vfs.hammer2.$1 2>/dev/null || echo 0; }
RAND=${RAND:-/var/tmp/s3rand}
[ -f $RAND ] || dd if=/dev/urandom of=$RAND bs=1m count=256 2>/dev/null
setup_fresh 2g
S0=$(c rz_seal_ns); N0=$(c rz_seal_cnt); F0=$(c rz_fold_ns); W0=$(c rz_pq_bp_wait)
t0=$(date +%s)
i=0
while [ $((i * 256)) -lt "$MB" ]; do
    cat $RAND
    i=$((i + 1))
done | dd of=$MNTPT/seq bs=1m 2>/dev/null
t1=$(date +%s)
sync
t2=$(date +%s)
N=$(( $(c rz_seal_cnt) - N0 ))
echo "$LABEL: ${MB} MB dd $((t1 - t0))s sync $((t2 - t1))s total $((t2 - t0))s;" \
     "seals $N, seal_ns/row $(( ($(c rz_seal_ns) - S0) / (N > 0 ? N : 1) )),"\
     "fold_ms $(( ($(c rz_fold_ns) - F0) / 1000000 )), pq_bp_wait +$(( $(c rz_pq_bp_wait) - W0 ))"
umount $MNTPT
