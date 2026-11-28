#!/usr/bin/env bash
# Optional third filesystem: the exFAT FUSE driver and its mkexfatfs tool.
# Compiled directly with the SDK compiler against the installed QFuse package.
set -euo pipefail
export QEMU_CPU=${QFUSE_BUILD_CPU:-Nehalem}
project_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
source "$project_root/scripts/target-config.sh"
source "$QNX_SDP_ROOT/qnxsdp-env.sh" >/dev/null
python3 "$project_root/scripts/fetch-exfat.py"
# Install a matching freshly built library/package before compiling the driver.
bash "$project_root/scripts/package-qnx.sh"
mkdir -p "$QFUSE_BUILD_PARENT"
port_root=$(mktemp -d "$QFUSE_BUILD_PARENT/exfat.XXXXXX")
python3 - "$project_root" "$port_root" <<'PY'
from pathlib import Path
import hashlib,json,sys,tarfile
root=Path(sys.argv[1]);destination=Path(sys.argv[2]);lock=json.loads((root/'exfat.lock.json').read_text())
archive=root/'.cache'/('exfat-'+lock['version']+'.tar.gz')
assert hashlib.sha256(archive.read_bytes()).hexdigest()==lock['sha256']
with tarfile.open(archive) as source:
 for item in source:
  relative=Path(*Path(item.name).parts[1:])
  if relative.is_absolute() or '..' in relative.parts:raise SystemExit('Unsafe upstream path')
  target=destination/relative
  if item.isdir():target.mkdir(parents=True,exist_ok=True)
  elif item.isfile():
   target.parent.mkdir(parents=True,exist_ok=True);target.write_bytes(source.extractfile(item).read());target.chmod(item.mode&0o777)
(destination/'libexfat/config.h').write_text('#define PACKAGE "exfat"\n#define VERSION "'+lock['version']+'"\n#define FUSE_USE_VERSION 30\n')
PY
cd "$port_root"
patch --batch -p1 < "$project_root/patches/exfat-qnx.patch"
# Found by tests/test_exfat_campaign.c: see patches/README.md. Set
# QFUSE_EXFAT_CRASH_ORDER=0 to build the driver without it, for comparison.
if [[ ${QFUSE_EXFAT_CRASH_ORDER:-1} != 0 ]]; then
    patch --batch -p1 < "$project_root/patches/exfat-crash-order.patch"
fi
export QFUSE_COMPILER_FAILURE_FILE="$port_root/compiler-failure"
export PKG_CONFIG_LIBDIR=$QFUSE_INSTALL_PREFIX/lib/pkgconfig
unset PKG_CONFIG_SYSROOT_DIR
compile() { python3 "$project_root/scripts/qnx-compiler.py" "$QNX_HOST/usr/bin/qcc" -V"$QFUSE_CC_VARIANT" "$@"; }
flags=(-std=gnu99 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -g -O1 -Ilibexfat)
# shellcheck disable=SC2046
compile "${flags[@]}" $(pkg-config --cflags fuse3) libexfat/*.c fuse/main.c $(pkg-config --libs fuse3) -o "$port_root/mount.exfat-fuse"
compile "${flags[@]}" libexfat/*.c mkfs/*.c -o "$port_root/mkexfatfs"
compile "${flags[@]}" libexfat/*.c fsck/main.c -o "$port_root/exfatfsck"
compile -std=c11 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror "$project_root/tests/test_exfat.c" -o "$port_root/test-exfat"
compile -std=c11 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror "$project_root/tests/test_exfat_crash.c" -o "$port_root/test-exfat-crash"
compile -std=c11 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror "$project_root/tests/test_exfat_campaign.c" -o "$port_root/test-exfat-campaign"
[[ ! -e $QFUSE_COMPILER_FAILURE_FILE ]]
ln -sfn "$port_root" "$QFUSE_BUILD_PARENT/exfat-latest"
printf 'Built exFAT driver: %s/mount.exfat-fuse\n' "$port_root"
