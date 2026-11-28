#!/bin/bash
# Every deterministic case, against one build of the exFAT driver.
# Usage: all.sh BUILD_DIR   (as root on Linux, with FUSE, losetup, gdb, pgrep)
# BUILD_DIR is a built checkout of https://github.com/relan/exfat.
here=$(cd "$(dirname "$0")" && pwd)
b=$1
cl=$(grep -n "rc = shrink_file(ef, node, c1, c1 - c2);" $b/libexfat/cluster.c | cut -d: -f1)
for ns in 4096 0; do
  echo "--- truncate to $ns, stopped at the first entry write of the truncate"
  NEWSIZE=$ns bash "$here/shrink.sh" $b 2>&1 | grep -E "exfatfsck|ERROR|No errors|after remount"
  if grep -q old_start_cluster $b/libexfat/cluster.c; then
    echo "--- truncate to $ns, stopped after the new size is written, before the chain is cut"
    NEWSIZE=$ns BREAK=cluster.c:$cl bash "$here/shrink.sh" $b 2>&1 | grep -E "exfatfsck|ERROR|No errors|after remount"
  fi
done
echo "--- new file, stopped at node.c:677 (between the bitmap and the entry)"
bash "$here/bitmap.sh" $b 677 2>&1 | grep -E "exfatfsck|ERROR|No errors" | head -4
echo "--- rename, stopped between erasing the old entry and writing the new one"
line=$(grep -n "rc = write_entries(ef, dir, entries, 2 + name_entries, new_offset);" $b/libexfat/node.c | cut -d: -f1)
RENAME_LINE=$line bash "$here/rename.sh" $b 2>&1 | grep -E "exfatfsck|ERROR|No errors|after remount|Totally"
echo "--- upstream CI test"
(cd $b && bash .github/workflows/scripts/test.sh > /tmp/ci.txt 2>&1; echo "exit $?")
