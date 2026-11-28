#!/bin/bash
# Deterministic reproduction of the interrupted-shrink window in the exFAT
# FUSE driver, under Linux FUSE. Usage: [NEWSIZE=bytes] [BREAK=location] shrink.sh BUILD_DIR
# Makes a file whose clusters are not contiguous, then truncates it while gdb
# holds the driver at the first exfat_flush_node() of that truncate, and kills
# the driver there with SIGKILL. Then exfatfsck -n reports what was left.
set -u
build=$1
img=/tmp/shrink.img
mnt=/tmp/shrink-mnt
mkdir -p $mnt
umount -l $mnt 2>/dev/null
for d in $(losetup -j $img 2>/dev/null | cut -d: -f1); do losetup -d $d; done
rm -f $img
dd if=/dev/zero of=$img bs=1M count=8 status=none
dev=$(losetup -f --show $img)
$build/mkfs/mkexfatfs -n SHRINK $dev > /dev/null
$build/fuse/mount.exfat-fuse $dev $mnt
# A gets one cluster, then B one cluster, then A grows: A is not contiguous,
# so its cluster chain lives in the FAT.
head -c 4096 /dev/urandom > $mnt/a
head -c 4096 /dev/urandom > $mnt/b
head -c 65536 /dev/urandom >> $mnt/a
sync
echo "before: a is $(stat -c %s $mnt/a) bytes"
pid=$(pgrep -f "mount.exfat-fuse $dev")
# Stop the driver at the first entry write of the truncate below and kill it.
gdb -q -batch -p $pid -ex "break ${BREAK:-exfat_flush_node}" -ex 'continue' -ex 'bt 3' -ex 'kill' \
    > /tmp/gdb.out 2>&1 &
gdbpid=$!
sleep 2
truncate -s ${NEWSIZE:-4096} $mnt/a 2>&1 | sed 's/^/truncate: /'
wait $gdbpid
grep -E '^#[0-9]' /tmp/gdb.out | sed 's/ (.*//; s/^/at the kill: /'
umount -l $mnt
sleep 0.5
echo "exfatfsck -n:"
$build/fsck/exfatfsck -n $dev 2>&1 | grep -E 'ERROR|No errors|FOUND' | sed 's/^/  /'
echo "exfatfsck -p:"
$build/fsck/exfatfsck -p $dev 2>&1 | grep -E 'ERROR|No errors|FOUND' | sed 's/^/  /'
$build/fuse/mount.exfat-fuse $dev $mnt
echo "after remount: a is $(stat -c %s $mnt/a) bytes; reading it: $(cat $mnt/a > /dev/null 2>&1 && echo ok || echo fails)"
umount $mnt
losetup -d $dev
