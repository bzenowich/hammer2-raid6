#!/bin/sh
# common.sh — shared helpers for v3 (RAIDZ2-native) integration tests.
# Authoritative test substrate is virtio-blk (/dev/vbd*); per
# newplan.md §8, vn-backed runs are no longer supported.
#
# The harness VM (launch-dfly.sh) places the SYSTEM disk at /dev/vbd0
# and the RAID test disks at /dev/vbd1..vbd${NDISKS}.  Test disks must
# never include vbd0 or the next setup_fresh will newfs the root
# filesystem and panic the box.  $DISK_BASE is the offset into vbd*
# (default 1 = skip system); override with DISK_BASE=0 only if your
# harness puts test disks at vbd0 (no current launch-dfly config does).
#
# NDISKS: number of disks to use (default 4, supports 4-6).
# DISK_PREFIX: device name prefix (default /dev/vbd).  On real hardware,
# e.g. the Pi's USB disks: DISK_PREFIX=/dev/da DISK_BASE=0.
# DISK_SUFFIX: appended after the disk number (default none), to test on
# slices of big disks: DISK_SUFFIX=s1 uses /dev/da0s1 ...

# DISK_LIST: explicit member devices, space-separated; overrides the
# three above and sets NDISKS.  For more members than disks, e.g. on the
# Pi with two slices on two of the four SSDs:
# DISK_LIST="/dev/da0s1 /dev/da1s1 /dev/da2s1 /dev/da3s1 /dev/da0s2 /dev/da2s2"
DISK_LIST="${DISK_LIST:-}"
[ -n "$DISK_LIST" ] && NDISKS=$(echo $DISK_LIST | wc -w | tr -d ' ')
NDISKS="${NDISKS:-4}"
DISK_BASE="${DISK_BASE:-1}"
DISK_PREFIX="${DISK_PREFIX:-/dev/vbd}"
DISK_SUFFIX="${DISK_SUFFIX:-}"
MNTPT=/mnt/v3test
PASS=0; FAIL=0; TOTAL=0; ERRORS=""

# Refuse to run while another multi-device (RAID6) hammer2 volume is
# mounted.  The fault-injection knobs (vfs.hammer2.inject_gone,
# inject_eio_disk_mask, inject_wio_disk_mask, ...) are global: they act
# on every mounted array, not just the one under test.  On the Pi a
# Group X run with the FlyNAS array mounted failed two of its live
# members (2026-12-12 and 2026-12-17).  H2TEST_ALLOW_MOUNTED=1 overrides.
other_raid6_mounts() {
    mount -t hammer2 2>/dev/null |
        awk -v m="$MNTPT" '$3 != m && $1 ~ /:/ { print $1 " on " $3 }'
}
if [ "${H2TEST_ALLOW_MOUNTED:-0}" != 1 ] && [ -n "$(other_raid6_mounts)" ]; then
    echo "REFUSING to run: other hammer2 RAID6 volumes are mounted:" >&2
    other_raid6_mounts | sed 's/^/    /' >&2
    echo "The vfs.hammer2.inject_* sysctls are global and would fail their" >&2
    echo "members.  Unmount them first (H2TEST_ALLOW_MOUNTED=1 overrides)." >&2
    exit 3
fi

# Return the device path for disk index $1 (logical 0..NDISKS-1)
disk_dev() {
    if [ -n "$DISK_LIST" ]; then
        echo "$DISK_LIST" | awk -v n="$1" '{ print $(n + 1) }'
    else
        echo "${DISK_PREFIX}$((DISK_BASE + $1))${DISK_SUFFIX}"
    fi
}

# Build device list and colon-separated DEVSPEC
DEVS=""
DEVSPEC=""
i=0
while [ "$i" -lt "$NDISKS" ]; do
    dev=$(disk_dev "$i")
    # Never newfs a disk something has mounted (the system disk, say).
    if mount | grep -v "@V3TEST " | grep -q "^${dev}[^0-9]"; then
        echo "common.sh: ${dev} is mounted; refusing to use it" >&2
        exit 1
    fi
    DEVS="${DEVS} ${dev}"
    if [ -z "$DEVSPEC" ]; then
        DEVSPEC="${dev}"
    else
        DEVSPEC="${DEVSPEC}:${dev}"
    fi
    i=$((i + 1))
