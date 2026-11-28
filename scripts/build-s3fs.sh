#!/usr/bin/env bash
# Optional fourth filesystem: s3fs-fuse, a bucket of an S3-compatible object
# store as a directory. C++, compiled directly with the SDK compiler against
# the installed QFuse package. libcurl, libxml2 and OpenSSL come with the SDK
# and with the QNX 8.0 image, so nothing else is built.
set -euo pipefail
export QEMU_CPU=${QFUSE_BUILD_CPU:-Nehalem}
project_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
source "$project_root/scripts/target-config.sh"
source "$QNX_SDP_ROOT/qnxsdp-env.sh" >/dev/null
python3 "$project_root/scripts/fetch-s3fs.py"
# Install a matching freshly built library/package before compiling the driver.
bash "$project_root/scripts/package-qnx.sh"
mkdir -p "$QFUSE_BUILD_PARENT"
port_root=$(mktemp -d "$QFUSE_BUILD_PARENT/s3fs.XXXXXX")
python3 - "$project_root" "$port_root" <<'PY'
from pathlib import Path
import hashlib,json,sys,tarfile
root=Path(sys.argv[1]);destination=Path(sys.argv[2]);lock=json.loads((root/'s3fs.lock.json').read_text())
archive=root/'.cache'/('s3fs-'+lock['version']+'.tar.gz')
assert hashlib.sha256(archive.read_bytes()).hexdigest()==lock['sha256']
with tarfile.open(archive) as source:
 for item in source:
  relative=Path(*Path(item.name).parts[1:])
  if relative.is_absolute() or '..' in relative.parts:raise SystemExit('Unsafe upstream path')
  target=destination/relative
  if item.isdir():target.mkdir(parents=True,exist_ok=True)
  elif item.isfile():
   target.parent.mkdir(parents=True,exist_ok=True);target.write_bytes(source.extractfile(item).read());target.chmod(item.mode&0o777)
# What ./configure would write. The three CURLOPT options exist in the SDK's libcurl.
(destination/'config.h').write_text('#define PACKAGE "s3fs"\n#define PACKAGE_NAME "s3fs"\n#define VERSION "'+lock['version']+'"\n'
 '#define PACKAGE_VERSION "'+lock['version']+'"\n#define COMMIT_HASH_VAL " (commit:'+lock['commit'][:7]+')"\n'
 '#define S3FS_PTHREAD_MUTEX_RECURSIVE PTHREAD_MUTEX_RECURSIVE\n#define HAVE_CURLOPT_TCP_KEEPALIVE 1\n'
 '#define HAVE_CURLOPT_SSL_ENABLE_ALPN 1\n#define HAVE_CURLOPT_KEEP_SENDING_ON_ERROR 1\n')
PY
cd "$port_root"
patch --batch -p1 < "$project_root/patches/s3fs-qnx.patch"
export QFUSE_COMPILER_FAILURE_FILE="$port_root/compiler-failure"
export PKG_CONFIG_LIBDIR=$QFUSE_INSTALL_PREFIX/lib/pkgconfig
unset PKG_CONFIG_SYSROOT_DIR
compile() { python3 "$project_root/scripts/qnx-compiler.py" "$QNX_HOST/usr/bin/q++" -V"${QFUSE_CC_VARIANT}_cxx" "$@"; }
# -DSA_RESTART=0: QNX has no SA_RESTART; s3fs sets it on three handlers whose
# signals interrupt nothing that needs restarting. The directory-entry adapter
# supplies d_type for the one place s3fs reads it.
# shellcheck disable=SC2046
flags=(-std=gnu++17 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -DUSE_OPENSSL_30 -DSA_RESTART=0 -g -O1 -fno-exceptions
       $(pkg-config --cflags fuse3 qfuse-dirent) -I"$QNX_TARGET/usr/include/libxml2")
sources=(s3fs s3fs_global s3fs_help s3fs_logger s3fs_xml metaheader mpu_util curl curl_share curl_util
         s3objlist cache cache_node string_util s3fs_cred s3fs_util s3fs_threadreqs fdcache fdcache_entity
         fdcache_page fdcache_stat fdcache_auto fdcache_fdinfo fdcache_pseudofd fdcache_untreated filetimes
         addhead sighandlers threadpoolman syncfiller common_auth openssl_auth)
mkdir -p obj
for name in "${sources[@]}"; do
    compile "${flags[@]}" -c "src/$name.cpp" -o "obj/$name.o"
done
# shellcheck disable=SC2046
compile obj/*.o $(pkg-config --libs fuse3) -lcurl -lxml2 -lcrypto -lssl -lregex -lsocket -o "$port_root/s3fs"
python3 "$project_root/scripts/qnx-compiler.py" "$QNX_HOST/usr/bin/qcc" -V"$QFUSE_CC_VARIANT" -std=c11 -D_QNX_SOURCE \
    -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror "$project_root/tests/test_s3fs.c" -o "$port_root/test-s3fs"
[[ ! -e $QFUSE_COMPILER_FAILURE_FILE ]]
ln -sfn "$port_root" "$QFUSE_BUILD_PARENT/s3fs-latest"
printf 'Built s3fs: %s/s3fs\n' "$port_root"
