# Packages for QNX's own repository

`qfuse/APKBUILD` packages QFuse for
[qnx-ports/aports](https://github.com/qnx-ports/aports), the recipes behind QNX's
open-source package server ([oss.qnx.com](https://oss.qnx.com)). Once published, a
QNX self-hosted system gets QFuse with:

```sh
apk add qfuse qfuse-dev
```

`qfuse` holds `qfuse-mount`, `qfuse-unmount` and the licences. `qfuse-dev` holds
`libfuse3.a`, the FUSE 3 and QFuse headers and `fuse3.pc`, so a filesystem written
for Linux's FUSE 3 API builds with `pkg-config fuse3` as it does on Linux.

The recipe follows QNX's contribution rules: it builds natively on the QNX target
for x86_64 and aarch64, `check()` writes JUnit XML, licences are SPDX
(`MIT AND LGPL-2.1-only`, the latter for the libfuse option parser and logger it
includes), and sources come from tagged releases.

Status: built and tested on QNX 8.0 self-hosted systems for both architectures
([aports-qfuse.txt](../../docs/proof/aports-qfuse.txt)); not yet submitted. The
build-from-source route in the main README and the
[qnx-ports/build-files recipe](../qnx-ports) stay as they are.

To try it on a QNX self-hosted system (the QNX Developer Desktop, or an image made
with QNX's `mkdistro`), with `abuild` set up:

```sh
cd qfuse && abuild -r
apk add --allow-untrusted ~/packages/*/*/qfuse-0.9.0-r0.apk ~/packages/*/*/qfuse-dev-0.9.0-r0.apk
```