done
PFSPATH="${DEVSPEC}@V3TEST"

# ASYNC_SEAL=0 runs the group with vfs.hammer2.async_seal off (oct-review
# P3 phase 2); the default is on, as in the kernel.  The test hook that
# holds parity back is always cleared.
sysctl -w vfs.hammer2.async_seal="${ASYNC_SEAL:-1}" > /dev/null 2>&1 || true
sysctl -w vfs.hammer2.inject_pq_defer_ms=0 > /dev/null 2>&1 || true
# Auto reclaim off: the tests run bulkfree themselves and count what one
# pass stages and the next frees (N2), or fill the array on purpose.  N4
# turns it on.
sysctl -w vfs.hammer2.autoreclaim_pct="${AUTORECLAIM_PCT:-0}" > /dev/null 2>&1 || true


# Build a DEVSPEC with disk index $1 excluded (for degraded mount)
degraded_spec() {
    local skip="$1"
    local spec=""
    local j=0
    while [ "$j" -lt "$NDISKS" ]; do
        if [ "$j" != "$skip" ]; then
            dev=$(disk_dev "$j")
            spec="${spec:+${spec}:}${dev}"
        fi
        j=$((j + 1))
    done
    echo "$spec"
}

# Per-disk layout (docs/capacity.md): reserved segment 0..4 MB, space
# map, aux, metadata extent 0, then stripe data.  Where each zone falls
# depends on the disk size (on the 4 GB vbd disks metadata is 20..220 MB
# and data starts at 220 MB; on a 240 GB disk data starts near 12 GB),
# so setup_fresh reads it from newfs_hammer2's output into these, in
# 64 KB blocks:
#   MD_BLK    start of metadata extent 0
#   DATA_BLK  start of the stripe data zone (end of the extent)
MD_BLK=
DATA_BLK=

# layout_from_newfs <file>: set MD_BLK and DATA_BLK from the
# "md-extent0: <size> (<bytes> bytes) @ <offset>" line of newfs output.
layout_from_newfs() {
    local bytes off
    set -- $(awk '$1 == "md-extent0:" { sub(/^\(/, "", $3); print $3, $6 }' "$1")
    bytes="$1"; off="$2"
    if [ -z "$bytes" ] || [ -z "$off" ]; then
        return 1
    fi
    MD_BLK=$((off / 65536))
    DATA_BLK=$(((off + bytes) / 65536))
}

# Prepare disk $1 as a fresh replacement for resilver.  Zero everything
# up to the stripe data zone (the reserved/header segment, the space
# map, metadata extent 0) and the first 292 MB of the data zone.
# Zeroing only the header segment left every old column in place, so a
# resilver that wrote nothing still read back correct data.
fresh_disk() {
    local idx="$1"
    dd if=/dev/zero of=$(disk_dev "$idx") bs=65536 \
        count=$((DATA_BLK + 4672)) 2>/dev/null || true
}

# Overwrite $3 x 64 KB of disk $1 starting at 64 KB block $2 with
# random data (unmounted-media corruption).
corrupt_disk() {
    dd if=/dev/urandom of=$(disk_dev "$1") bs=65536 count="$3" seek="$2" \
        conv=notrunc 2>/dev/null
}

# Corrupt the first 100 MB of the stripe data zone of disk $1.
corrupt_data_zone() {
    corrupt_disk "$1" $DATA_BLK 1600
}

# fail_disk <idx> <label>: mark disk failed and verify the ioctl took
# effect.  Records a FAIL and returns 1 otherwise, so a test never runs
# its "degraded" checks against a healthy array.
fail_disk() {
    local idx="$1"
    local label="$2"
    if ! hammer2 -s $MNTPT raid fail-disk "$(disk_dev "$idx")" \
            > /dev/null 2>&1; then
        result FAIL "$label: fail-disk $idx returned error"
        return 1
    fi
    if ! disk_state_is "$idx" FAILED; then
        result FAIL "$label: disk $idx not FAILED after fail-disk"
        return 1
    fi
    return 0
}

