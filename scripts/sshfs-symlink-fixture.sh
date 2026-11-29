#!/usr/bin/env bash
# Root in qfuse-dev: add or remove the symlink fixture used by tests/test_sshfs_symlinks.c,
# inside the read-only SFTP export (served chrooted at /data). Usage: sshfs-symlink-fixture.sh add|remove
set -euo pipefail
d=/srv/qfuse-sftp/data/cve
case ${1:-} in
add) rm -rf "$d"; mkdir -p "$d"; printf 'inside\n' > "$d/target.txt"
     ln -s target.txt "$d/ok"
     ln -s /data/qfuse/cve-local-secret "$d/leak-absolute"
     ln -s ../../../../../../../../data/qfuse/cve-local-secret "$d/leak-relative"
     ln -s /data/qfuse "$d/dir-escape"
     mkdir -p "$d/sub"; ln -s sub/hop2 "$d/hop1"
     ln -s ../../../../../../../../data/qfuse/cve-local-secret "$d/sub/hop2"
     chmod -R a+rX "$d"; ls -l "$d";;
remove) rm -rf "$d";;
*) echo "usage: sshfs-symlink-fixture.sh add|remove" >&2; exit 2;;
esac
