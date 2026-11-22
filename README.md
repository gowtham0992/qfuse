<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/qfuse-logo-dark.svg">
    <img src="docs/assets/qfuse-logo-light.svg" alt="QFuse: Linux FUSE filesystems, native on QNX 8.0" width="460">
  </picture>
</p>

# QFuse

**Filesystems written for Linux's FUSE API, running on QNX 8.0 as native
resource managers.** Three are ported and tested here. One needs seven added
lines, one four, one none.

| You want to | Filesystem | Change to its source |
| --- | --- | --- |
| Read and write exFAT volumes, as used by cameras, Windows and macOS | [exFAT driver 1.4.0](https://github.com/relan/exfat) | 7 lines |
| Mount a laptop or server folder on the target over SSH | [SSHFS 3.7.3](https://github.com/libfuse/sshfs) | none; an optional 11 lines speed up listings |
| Present a directory with different permissions | [bindfs 1.18.4](https://github.com/mpartel/bindfs) | 4 lines |

On Linux a FUSE filesystem is a process fed by a kernel module. QNX is a
microkernel: every filesystem is already a process that answers messages.
QFuse is a `libfuse3.a` that turns those native messages into FUSE callbacks,
so the filesystem's own code needs little or no change, and there is no kernel
module and no shared daemon.

```text
Linux:  application -> kernel VFS -> fuse.ko -> /dev/fuse -> libfuse -> filesystem callbacks
QNX:    application -> message pass ------------------------> QFuse  -> filesystem callbacks
```

## Try it

On a QNX 8.0 target, as root, once the programs are [built](docs/guide/build.md)
and copied over:

```sh
# an exFAT card, checked and served again if its driver ever dies
qfuse-mount start --restart --check "exfatfsck -p /dev/lo0" /data/card -- mount.exfat-fuse /dev/lo0 /data/card
# a laptop folder over SSH; programs run straight from it
qfuse-mount sshfs -F /root/.ssh/laptop_config developer@laptop:/build-output /data/laptop
qfuse-mount status /data/card
```

- The [codelab](docs/guide/codelab.md) ports the exFAT driver from an empty
  directory in about 30 minutes.
- `python3 scripts/port-audit.py <source directory>` reads another FUSE
  filesystem's source and reports what it needs from QFuse before you compile
  anything.
- [How AI was used, and how it was kept honest](docs/guide/ai-workflow.md):
  the working rules, and two rounds of hostile review by a second model whose
  every claim had to survive the target.

## What the microkernel adds

Each of these is the microkernel's doing, and each is tested here on QNX 8.0:

| Situation | What happens |
| --- | --- |
| The filesystem process is killed | The kernel removes its mount point and nothing else is affected. With `--restart` the same path is served again about 0.1 s later. |
| The exFAT driver is killed three times in the middle of a write | Each time `exfatfsck` runs first and the volume is served again. Every file that had been closed is intact, and macOS's `fsck_exfat` accepts the volume afterwards. |
| The SSH server behind a mount stops answering | A reader gives up at its own deadline while the callback is still stuck. Other files keep working; status and stop still answer, because they do not go through the mount. |
| A busy filesystem shares one CPU with two 1 kHz loops | Callbacks run at their clients' priority (10 here). The priority-10 loop falls about 2 ms behind; the priority-60 loop stays within 0.5 ms of its quiet value, also while a callback is stalled and when the filesystem is killed. |

How each was measured, and what it does not show, is in
[verification](docs/guide/verification.md).

## Status and scope

QFuse is experimental: a tested, source-compatible subset of the FUSE 3
high-level API (version 31), with mounts managed by root. It is verified on
QNX 8.0 x86_64 and aarch64le in QEMU with four processors; no physical board
has been tested, the timing figures are medians on an emulator, and no
hard-real-time or safety claim is made. Building needs a Linux x86_64 host
with QNX SDP 8.0. The [supported profile](docs/guide/profile.md) says exactly
what is and is not provided. An optional
[service profile](docs/guide/security.md) runs SSHFS and SSH under a dedicated
non-root user; it is verified on ARM QEMU and needs target-specific
security-policy integration.

## Where it fits

Developers arriving at QNX know Linux tools, and several everyday ones are
FUSE filesystems. QNX 8.0's [discontinuation notice](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/networking.html)
removes `fs-cifs` and directs users to compatible third-party SMBv3 clients;
Qnet is also discontinued. The filesystems described in QNX 8.0's
[System Architecture guide](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/fsys.html)
are QNX 6 power-safe, DOS/FAT, Ext2, UDF, Squash and the compressed/trusted-disk
layers; exFAT is not among them.

QFuse gives developers a tested porting layer for high-level FUSE code. SSHFS
mounts a server through authorized SSH/SFTP access with key authentication and
a pinned host key, without configuring an NFS export; it does not mount SMB
shares or replace Qnet's distributed services. The exFAT driver reads and
writes volumes that macOS also accepts, from an image file or a QNX block
device. bindfs exercises another callback-based filesystem. Other FUSE projects
require individual evaluation.

QNX's [NFS client](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.user_guide/topic/fsystems_NFS.html)
and [VS Code Toolkit](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.qnxtoolkit.user_guide/topic/launching_an_application.html)
still support established sharing and deployment workflows. See
[background and prior art](docs/guide/background.md) for the historical context
and the limits of the demand evidence.

## Prior art and naming

The [QNX Community FUSE Project](https://community.qnx.com/sf/projects/qnx_community_fuse_project/),
created in 2009, already described mapping FUSE onto QNX resource managers. Its
[wiki](https://community.qnx.com/sf/wiki/do/viewPage/projects.qnx_community_fuse_project/wiki/HomePage)
uses the name `qfuse`, libfuse 2.7.4 and QNX 6.3.2. This repository is an
independent implementation for a tested QNX 8.0/FUSE 3 subset; it is not a
continuation of that source tree or an official QNX product. The architectural
idea and name have precedent. Our implementation, supported subset, interruption
handling, lifecycle tools and current verification are the work presented here.
Upstream libfuse fixtures and their licenses are listed in [THIRD_PARTY.md](THIRD_PARTY.md).

## Use it on QNX

After building and deploying the applications and their dependencies, configure
your target's OpenSSH client for key authentication and a pinned host key:

```sh
qfuse-mount sshfs -F /root/.ssh/laptop_config developer@laptop:/build-output /data/laptop
/data/laptop/hello
qfuse-mount status /data/laptop
qfuse-mount stop /data/laptop
```

The first command starts the filesystem in the background and waits for it to
be ready. Build new executables in the shared output folder on your development
computer; execute them directly from QNX. The optional
[local live-workflow lab](docs/guide/live-workflow.md) exports a scoped folder
without enabling a host SSH service.

When a callback or network operation stalls, an application can use signals or
QNX kernel timeouts to interrupt its wait. Filesystem code may still be running:
cancellation does not roll back writes or forcibly cancel third-party threads.
Namespace work on independent canonical paths can proceed while a callback is
stalled. Operations that overlap the affected path queue in arrival order, and
their client waits remain interruptible. Shared third-party locks or transports
can still block callbacks.
Use `qfuse-mount stop --force /data/laptop` for explicit process-level recovery,
or start the mount with `--restart` to have a filesystem that dies started again
at the same path. [Usage](docs/guide/usage.md) covers both.

An exFAT volume, from an image file or a block device such as QNX's
`devb-loopback`, restarted after a crash once it has passed a check:

```sh
qfuse-mount start --restart --check "/data/qfuse/exfatfsck -p /dev/lo0" /data/card -- \
    /data/qfuse/mount.exfat-fuse /dev/lo0 /data/card
```

## Build on a Linux SDK host

| | |
| --- | --- |
| QNX version | QNX OS 8.0, built with QNX SDP 8.0 |
| Target | QEMU guests generated by `mkqnximage`: x86_64 and aarch64le (`virt`), four CPUs, 512 MB. No physical board has been tested. |
| Toolchain | QNX SDP 8.0 `qcc` with the `gcc_ntox86_64` and `gcc_ntoaarch64le` variants, on a Linux x86_64 host (Ubuntu 22.04 and 24.04 userlands) |

Requirements: your own activated QNX SDP 8.0; Bash, GNU make, a host C compiler,
Python 3 with venv/pip, patch, pkg-config, ninja, tar and xz. Downloads are pinned
and checked. The SDK and target runtime remain in your own installation.

```sh
# Portable callback checks, using the host compiler:
make check

# Select your licensed SDK and QNX target architecture:
export QNX_SDP_ROOT=/opt/qnx800
source "$QNX_SDP_ROOT/qnxsdp-env.sh"
export QFUSE_ARCH=x86_64       # or aarch64le
make install-sshfs
```

This builds real GLib/libffi, the library, applications and native probes in
user-owned directories. Source `scripts/target-config.sh` to inspect
`QFUSE_INSTALL_PREFIX` and the other configurable paths. The installed binaries
run on QNX; the static library and pkg-config metadata are for cross-compilation.
See [build and deployment](docs/guide/build.md) for native Linux and the optional
Mac/container arrangement.

For a first build without SSHFS or the local lab, follow the
[independent reproduction guide](docs/guide/reproduce.md): build, mount hello,
read its file, and stop it using your own SDK and target.

## What is verified

- SSHFS reads and writes over authenticated SFTP, with host-key rejection and
  persistence after remount.
- exFAT: format, write, rename, Unicode and case-insensitive names, four
  concurrent clients and persistence across remount. A volume formatted by
  macOS was written on QNX and then passed macOS's own `fsck_exfat`.
- A killed filesystem is restarted at the same path; a requested stop stays
  stopped. A check given with `--check` runs before each restart, and a
  failing one keeps the mount down.
- The exFAT driver killed three times in the middle of a write: checked and
  served again each time, every completed file intact, and the volume accepted
  afterwards by `exfatfsck` and by macOS's `fsck_exfat`.
- One read or write call of any size is completed in full; `init` is told real
  transfer sizes and what it chooses is honoured; `readdir` is asked for
  attributes when the client wants them; a filesystem with `mknod` and `open`
  but no `create` can create files; creation flags never reach `open`.
- `chmod` and create by an unprivileged user leave the same mode and owner as
  on the native filesystem, including the set-ID bits.
- A filesystem is never asked to remove a file whose handle it has not yet
  released, as libfuse guarantees; found by the exFAT port and tested with a
  dedicated fixture.
- 51 named native-versus-mounted syscall cases compare semantic results, exact
  errno and deterministic content/metadata.
- A 5,000-file native copy/diff, executable loading, handle lifetime,
  permissions, concurrent clients and process-death recovery.
- Callbacks run at their client's priority: a priority-10 loop sharing the CPU
  with a busy filesystem falls behind while a priority-60 loop does not.
- Held-callback tests cover unrelated directory access, priority-50 clients,
  signal/kernel-timeout interruption, descriptor close/exit and late replies.
- Saturation tests fill the admitted request budget and check timeout handling,
  and that killed clients still exit and the mount still answers while it is full.
- Clean-clone rebuilds in separate Ubuntu userlands on the same owner's host.
  Independent developer reproduction is [requested separately](https://github.com/gowtham0992/qfuse/issues/1).

[Verification and evidence](docs/guide/verification.md) distinguishes native
execution from host-only checks and lists the exact qualifications.

## Measured small-file cost

Over 5,000 synthetic 97-byte files in a four-CPU ARM QNX QEMU/loopback lab:

| Operation | Native | SSHFS |
| --- | ---: | ---: |
| `ls -lR` | 0.5–0.6 s | 23.9–24.6 s |
| `lstat` every file | 1.3 s | 39.3–44.2 s (was 79.1–79.6 s) |
| Open, read and verify every file | 2.6–3.0 s | 84.1–95.5 s |

Ranges are two interleaved runs on the current build; the `lstat` comparison is
against two runs of the previous build in between them. Small files are
expensive over SSHFS: every path lookup checks each parent directory over the
network, because the profile disables attribute caching. These are lab samples
with unflushed caches, a Mac-backed SFTP share and no physical network, not a
hardware benchmark or NFS comparison.
[Method, environment and raw results](docs/guide/measurement.md).

## How it works

Each filesystem links against `libfuse3.a`. Native QNX connect/I/O messages map
to its callbacks, with authenticated caller identities and permission checks.
The dispatcher permits callbacks on different files to overlap. Tests hold one
callback while unrelated requests complete and exercise four-CPU scheduling;
they do not assert simultaneous callback execution on distinct CPUs. A per-file operation lock
serializes open, stat and I/O on that file. Short state critical sections protect
SDK attributes and namespace bookkeeping. Queued path leases protect namespace
transactions, including atomic source/destination reservation for rename. The
dispatcher releases state locks around foreign callbacks. Deferred release runs outside the request's reply lifetime.

```mermaid
flowchart LR
    C[QNX applications] -->|Native messages| D[Data dispatch]
    D --> F[Existing FUSE callbacks]
    F --> S[SFTP server or backing filesystem]
    M[qfuse-mount] -->|Separate native channel| A[Status and lifecycle control]
    U[Kernel unblock handling] --> D
```

The data dispatch, cancellation monitor, deferred cleanup and administration
channel belong to the filesystem process. There is no shared QFuse daemon or
additional FUSE kernel module. [Architecture](docs/guide/architecture.md) explains
locking, ownership, limits and failure behavior.

## Where the QNX-specific code is

- [`src/qnx_backend.c`](src/qnx_backend.c): `resmgr_attach()` registration and
  the connect/I/O handlers that turn native QNX messages into FUSE callbacks,
  using `iofunc_client_info_ext()` for kernel-authenticated caller identity.
- [`src/qnx_requests.inc`](src/qnx_requests.inc) and
  [`src/qnx_pool.inc`](src/qnx_pool.inc): the `thread_pool_create()` dispatcher,
  unblock handling through `MsgInfo()`/`_NTO_MI_UNBLOCK_REQ` and `MsgError()`,
  admission limits and the cancel monitor.
- [`src/qnx_admin.inc`](src/qnx_admin.inc) and [`src/mount.c`](src/mount.c): the
  separate management channel (`ChannelCreate()`, `ConnectClientInfoExt()`) and
  the `qfuse-mount` launcher, which uses `TimerTimeout()` for bounded requests.
- [`integration/qnx-ports/qfuse`](integration/qnx-ports/qfuse): the build recipe
  in QNX `recurse.mk`/`common.mk` form.
- [`tests/`](tests): native tests that run on the target, using kernel
  timeouts, client priorities and procfs thread states.
- [`docs/proof/`](docs/proof): transcripts from QNX 8.0 guests, including
  `pidin info` output and the build-source manifest.

## Compatibility and contribution

Upstream projects, fetched by pinned URL and not copied into this repository:
[libfuse 3.16.2](https://github.com/libfuse/libfuse) (the API being provided,
its option parser and the hello/passthrough examples),
[SSHFS 3.7.3](https://github.com/libfuse/sshfs),
the [exFAT driver 1.4.0](https://github.com/relan/exfat) and
[bindfs 1.18.4](https://github.com/mpartel/bindfs).

Upstream hello and passthrough sources build unchanged. Passthrough selects the
explicit optional `qfuse-dirent` adapter for QNX directory-entry conversion.
SSHFS needs no source change; upstream's current 3.7.7 was built unmodified
and passes the same checks. The pinned 3.7.3 build carries one optional patch,
a QNX-specific directory attribute flag for complete SFTP metadata, which lets
native directory reads batch stats without enabling a positive-TTL permission
cache.
The optional bindfs 1.18.4 port mounts a permission-transformed view with the
directory adapter and one QNX directory-open flag patch.
The optional exFAT 1.4.0 port needs only a QNX branch in the driver's platform
header; its FUSE code is unchanged.
These are tested compatibility baselines, not a claim that every FUSE program
or mount option works.

The two patches that are needed are offered to their projects:
[relan/exfat#218](https://github.com/relan/exfat/pull/218) and
[mpartel/bindfs#187](https://github.com/mpartel/bindfs/pull/187). Before
offering them, each was built and tested on QNX against the project's current
branch, not only the pinned release
([upstream-current.txt](docs/proof/upstream-current.txt)). They are open pull
requests; neither has been reviewed or accepted. A third, for SSHFS, was
withdrawn once QFuse no longer needed it.

The [porting guide](docs/guide/porting.md) explains how to evaluate another
filesystem. The [qnx-ports recipe](integration/qnx-ports/qfuse) is proposed in
[upstream PR #334](https://github.com/qnx-ports/build-files/pull/334); acceptance
is pending. Upstream source is fetched by pinned URL; this repository contains
the porting layer and build work, not upstream Git history.

Original QFuse code is MIT. Upstream components retain their own licenses; see
[THIRD_PARTY.md](THIRD_PARTY.md). Public distributions contain source and build
instructions, excluding SDKs, licenses, target images, keys and credentials.