# disk_state_is <idx> <STATE>: per-disk state from `raid status`.
disk_state_is() {
    hammer2 -s $MNTPT raid status 2>/dev/null |
        grep -q "^disk\[$1\]:[[:space:]]*$2"
}

# disk_counter <idx> <field>: cksum_err / healed / unrepairable.
disk_counter() {
    hammer2 -s $MNTPT raid status 2>/dev/null |
        grep "^disk\[$1\]:" |
        awk -v f="$2" '{ for (i = 1; i < NF; i++) if ($i == f) { print $(i+1); exit } }'
}

# remount [spec]: unmount and mount again so later reads come from the
# media, not the buffer cache.  Reads made while the FS stays mounted
# after fail-disk or a corrupting dd are served from cache and prove
# nothing about reconstruction.  Default spec is the full array.
remount() {
    local spec="${1:-$PFSPATH}"
    sync
    umount $MNTPT || return 1
    mount -t hammer2 "$spec" $MNTPT
}

# scrub_clean <label>: run `raid scrub` and require zero bad and zero
# unrepairable brefs (the mdadm "check, mismatch_cnt == 0" analogue).
scrub_clean() {
    local label="$1"
    local out=/var/tmp/v3_scrub.txt
    hammer2 -s $MNTPT raid scrub > $out 2>&1
    local rc=$?
    local bad unrep done_
    bad=$(awk '$1 == "brefs_bad:" { print $2 }' $out)
    unrep=$(awk '$1 == "brefs_unrepairable:" { print $2 }' $out)
    done_=$(awk '$1 == "brefs_done:" { print $2 }' $out)
    if [ "$rc" = "0" ] && [ "${bad:-x}" = "0" ] && \
       [ "${unrep:-x}" = "0" ] && [ "${done_:-0}" -gt 0 ]; then
        result PASS "$label: scrub clean ($done_ brefs)"
    else
        result FAIL "$label: scrub rc=$rc done=$done_ bad=$bad unrep=$unrep"
        sed 's/^/      /' $out
    fi
}

# guarded <secs> <cmd...>: run cmd in the background and wait at most
# <secs>.  Returns cmd's status, or 124 if it is still running (a
# kernel hang leaves it in D state; it cannot be killed).  timeout(1)
# is unusable on DragonFly master (sigaction(32) failure).
guarded() {
    local secs="$1"
    shift
    "$@" &
    local pid=$! n=0
    while kill -0 $pid 2>/dev/null; do
        if [ "$n" -ge "$secs" ]; then
            echo "  HANG: '$*' still running after ${secs}s" >&2
            return 124
        fi
        sleep 1
        n=$((n + 1))
    done
    wait $pid
}

# Seconds since the previous result (or since the group started), shown
# after each result so slow tests are visible in every run's log.
_RESULT_T=$(date +%s)
result() {
    local now dt
    now=$(date +%s); dt=$((now - _RESULT_T)); _RESULT_T=$now
    TOTAL=$((TOTAL + 1))
    if [ "$1" = "PASS" ]; then
        echo "  PASS: $2 [+${dt}s]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL: $2 [+${dt}s]"
        FAIL=$((FAIL + 1))
        ERRORS="${ERRORS}  FAIL: $2
"
    fi
}

# kmsg: dmesg(8) that survives a busy kernel log.  dmesg sizes the
# buffer with one sysctl and reads it with a second; anything logged in
# between (the self-heal repair writes, say) makes the read fail with
# ENOMEM and print nothing, which turns every "dmesg | grep" into a
# silent miss.  Retry until a read succeeds.
kmsg() {
    local i=0
    while [ "$i" -lt 10 ]; do
        dmesg 2>/dev/null && return 0
        i=$((i + 1))
        sleep 1
    done
    echo "kmsg: dmesg failed 10 times" >&2
    return 1
}

