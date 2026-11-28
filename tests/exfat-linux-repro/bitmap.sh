#!/bin/bash
# Deterministic reproduction of the entry-then-bitmap window, under Linux FUSE.
# Usage: bitmap.sh BUILD_DIR LINE
# LINE is the line in libexfat/node.c, inside exfat_flush_node(), that runs
# between the two writes: the bitmap write on master (entry already written),
# the entry write with the fix (bitmap already written). gdb stops the driver
# there while a new file is closed and kills it with SIGKILL.
set -u
build=$1; line=$2
img=/tmp/bitmap.img; mnt=/tmp/bitmap-mnt
mkdir -p $mnt; umount -l $mnt 2>/dev/null
for d in $(losetup -j $img 2>/dev/null | cut -d: -f1); do losetup -d $d; done
rm -f $img; dd if=/dev/zero of=$img bs=1M count=8 status=none
dev=$(losetup -f --show $img)
$build/mkfs/mkexfatfs -n BITMAP $dev > /dev/null
$build/fuse/mount.exfat-fuse $dev $mnt > /dev/null 2>&1
pid=$(pgrep -f "mount.exfat-fuse $dev")
head -c 20000 /dev/urandom > /tmp/data
gdb -q -batch -p $pid -ex "break node.c:$line" -ex 'continue' -ex 'bt 2' -ex 'kill' > /tmp/gdb.out 2>&1 &
g=$!; sleep 2
cp /tmp/data $mnt/new.bin 2>/dev/null
wait $g
grep -E '^#[0-9]' /tmp/gdb.out | sed -E 's/ \(.*\) at / at /; s/0x[0-9a-f]+ in //; s/^/at the kill: /'
umount -l $mnt; sleep 0.5
echo "exfatfsck -n:"
$build/fsck/exfatfsck -n $dev 2>&1 | grep -E 'ERROR|No errors|FOUND' | sed 's/^/  /'
echo "exfatfsck -p:"
$build/fsck/exfatfsck -p $dev 2>&1 | grep -E 'ERROR|No errors|FOUND' | sed 's/^/  /'
losetup -d $dev; rm -f $img
