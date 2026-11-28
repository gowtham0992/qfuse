#!/bin/bash
# Deterministic reproduction of the interrupted-rename window in the exFAT FUSE
# driver, under Linux FUSE. Usage: rename.sh BUILD_DIR
# gdb holds the driver in rename_entry() after the old entry is erased and
# before the new one is written (libexfat/node.c:1063 on master a3ce789), and
# kills it there with SIGKILL. Then exfatfsck -n and a remount show what is left.
set -u
build=$1
img=/tmp/rename.img
mnt=/tmp/rename-mnt
mkdir -p $mnt
umount -l $mnt 2>/dev/null
for d in $(losetup -j $img 2>/dev/null | cut -d: -f1); do losetup -d $d; done
rm -f $img
dd if=/dev/zero of=$img bs=1M count=8 status=none
dev=$(losetup -f --show $img)
$build/mkfs/mkexfatfs -n RENAME $dev > /dev/null
$build/fuse/mount.exfat-fuse $dev $mnt
mkdir $mnt/dir
head -c 100000 /dev/urandom > $mnt/dir/report.txt
sync
echo "before: $(ls $mnt/dir)"
pid=$(pgrep -f "mount.exfat-fuse $dev")
gdb -q -batch -p $pid -ex "break node.c:${RENAME_LINE:-1063}" -ex 'continue' -ex 'bt 2' -ex 'kill' > /tmp/gdb.out 2>&1 &
gdbpid=$!
sleep 2
mv $mnt/dir/report.txt $mnt/dir/final.txt 2>&1 | sed 's/^/mv: /'
wait $gdbpid
grep -E '^#[0-9]' /tmp/gdb.out | sed 's/ (.*//; s/^/at the kill: /'
umount -l $mnt
sleep 0.5
echo "exfatfsck -n:"
$build/fsck/exfatfsck -n $dev 2>&1 | grep -E 'ERROR|No errors|FOUND|Totally' | sed 's/^/  /'
$build/fuse/mount.exfat-fuse $dev $mnt
echo "after remount, dir holds: [$(ls $mnt/dir)]"
umount $mnt
losetup -d $dev