# kmsg_clear: dmesg -c with the same retry.  A clear that loses the
# ENOMEM race leaves the previous test's CHECK FAIL lines in the buffer
# and the next teardown blames them on the wrong test.
kmsg_clear() {
    local i=0
    while [ "$i" -lt 10 ]; do
        dmesg -c > /dev/null 2>&1 && return 0
        i=$((i + 1))
        sleep 1
    done
    echo "kmsg_clear: dmesg -c failed 10 times" >&2
    return 1
}

check_no_checkfail() {
    local label="$1"
    local cfails
    cfails=$(kmsg | grep -c "CHECK FAIL" 2>/dev/null)
    cfails="${cfails:-0}"
    if [ "$cfails" != "0" ]; then
        result FAIL "$label: $cfails CHECK FAIL(s) in dmesg"
        return 1
    fi
    return 0
}

# ---------------------------------------------------------------------
# Parity check after every array (oct-review 0.2, 0.7 item 1).
#
# RAID6 reads stay correct whatever P/Q hold (checksums plus self-heal),
# so bad parity shows only at a second failure.  This is the analogue of
# md's "check, mismatch_cnt == 0": h2stripe_check reads the UNMOUNTED
# members, takes the allocated rows from the committed space map,
# recomputes P and Q of every row and compares; it also requires every
# ONLINE member's newest volume header sequence to match.  A disk the
# committed header does not call ONLINE is left out, and rows with one
# column missing are still verified (data column rebuilt from P, checked
# against Q).  A mismatch is a counted FAIL naming the row and disk.
#
# When it runs: at the end of the group (summary) and before each
# setup_fresh replaces the array of the previous test, so every array a
# group builds is checked once, in the state the test left it.  Unmount
# is the quiescent point: it flushes and drains the async seal, so every
# sealed row is on disk.
#
#   PARITY_CHECK=0  off     1  end of group only     2  (default) also
#                              before each setup_fresh
#   parity_skip "why"   for a test that leaves media deliberately
#                       corrupt: skip this array, annotated, never silent
#   parity_check label  explicit check (unmounts the array)
#
# The time spent is summed and printed by summary().
_PARITY_DIRTY=0
_PARITY_SKIP=
_PARITY_RUNS=0
_PARITY_ROWS=0
_PARITY_SECS=0
_PARITY_SKIPS=0

if [ -x /root/h2diag/h2stripe_check ]; then
    H2CHECK=/root/h2diag/h2stripe_check
elif command -v h2stripe_check > /dev/null 2>&1; then
    H2CHECK=h2stripe_check
else
    H2CHECK=$(find /usr/local/bin /usr/bin /root /var/tmp -name h2stripe_check 2>/dev/null | head -1)
fi

parity_skip() {
    _PARITY_SKIP="$1"
}

# parity_unmount_all: unmount every mount of this array (the test mount,
# snapshot mounts).  Returns 1 when something stays mounted.
parity_unmount_all() {
    local dev0 mp n=0
    dev0=$(disk_dev 0)
    while [ "$n" -lt 8 ]; do
        mp=$(mount | awk -v d="$dev0" 'index($1, d) == 1 && substr($1, length(d) + 1, 1) !~ /[0-9a-z]/ { print $3; exit }')
        [ -n "$mp" ] || return 0
        umount "$mp" 2>/dev/null || umount -f "$mp" 2>/dev/null || return 1
        n=$((n + 1))
    done
    return 1
}

