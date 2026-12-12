#!/bin/sh
# Group FO: S3 fold-in (oct-review.md section 5, S3).  An open row keeps
# only P and Q; putblk folds each data column into them from the buffer
# it writes, so no copy of a column is held until the seal.  Every group
# already checks the result (h2stripe_check before each setup_fresh and
# at the end); this group checks the S3 counters and the refold path.
#
#   FO1  Large and small files: every data column is folded at put
#        (rz_fold_cols grows by at least the 64 KB columns written), no
#        refold, the data reads back cold, parity is exact.
#   FO2  The P/Q accumulators come from the pool: without it every
#        sealed row would allocate two, with it a burst allocates only
#        what the rows open at once need (rz_acc_miss <= rows / 2).  The
#        pool is emptied at unmount, so the first rows after a mount miss.
#   FO3  vfs.hammer2.rz_refold_test=1: every seal recomputes P/Q from the
#        columns in the buffer cache instead of the folded copy (the
#        second-put fallback).  rz_refold grows, rz_refold_err does not,
#        the data reads back and parity is exact.

SCRIPTDIR=$(dirname "$0")
. "$SCRIPTDIR/common.sh"

kldstat -q -m hammer2 || kldload hammer2

echo "=== Group FO: S3 fold-in (NDISKS=$NDISKS) ==="

ctr() { sysctl -n vfs.hammer2.$1; }

# burst <dir> <seed>: 24 files of 256 KB (4 columns each) and 64 small
# files of 4 KB, then sync.
burst() {
    local dir="$1" seed="$2" i=0
    mkdir -p "$dir"
    while [ "$i" -lt 24 ]; do
        dd if=/dev/urandom of="$dir/big_$i" bs=65536 count=4 2>/dev/null
        i=$((i + 1))
    done
    i=0
    while [ "$i" -lt 64 ]; do
        jot -b "$seed.$i" 400 > "$dir/small_$i"
        i=$((i + 1))
    done
    sync; sync
}

hashes() {
    (cd "$1" && ls | sort | while read -r f; do
        echo "$f $(sha256 -q "$f")"
    done)
}

# ----------------------------------------------------------------
# FO1
# ----------------------------------------------------------------
setup_fresh 2g
check_v3

F0=$(ctr rz_fold_cols)
R0=$(ctr rz_refold)
A0=$(ctr rz_put_anomaly)
M0=$(ctr rz_acc_miss)
burst $MNTPT/b1 1
F1=$(ctr rz_fold_cols)
M1=$(ctr rz_acc_miss)
hashes $MNTPT/b1 > /var/tmp/fo_b1.txt

[ $((F1 - F0)) -ge 96 ] &&
    result PASS "FO1: rz_fold_cols +$((F1 - F0)) (>= 96 columns of 64 KB)" ||
    result FAIL "FO1: rz_fold_cols +$((F1 - F0)), expected >= 96"
[ "$(ctr rz_refold)" = "$R0" ] && [ "$(ctr rz_put_anomaly)" = "$A0" ] &&
    result PASS "FO1: no refold, no second put" ||
    result FAIL "FO1: rz_refold +$(($(ctr rz_refold) - R0)) rz_put_anomaly +$(($(ctr rz_put_anomaly) - A0))"
echo "  fold: $(ctr rz_fold_cols) cols, $(ctr rz_fold_ns) ns, $(ctr rz_fold_wait) waits; acc_miss $(ctr rz_acc_miss)"

remount
hashes $MNTPT/b1 > /var/tmp/fo_b1b.txt
cmp -s /var/tmp/fo_b1.txt /var/tmp/fo_b1b.txt &&
    result PASS "FO1: data reads back after remount" ||
    result FAIL "FO1: data differs after remount"

# ----------------------------------------------------------------
# FO2
# ----------------------------------------------------------------
M2=$(ctr rz_acc_miss)
S2=$(ctr rz_seal_cnt)
burst $MNTPT/b2 2
M3=$(ctr rz_acc_miss)
S3=$(ctr rz_seal_cnt)
echo "  acc_miss: first burst +$((M1 - M0)), second burst +$((M3 - M2)) for $((S3 - S2)) rows sealed (pool $(ctr rz_acc_pool))"
[ $((S3 - S2)) -ge 16 ] && [ $(((M3 - M2) * 2)) -le $((S3 - S2)) ] &&
    result PASS "FO2: accumulators reused (+$((M3 - M2)) allocated for $((S3 - S2)) rows)" ||
    result FAIL "FO2: rz_acc_miss +$((M3 - M2)) for $((S3 - S2)) rows sealed"
teardown FO2

# ----------------------------------------------------------------
# FO3
# ----------------------------------------------------------------
setup_fresh 2g
R0=$(ctr rz_refold)
E0=$(ctr rz_refold_err)
sysctl vfs.hammer2.rz_refold_test=1 > /dev/null
burst $MNTPT/b3 3
sysctl vfs.hammer2.rz_refold_test=0 > /dev/null
hashes $MNTPT/b3 > /var/tmp/fo_b3.txt
[ $(($(ctr rz_refold) - R0)) -gt 0 ] &&
    result PASS "FO3: rz_refold +$(($(ctr rz_refold) - R0))" ||
    result FAIL "FO3: rz_refold did not grow"
[ "$(ctr rz_refold_err)" = "$E0" ] &&
    result PASS "FO3: rz_refold_err unchanged" ||
    result FAIL "FO3: rz_refold_err +$(($(ctr rz_refold_err) - E0))"
remount
hashes $MNTPT/b3 > /var/tmp/fo_b3b.txt
cmp -s /var/tmp/fo_b3.txt /var/tmp/fo_b3b.txt &&
    result PASS "FO3: data reads back after remount" ||
    result FAIL "FO3: data differs after remount"
teardown FO3

summary
