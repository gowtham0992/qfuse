#!/usr/bin/env bash
# Build QFuse for one QNX 8.0 architecture with the SDK's own qcc, and install
# it. This is what a packaging recipe calls; it needs only a sourced SDP 8.0
# environment, python3, curl (once, for the hash-locked libfuse headers) and
# the SDK's binutils. Nothing runs on the target.
#
#   build-native.sh build   ARCH BUILD_DIR
#   build-native.sh install ARCH BUILD_DIR DESTDIR [PREFIX]
#
# ARCH is aarch64le or x86_64. With QFUSE_NATIVE=1 the build runs on QNX itself
# (the QNX self-hosted distribution) with \$CC (default cc) and \$AR (default ar)
# instead of the SDK's qcc, honours \$CFLAGS, \$CPPFLAGS and \$LDFLAGS (default
# -g -O1), and does not stop on warnings, so a newer compiler cannot break a
# distribution rebuild; this is what an APKBUILD uses. QFUSE_WERROR=1 or 0
# overrides that last choice either way. Files are installed under DESTDIR/PREFIX
# (PREFIX defaults to /usr/local): lib/libfuse3.a, bin/qfuse-mount,
# bin/qfuse-unmount, the FUSE and QFuse headers, pkg-config files and the
# licences. The pkg-config files name PREFIX, the path on the target; set
# PKG_CONFIG_SYSROOT_DIR to DESTDIR when compiling against them.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
usage() { sed -n '7,8p' "$0" >&2; exit 2; }
[[ $# -ge 3 ]] || usage
action=$1 arch=$2 build=$3
case $arch in
    aarch64le) tools=ntoaarch64 ;;
    x86_64) tools=ntox86_64 ;;
    *) echo "build-native.sh: ARCH must be aarch64le or x86_64" >&2; exit 2 ;;
esac
if [[ ${QFUSE_NATIVE:-0} == 1 ]]; then
    read -r -a compiler <<< "${CC:-cc}"
    archiver=${AR:-ar}
else
    command -v qcc > /dev/null || { echo "build-native.sh: source qnxsdp-env.sh first (or set QFUSE_NATIVE=1 on QNX)" >&2; exit 2; }
    compiler=(qcc -Vgcc_nto"$arch")
    archiver=$tools-ar
fi
build=$(mkdir -p "$build" && cd "$build" && pwd)
generated=$build/generated
upstream=$root/.cache/libfuse

case $action in
build)
    python3 "$root/scripts/fetch-upstream.py"
    python3 "$root/scripts/prepare-upstream.py" "$generated"
    read -r -a cflags <<< "${CFLAGS:--g -O1}"
    read -r -a cppflags <<< "${CPPFLAGS:-}"
    read -r -a ldflags <<< "${LDFLAGS:-}"
    werror=-Werror
    [[ ${QFUSE_WERROR:-$([[ ${QFUSE_NATIVE:-0} == 1 ]] && echo 0 || echo 1)} == 1 ]] || werror=
    cc=("${compiler[@]}" -std=c11 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 "${cppflags[@]}" "${cflags[@]}" -Wall -Wextra)
    includes=(-I"$root/include" -I"$upstream/include" -I"$generated")
    "${cc[@]}" $werror "${includes[@]}" -c "$root/src/core.c" -o "$build/core.o"
    "${cc[@]}" $werror "${includes[@]}" -c "$root/src/qnx_backend.c" -o "$build/qnx_backend.o"
    "${cc[@]}" "${includes[@]}" -c "$generated/fuse_opt.c" -o "$build/fuse_opt.o"
    "${cc[@]}" "${includes[@]}" -c "$upstream/lib/fuse_log.c" -o "$build/fuse_log.o"
    rm -f "$build/libfuse3.a"
    "$archiver" rcs "$build/libfuse3.a" "$build/core.o" "$build/qnx_backend.o" \
        "$build/fuse_opt.o" "$build/fuse_log.o"
    "${cc[@]}" $werror -I"$root/include" "$root/src/mount.c" "${ldflags[@]}" -o "$build/qfuse-mount"
    "${cc[@]}" $werror -I"$root/include" "$root/src/unmount.c" "${ldflags[@]}" -o "$build/qfuse-unmount"
    echo "Built QFuse for $arch in $build"
    ;;
install)
    [[ $# -ge 4 ]] || usage
    prefix=${5:-/usr/local}
    [[ $prefix == /* && $prefix != / && $prefix != *..* ]] || { echo "build-native.sh: PREFIX must be absolute" >&2; exit 2; }
    for file in libfuse3.a qfuse-mount qfuse-unmount generated/libfuse_config.h; do
        [[ -f $build/$file ]] || { echo "build-native.sh: run build first ($file missing)" >&2; exit 2; }
    done
    dest=$4$prefix
    install -d "$dest/lib/pkgconfig" "$dest/bin" "$dest/include/fuse3" "$dest/include/qfuse/compat" \
        "$dest/share/licenses/qfuse"
    install -m 644 "$build/libfuse3.a" "$dest/lib/"
    install -m 755 "$build/qfuse-mount" "$build/qfuse-unmount" "$dest/bin/"
    python3 - "$root" <<'PY'
import hashlib, json, sys
from pathlib import Path
root = Path(sys.argv[1])
for name, digest in json.loads((root/'upstream.lock.json').read_text())['files'].items():
    if name.startswith('include/') and hashlib.sha256((root/'.cache/libfuse'/name).read_bytes()).hexdigest() != digest:
        raise SystemExit('Changed locked header: ' + name)
PY
    install -m 644 "$upstream"/include/fuse.h "$upstream"/include/fuse_common.h "$upstream"/include/fuse_opt.h \
        "$upstream"/include/fuse_log.h "$upstream"/include/fuse_lowlevel.h "$generated/libfuse_config.h" \
        "$dest/include/fuse3/"
    install -m 644 "$root/include/qfuse/control.h" "$root/include/qfuse/admin.h" "$dest/include/qfuse/"
    install -m 644 "$root/include/qfuse/compat/dirent.h" "$dest/include/qfuse/compat/"
    install -m 644 "$root/LICENSE" "$dest/share/licenses/qfuse/QFuse-MIT"
    install -m 644 "$upstream/LGPL2.txt" "$dest/share/licenses/qfuse/libfuse-LGPL2.txt"
    cat > "$dest/lib/pkgconfig/fuse3.pc" <<PC
prefix=$prefix
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: fuse3
Description: QFuse, a tested high-level FUSE subset for QNX 8.0
Version: 3.16.2
Libs: -L\${libdir} -lfuse3
Cflags: -I\${includedir}/fuse3 -D_FILE_OFFSET_BITS=64
PC
    cat > "$dest/lib/pkgconfig/qfuse-dirent.pc" <<PC
prefix=$prefix
includedir=\${prefix}/include

Name: qfuse-dirent
Description: Opt-in QNX directory-entry source adapter
Version: 1.0
Requires: fuse3
Cflags: -I\${includedir}/qfuse/compat -D_QNX_SOURCE
PC
    echo "Installed QFuse for $arch in $dest"
    ;;
*) usage ;;
esac