parity_check() {
    local label="$1" out=/var/tmp/v3_parity.txt rc t0 rows el nerr
    [ "${PARITY_CHECK:-2}" != 0 ] || return 0
    [ "$_PARITY_DIRTY" = 1 ] || return 0
    if [ -n "$_PARITY_SKIP" ]; then
        echo "  NOTE: parity check skipped ($label): $_PARITY_SKIP"
        _PARITY_SKIPS=$((_PARITY_SKIPS + 1))
        _PARITY_DIRTY=0
        _PARITY_SKIP=
        return 0
    fi
    _PARITY_DIRTY=0
    if [ -z "$H2CHECK" ]; then
        result FAIL "$label: parity check: h2stripe_check not installed (deploy.sh builds it)"
        return 1
    fi
    if ! parity_unmount_all; then
        echo "  NOTE: parity check skipped ($label): array would not unmount"
        _PARITY_SKIPS=$((_PARITY_SKIPS + 1))
        return 0
    fi
    t0=$(date +%s)
    # shellcheck disable=SC2086
    $H2CHECK $DEVS > $out 2>&1
    rc=$?
    _PARITY_SECS=$((_PARITY_SECS + $(date +%s) - t0))
    _PARITY_RUNS=$((_PARITY_RUNS + 1))
    rows=$(awk -F: '/Allocated slots checked/ { print $2 + 0 }' $out)
    el=$(awk -F: '/^Elapsed/ { print $2 + 0 }' $out)
    _PARITY_ROWS=$((_PARITY_ROWS + ${rows:-0}))
    if [ "$rc" = 0 ]; then
        echo "  parity ok ($label): ${rows:-0} rows, ${el:-?}s"
        return 0
    fi
    nerr=$(grep -cE "PARITY_ERROR|HDR_ERROR|READ_ERROR" $out)
    if [ "${nerr:-0}" = 0 ]; then
        result FAIL "$label: parity check could not run (rc=$rc): $(grep -v '^$' $out | tail -1)"
    else
        result FAIL "$label: parity check: $nerr bad (first: $(grep -E 'PARITY_ERROR|HDR_ERROR|READ_ERROR' $out | head -1))"
    fi
    grep -E "PARITY_ERROR|HDR_ERROR|READ_ERROR|^open|^No |rror|space map" $out | head -20 | sed 's/^/      /'
    return 1
}

# setup_fresh [size]: new array.  With a size (2g, say) it is built from
# that much of each disk (newfs_hammer2 -s, one size per disk) instead of
# the whole device; "full" forces the whole device.  Without an argument
# $FRESH_SIZE is used if set (a whole-run shortcut: FRESH_SIZE=2g sh
# run_all.sh), else the whole device.  RAID6 rounds a disk down to a
# multiple of the 2 GB zone, so 2g is the smallest array; it also has
# only one volume-header zone (a full array has one per 2 GB, up to 4),
# so tests of header rotation and crash recovery (S, I) must not use it.  A test that
# needs the whole device (N1/N2 cross the old 2 GB-per-disk limit, P
# writes 5 GB) passes "full".
fresh_size_opt() {
    local sz="${1:-$FRESH_SIZE}" s="" d
    { [ -n "$sz" ] && [ "$sz" != full ]; } || return 0
    for d in $DEVS; do s="${s:+$s:}$sz"; done
    echo "-s $s"
}

setup_fresh() {
    [ "${PARITY_CHECK:-2}" -ge 2 ] && parity_check "array before setup_fresh"
    umount $MNTPT 2>/dev/null || true
    local newfs_ok=0
    local attempt=0
    local sizeopt d
    sizeopt=$(fresh_size_opt "$1")
    if [ -n "$sizeopt" ]; then
        # newfs writes a volume header in each 2 GB zone that fits in the
        # array and leaves the rest of the disk alone.  The headers of a
        # bigger array that lived here before sit at 2, 4 and 6 GB with a
        # higher txg_seq than the new one, and mount takes them instead
        # (the old tree fails its checks and the mount is refused, and
        # the refused mount leaves the disks open until a reboot).  Known
        # newfs/mount bug, worked around here; A5 tests for it.  Zero all
        # four zones.
        # shellcheck disable=SC2086
        for d in $DEVS; do
            for k in 0 1 2 3; do
                dd if=/dev/zero of=$d bs=65536 count=1 seek=$((k * 32768)) \
                    2>/dev/null || true
            done
        done
    fi
    while [ "$attempt" -lt 5 ]; do
        # shellcheck disable=SC2086
        if newfs_hammer2 -R 6 -L V3TEST $sizeopt $DEVS > /var/tmp/v3_newfs.txt 2>&1
        then
            newfs_ok=1
            break
        fi
        attempt=$((attempt + 1))
        sleep 1
    done
    if [ "$newfs_ok" = "0" ]; then
        echo "  FATAL: newfs_hammer2 failed after 5 attempts in setup_fresh"
        # shellcheck disable=SC2086
        newfs_hammer2 -R 6 -L V3TEST $sizeopt $DEVS 2>&1 | head -5
        exit 1
    fi
    if ! layout_from_newfs /var/tmp/v3_newfs.txt; then
        echo "  FATAL: no md-extent0 line in newfs_hammer2 output"
        exit 1
    fi
    mkdir -p $MNTPT
    if ! mount -t hammer2 $PFSPATH $MNTPT; then
        echo "  FATAL: mount failed in setup_fresh"
        exit 1
    fi
    kmsg_clear
    _PARITY_DIRTY=1
    _PARITY_SKIP=
}

