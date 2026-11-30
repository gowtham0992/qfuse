# Packages for QNX's own repository

`qfuse/APKBUILD` packages QFuse, and `sshfs/APKBUILD` packages upstream SSHFS
3.7.7 built against it, for [qnx-ports/aports](https://github.com/qnx-ports/aports),
the recipes behind QNX's open-source package server ([oss.qnx.com](https://oss.qnx.com)).
Once published, a QNX self-hosted system gets them with:

```sh
apk add qfuse qfuse-dev    # the library, tools, headers and fuse3.pc
apk add sshfs              # mount a folder over SSH
```

`qfuse` holds `qfuse-mount`, `qfuse-unmount` and the licences. `qfuse-dev` holds
`libfuse3.a`, the FUSE 3 and QFuse headers and `fuse3.pc`, so a filesystem written
for Linux's FUSE 3 API builds with `pkg-config fuse3` as it does on Linux.

The recipe follows QNX's contribution rules: it builds natively on the QNX target
for x86_64 and aarch64, `check()` writes JUnit XML, licences are SPDX
(`MIT AND LGPL-2.1-only`, the latter for the libfuse option parser and logger it
includes), and sources come from tagged releases.

`sshfs/APKBUILD` starts from Alpine's recipe (credited in its `Alpine-Maintainer`
line). Two changes for QNX: it links `-lsocket`, where QNX keeps the socket
functions, and `install-helper-portable-ln.patch` replaces GNU `ln --relative` in
SSHFS's install script, which BusyBox's `ln` (and so QNX's) does not have; the same
fix is offered upstream as [libfuse/sshfs#412](https://github.com/libfuse/sshfs/pull/412). `check()` runs SSHFS's own `unit` test suite.

Status: built and tested on QNX 8.0 self-hosted systems for both architectures, from the published `v0.9.2` tag. Submitted as
[qnx-ports/aports#839](https://github.com/qnx-ports/aports/pull/839) (qfuse) and
[#840](https://github.com/qnx-ports/aports/pull/840) (sshfs), open
([aports-qfuse.txt](../../docs/proof/aports-qfuse.txt)). The
build-from-source route in the main README and the
[qnx-ports/build-files recipe](../qnx-ports) stay as they are.

To try it on a QNX self-hosted system (the QNX Developer Desktop, or an image made
with QNX's `mkdistro`), with `abuild` set up:

```sh
cd qfuse && abuild -r
apk add --allow-untrusted ~/packages/*/*/qfuse-0.9.2-r0.apk ~/packages/*/*/qfuse-dev-0.9.2-r0.apk
cd ../sshfs && abuild -r && apk add --allow-untrusted ~/packages/*/*/sshfs-3.7.7-r0.apk
```