teardown() {
    local label="$1"
    check_no_checkfail "$label"
    sync
    umount $MNTPT 2>/dev/null || umount -f $MNTPT 2>/dev/null || true
}

# data_slots — print "disk:data_off" for every DATA blockref on the array,
# sorted and unique.  Reads the media with `hammer2 -q show`, whose quiet
# lines are "data.N <data_off> <key>/<keybits> vol=<disk> ...": on a v3
# RAID6 array vol= is bref.copyid, the disk holding the block, and
# data_off is the per-disk offset with the size radix in its low 6 bits.
# Run after sync; an empty result means the walk found no data at all.
data_slots() {
    hammer2 -q show $DEVSPEC 2>/dev/null |
        awk '$1 ~ /^data\./ && $4 ~ /^vol=/ { sub(/^vol=/, "", $4); print $4 ":" $2 }' |
        sort -u
}

write_ref_data() {
    local prefix="${1:-ref}"
    dd if=/dev/urandom of=$MNTPT/${prefix}_a bs=65536 count=128 2>/dev/null
    dd if=/dev/urandom of=$MNTPT/${prefix}_b bs=65536 count=64 2>/dev/null
    sha256 $MNTPT/${prefix}_a > /var/tmp/v3_${prefix}.txt
    sha256 $MNTPT/${prefix}_b >> /var/tmp/v3_${prefix}.txt
    sync; sync
}

verify_ref() {
    local label="$1"
    local prefix="${2:-ref}"
    sha256 $MNTPT/${prefix}_a > /var/tmp/v3_check.txt 2>&1
    sha256 $MNTPT/${prefix}_b >> /var/tmp/v3_check.txt 2>&1
    if [ -s /var/tmp/v3_${prefix}.txt ] && \
       ! grep -q "No such\|rror" /var/tmp/v3_check.txt && \
       diff -q /var/tmp/v3_${prefix}.txt /var/tmp/v3_check.txt \
            > /dev/null 2>&1; then
        result PASS "$label"
    else
        result FAIL "$label"
    fi
}

# rz_stats: the v3 open-row counters (vfs.hammer2.rz_*), for the logs.
rz_stats() {
    echo "rz stats: $(sysctl vfs.hammer2 2>/dev/null | grep '\.rz_' | tr '\n' ' ')"
}

summary() {
    parity_check "end of group"
    if [ "$_PARITY_RUNS" != 0 ] || [ "$_PARITY_SKIPS" != 0 ]; then
        echo "parity check: $_PARITY_RUNS runs, $_PARITY_ROWS rows, ${_PARITY_SECS}s, $_PARITY_SKIPS skipped"
    fi
    rz_stats
    echo "========================================="
    echo "=== $PASS/$TOTAL PASS, $FAIL FAIL ==="
    echo "========================================="
    if [ -n "$ERRORS" ]; then
        printf "Failures:\n%s" "$ERRORS"
    fi
    [ $FAIL -eq 0 ]
}

# Version guard: check that the mounted filesystem is RAIDZ2-native (v3).
check_v3() {
    if hammer2 -s $MNTPT volume-list 2>/dev/null | grep -q "^version 3"; then
        return 0
    fi
    echo "SKIP: RAIDZ2-native (v3) format not detected; skipping test suite"
    exit 77
}
