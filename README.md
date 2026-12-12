<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/qfuse-logo-dark.svg">
    <img src="docs/assets/qfuse-logo-light.svg" alt="QFuse" width="460">
  </picture>
</h1>

<p align="center">
  <b>Run filesystems written for Linux's FUSE API on QNX 8.0, as native resource managers.</b><br>
  No kernel module. No shared daemon. Little or no change to the filesystem's source.
</p>

<p align="center">
  <a href="https://github.com/gowtham0992/qfuse/actions/workflows/host.yml"><img src="https://github.com/gowtham0992/qfuse/actions/workflows/host.yml/badge.svg" alt="Host checks"></a>
  <img src="https://img.shields.io/badge/QNX-8.0-0f766e" alt="QNX 8.0">
  <img src="https://img.shields.io/badge/API-FUSE%203%20high--level-0f766e" alt="FUSE 3 high-level API">
  <img src="https://img.shields.io/badge/targets-x86__64%20%7C%20aarch64le-475569" alt="x86_64 and aarch64le">
  <a href="https://github.com/gowtham0992/qfuse/tags"><img src="https://img.shields.io/badge/release-v0.9.3-0f766e" alt="Release v0.9.3"></a>
  <a href="#license"><img src="https://img.shields.io/badge/license-MIT%20%2B%20LGPL--2.1%20parts-475569" alt="MIT, with LGPL-2.1 libfuse parts in the built library"></a>
</p>

<p align="center">
  <a href="https://gowtham0992.github.io/qfuse/"><b>Website</b></a> ·
  <a href="https://youtu.be/YEc3trXMxLY">Demo video (3 min)</a> ·
  <a href="#quick-start">Quick start</a> ·
  <a href="https://gowtham0992.github.io/qfuse/codelab/">Codelab</a> ·
  <a href="#port-your-own-filesystem">Port your own</a> ·
  <a href="#documentation">Documentation</a> ·
  <a href="docs/guide/verification.md">Verification</a> ·
  <a href="#status-and-scope">Status</a>
</p>

On Linux a FUSE filesystem is a process fed by a kernel module. QNX is a
microkernel: every filesystem is already a process that answers messages.
QFuse is a `libfuse3.a` that turns those native messages into FUSE callbacks,
so an existing filesystem is compiled against it and mounts as an ordinary QNX
path.

```text
Linux:  application -> kernel VFS -> fuse.ko -> /dev/fuse -> libfuse -> filesystem callbacks
QNX:    application -> message pass ------------------------> QFuse  -> filesystem callbacks
```

Four filesystems are ported and tested:

| You want to | Filesystem | Change to its source |
| --- | --- | --- |
| Read and write exFAT volumes, as used by cameras, Windows and macOS | [exFAT driver 1.4.0](https://github.com/relan/exfat) | 7 lines, [merged upstream](https://github.com/relan/exfat/pull/218) |
| Mount a laptop or server folder on the target over SSH | [SSHFS 3.7.7](https://github.com/libfuse/sshfs) | none; an optional 14 lines speed up listings |
| Present a directory with different permissions | [bindfs 1.18.4](https://github.com/mpartel/bindfs) | 4 lines, [merged upstream](https://github.com/mpartel/bindfs/pull/187) |
| Mount a bucket of an S3-compatible object store | [s3fs-fuse 1.97](https://github.com/s3fs-fuse/s3fs-fuse) | none to its FUSE code; 15 added lines fix a shutdown abort. Tested over plain HTTP against a synthetic S3 service and SeaweedFS 4.55, not Amazon S3 or TLS |

<p align="center">
  <img src="docs/assets/demo-kill-exfat.png" alt="The exFAT driver is killed on QNX; it is checked and served again, and macOS accepts the volume" width="820"><br>
  <sub>From the <a href="https://youtu.be/YEc3trXMxLY">demo video</a>, actual output: the exFAT driver is killed, checked and served again, and macOS accepts the volume.</sub>
</p>

## What the microkernel adds

A filesystem here is one ordinary process, and QNX treats it like one. Each row
is tested on QNX 8.0.

| Situation | What happens |
| --- | --- |
| The filesystem process is killed | The kernel removes its mount point and nothing else is affected. With `--restart` the same path is served again about 0.1 s later. |
| The exFAT driver is killed three times in the middle of a write | Each time `exfatfsck` runs first and the volume is served again. Every file that had been closed is intact, and macOS's `fsck_exfat` accepts the volume afterwards. |
| The SSH server behind a mount stops answering | A reader gives up at its own deadline while the callback is still stuck. Other files keep working; status and stop still answer, because they do not go through the mount. |
| A busy filesystem shares one CPU with two 1 kHz loops | Callbacks run at their clients' priority (10 here). The priority-10 loop falls about 2 ms behind; the priority-60 loop stays within 0.5 ms of its quiet value, also while a callback is stalled and when the filesystem is killed. |
| A priority-55 thread reads from a mount beside a priority-50 1 kHz loop | By default the filesystem's work runs at 55, as on any QNX resource manager, and the loop falls about 2 ms behind. With `--max-priority 20` the filesystem's callbacks run at 20 and the loop stays within 0.5 ms of its quiet median, with no more turns over 1 ms late than when the system is quiet. |
| An unmodified program at priority 40 calls `read()`, `stat()` or `open()` on a filesystem that has stopped answering | With `--deadline 30:50` it gets `ETIMEDOUT` after 51 to 53 ms, and still within 72 ms while priority-20 threads keep every CPU busy; a priority-10 reader keeps waiting, other files keep working, and the event is in `slog2info -b qfuse` with the client's process ID. |

How each was measured, and what it does not show, is in
[verification](docs/guide/verification.md).

## Quick start

There are two ways to get QFuse: build it with the SDK on a Linux host, or, on a
QNX self-hosted system, install it as a package.

**1. Build** on a Linux x86_64 host with your own QNX SDP 8.0:

```sh
export QNX_SDP_ROOT="${QNX_SDP_ROOT:-$HOME/qnx800}"
source "$QNX_SDP_ROOT/qnxsdp-env.sh"
export QFUSE_ARCH=x86_64          # or aarch64le, to match your target
make install-sshfs                # the library, the tools and SSHFS
make exfat                        # the exFAT driver, formatter and checker
make s3fs                         # s3fs, for S3-compatible object storage
```

**2. Copy** the programs to the target. [Build and deployment](docs/guide/build.md)
lists them and where they are written.

**3. Mount**, on the QNX 8.0 target as root:

```sh
# An exFAT card: checked and served again if its driver ever dies.
qfuse-mount start --restart --check "exfatfsck -p /dev/lo0" /data/card -- mount.exfat-fuse /dev/lo0 /data/card

# A laptop folder over SSH: programs run straight from it.
qfuse-mount sshfs -F /root/.ssh/laptop_config developer@laptop:/build-output /data/laptop
/data/laptop/hello

qfuse-mount status /data/card
qfuse-mount stop /data/card
```

**Or install it as a package** on a QNX 8.0 self-hosted system (the QNX
Developer Desktop, or an image made with QNX's `mkdistro`). `qfuse`, `qfuse-dev`
and `sshfs` build natively there with `abuild` from the
[`apk` recipes](integration/aports/README.md), and are submitted to QNX's own
package repository ([qnx-ports/aports#839](https://github.com/qnx-ports/aports/pull/839),
[#840](https://github.com/qnx-ports/aports/pull/840)). Once QNX publishes them:

```sh
# once QNX publishes them; until then, abuild -r builds the same packages
apk add qfuse sshfs        # qfuse-dev adds libfuse3.a, the headers and fuse3.pc
```

Never built for QNX before? The [codelab](docs/guide/codelab.md) takes the exFAT
driver from an empty directory to a mounted, killed, checked and restarted
filesystem in about 30 minutes. The shortest possible check is the
[reproduction guide](docs/guide/reproduce.md): build, mount the hello example,
read its file, stop it.

| | |
| --- | --- |
| QNX version | QNX OS 8.0, built with QNX SDP 8.0 |
| Target | QEMU guests generated by `mkqnximage`: x86_64 and aarch64le (`virt`), four CPUs, 512 MB. For the packages, QNX 8.0 self-hosted systems made with QNX's `mkdistro`, also in QEMU. No physical board has been tested. |
| Toolchain | QNX SDP 8.0 `qcc` with the `gcc_ntox86_64` and `gcc_ntoaarch64le` variants, on a Linux x86_64 host (Ubuntu 22.04 and 24.04 userlands); or QNX's own clang and `abuild` on a self-hosted system |
| Host needs | Bash, GNU make, a host C compiler, Python 3 with venv/pip, patch, pkg-config, ninja, tar and xz. Downloads are pinned and checked; the SDK stays in your own installation. |

## Port your own filesystem

Any filesystem that uses libfuse's high-level API (`struct fuse_operations`,
`fuse_main`) is a candidate. Start by letting the audit read its source:

```sh
python3 scripts/port-audit.py /path/to/filesystem-source
```

It reports which FUSE API the project uses, which callbacks QFuse will and will
not call, which libfuse functions and mount options it relies on, and where its
per-platform code is, before anything is compiled. Then follow the
[codelab](docs/guide/codelab.md) or the [porting guide](docs/guide/porting.md).
In the four ports here the work was in the operating-system code (byte order,
a directory flag, a shutdown order in s3fs), never in the FUSE code.

## How it works

```mermaid
flowchart LR
    C[QNX applications] -->|Native messages| D[Data dispatch]
    D --> F[Existing FUSE callbacks]
    F --> S[SFTP server or backing filesystem]
    M[qfuse-mount] -->|Separate native channel| A[Status and lifecycle control]
    U[Kernel unblock handling] --> D
```

Each filesystem links against `libfuse3.a` and becomes its own resource
manager. Connect and I/O messages map to its callbacks, with the caller's
identity taken from the kernel for every permission check. Callbacks on
different files can overlap; a per-file lock orders work on one file, and
queued path leases order namespace changes such as rename. A cancel monitor
releases a waiting client even when every worker is inside third-party code.
`qfuse-mount` starts, inspects, stops and optionally supervises a filesystem
over a channel that does not go through the mount.
[Architecture](docs/guide/architecture.md) has the detail.

<details>
<summary><b>Where the QNX-specific code is</b></summary>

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
- [`integration/qnx-ports/qfuse`](integration/qnx-ports/qfuse): the qnx-ports
  build recipe, in the same six-file form as the ports merged there; it calls
  [`scripts/build-native.sh`](scripts/build-native.sh), which builds and installs
  QFuse for one architecture with the SDK's own `qcc`.
- [`integration/aports`](integration/aports): `apk` recipes for `qfuse` and
  `sshfs`, built natively on QNX with `QFUSE_NATIVE=1`
  (`scripts/build-native.sh`) and checked with `scripts/test-host.py --native`.
- [`tests/`](tests): native tests that run on the target, using kernel
  timeouts, high-resolution timers, client priorities and procfs thread states.
- [`docs/proof/`](docs/proof): transcripts from QNX 8.0 guests, including
  `pidin info` output and the build-source manifest.

</details>

## Documentation

| Guide | What it covers |
| --- | --- |
| [Codelab](docs/guide/codelab.md) | Port the exFAT driver step by step, then kill it and watch it come back |
| [Packages](integration/aports/README.md) | The `apk` recipes for QNX's package repository, and how to build them on QNX |
| [Usage](docs/guide/usage.md) | `qfuse-mount` start, status, stop, restart and the check before restart |
| [Build and deployment](docs/guide/build.md) | Every build target, the files produced and how to deploy them |
| [Supported profile](docs/guide/profile.md) | Exactly which callbacks, options and behaviours are provided, and which are not |
| [Porting guide](docs/guide/porting.md) | Evaluating and adapting another FUSE filesystem |
| [Architecture](docs/guide/architecture.md) | Locking, ownership, limits and failure behaviour |
| [Verification](docs/guide/verification.md) | Every test, what it showed, what it did not, and the failing run before each fix |
| [Security](docs/guide/security.md) | Running SSHFS under a dedicated non-root user with a QNX security policy |
| [Live workflow](docs/guide/live-workflow.md) | Build on a laptop, run from the mount on QNX |
| [Measurement](docs/guide/measurement.md) | Small-file cost over SSHFS, method and raw results |
| [Background](docs/guide/background.md) | Where this fits beside NFS and QNX's own tools, and prior art |
| [How AI was used](docs/guide/ai-workflow.md) | The working rules, and five rounds of hostile review whose every claim had to survive the target |

## What is verified

All of it runs natively on QNX 8.0 guests for x86_64 and aarch64le, and every
fix has a recorded run that fails on the build before it.
[Verification and evidence](docs/guide/verification.md) separates native
execution from host-only checks and lists the exact qualifications.

<details>
<summary><b>The list</b></summary>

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
- An automated campaign killed the exFAT driver 200 times per guest at random
  points. It found three ways the driver itself can leave a volume `exfatfsck`
  cannot repair, the same under Linux FUSE. A reordering patch removes two of
  them (10 of 400 kills before, 0 of 400 after); an interrupted rename can
  still lose the file.
- Only `open`, `create` and `opendir` set the file handle later callbacks see,
  as in libfuse. Found by packaging SSHFS with its own defaults: its directory
  cache made any listing crash SSHFS on QNX. Fixed; the read-only SSHFS suite
  now also runs with SSHFS's own options.
- The two 2026 SSHFS advisories (CVE-2026-47187, CVE-2026-48711) reproduce on
  QNX with SSHFS 3.7.3 and not with the 3.7.7 now pinned.
- The `apk` packages build natively on QNX x86_64 and aarch64 from the `v0.9.3`
  tag, pass their `check()`, install, and mount: libfuse's `hello.c` built with
  `pkg-config fuse3` alone, and an SFTP share through the packaged SSHFS.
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
- A seeded random-operation test runs the same generated calls natively and
  through a mount and reduces any difference to the shortest sequence that
  shows it. What it found is fixed and kept as 18 named cases; three
  were wrong results, not just wrong error codes. 60 seeds of 2,000 operations then
  matched on both guests.
- s3fs: multipart upload, rename, chmod, truncate, append, symlinks and a
  remount, checked against what the S3 service holds; with `--deadline` a read
  of an object the service never answers gets `ETIMEDOUT` after about 50 ms.
- A 5,000-file native copy/diff, executable loading, handle lifetime,
  permissions, concurrent clients and process-death recovery.
- Callbacks run at their client's priority: a priority-10 loop sharing the CPU
  with a busy filesystem falls behind while a priority-60 loop does not.
- An optional priority ceiling (`--max-priority`): with it a priority-55 client's
  the filesystem's callbacks run at 20 and a priority-50 loop on the same CPU keeps its timing.
- An optional server-side deadline (`--deadline 30:50`): an unmodified `read()`,
  `stat()` or `open()` at priority 30 or above gets `ETIMEDOUT` about 50 ms into a
  stalled callback; lower priorities wait as before.
- Mounts, deadline replies, crashes, check verdicts and restarts are written to the
  QNX system log (`slog2info -b qfuse`).
- An optional attribute cache (`attr_timeout`, `entry_timeout`): changes through the
  mount are seen at once, changes behind it after the timeout.
- Held-callback tests cover unrelated directory access, priority-50 clients,
  signal/kernel-timeout interruption, descriptor close/exit and late replies.
- Saturation tests fill the admitted request budget and check timeout handling,
  and that killed clients still exit and the mount still answers while it is full.
- Clean-clone rebuilds in separate Ubuntu userlands on the same owner's host.
- The latest full native regression, 10 Dec 2026: 242 PASS, 0 FAIL on each
  architecture ([round5-fixes.txt](docs/proof/round5-fixes.txt)); the 51
  system calls and the 5,000-file copy it includes are shown in
  [current-native-arm.txt](docs/proof/current-native-arm.txt).

</details>

## Status and scope

QFuse is **experimental**. Know these before you rely on it:

- **A tested subset.** The FUSE 3 high-level API (version 31), with mounts
  managed by root. No low-level API, extended attributes, advisory locking or
  writable shared mmap. The [supported profile](docs/guide/profile.md) is exact.
- **Emulator only.** Verified on QNX 8.0 x86_64 and aarch64le in QEMU with four
  processors. No physical board or storage medium has been tested.
- **No timing guarantee.** The timing figures are medians on an emulator. No
  hard-real-time or safety claim is made, and a FUSE filesystem is not a
  replacement for a qualified QNX filesystem in a production system.
- **Small files over SSHFS are slow.** Listing 5,000 small files took about
  22 s over SSHFS in the lab. The optional attribute
  cache (`--cache`) made repeated `lstat` 2.5 times faster and reading every
  file 28% faster, but does not speed up a first listing.
  [Method and raw results](docs/guide/measurement.md).
- **One author so far.** Everything here was run by the author. If you have a
  QNX 8.0 target, a report in
  [issue #1](https://github.com/gowtham0992/qfuse/issues/1) of what happened
  when you tried it would be the most useful contribution there is.

## Where it fits

Developers arriving at QNX know Linux tools, and several everyday ones are FUSE
filesystems. The filesystems described in QNX 8.0's
[System Architecture guide](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/fsys.html)
do not include exFAT, and its
[discontinuation notice](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/networking.html)
removes `fs-cifs` and Qnet. QFuse does not replace those services: SSHFS reaches
a server through authorized SSH with key authentication and a pinned host key,
and the exFAT driver reads and writes volumes that macOS also accepts. QNX's
[NFS client](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.user_guide/topic/fsystems_NFS.html)
and [VS Code Toolkit](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.qnxtoolkit.user_guide/topic/launching_an_application.html)
still serve established sharing and deployment workflows.
[Background](docs/guide/background.md) has the context and the limits of the
demand evidence.

**Prior art.** The
[QNX Community FUSE Project](https://community.qnx.com/sf/projects/qnx_community_fuse_project/),
created in 2009, already described mapping FUSE onto QNX resource managers and
used the name `qfuse`, with libfuse 2.7.4 on QNX 6.3.2. This repository is an
independent implementation for QNX 8.0 and FUSE 3. It is not a continuation of
that source tree or an official QNX product: the idea and the name have
precedent, and the implementation, supported subset, interruption handling,
lifecycle tools and verification are the work presented here.

## Upstream

The ports are pinned to releases and fetched by URL; this repository holds the
porting layer and build work, not upstream history:
[libfuse 3.16.2](https://github.com/libfuse/libfuse) (the API being provided,
its option parser and the hello and passthrough examples, which build
unchanged), [SSHFS 3.7.7](https://github.com/libfuse/sshfs), the
[exFAT driver 1.4.0](https://github.com/relan/exfat),
[bindfs 1.18.4](https://github.com/mpartel/bindfs) and
[s3fs-fuse 1.97](https://github.com/s3fs-fuse/s3fs-fuse).

| Change | Pull request | State |
| --- | --- | --- |
| exFAT: a QNX branch in its platform header | [relan/exfat#218](https://github.com/relan/exfat/pull/218) | **merged** by the maintainer, 22 Nov 2026 |
| bindfs: open its source directory with `O_DIRECTORY` | [mpartel/bindfs#187](https://github.com/mpartel/bindfs/pull/187) | **merged** by the maintainer, 22 Nov 2026 |
| exFAT: keep the volume consistent if the driver is killed mid-truncate or mid-flush, found by the kill campaign | [relan/exfat#220](https://github.com/relan/exfat/pull/220) | open, 28 Nov 2026 |
| exFAT: an interrupted rename loses the file (report) | [relan/exfat#221](https://github.com/relan/exfat/issues/221) | open, 28 Nov 2026 |
| QFuse build recipe for qnx-ports | [qnx-ports/build-files#334](https://github.com/qnx-ports/build-files/pull/334) | open, not yet reviewed |
| QFuse as an `apk` package for QNX's package server, built natively on QNX | [qnx-ports/aports#839](https://github.com/qnx-ports/aports/pull/839) | open, 29 Nov 2026 |
| SSHFS 3.7.7 as an `apk` package, built against QFuse | [qnx-ports/aports#840](https://github.com/qnx-ports/aports/pull/840) | open, 29 Nov 2026 |
| SSHFS: make its install script's relative link without GNU `ln --relative`, which BusyBox (and so QNX) lacks | [libfuse/sshfs#412](https://github.com/libfuse/sshfs/pull/412) | open, 29 Nov 2026 |

So the current development branches of the exFAT driver and of bindfs build
for QNX 8.0 as they are. The ports here are still pinned to the last releases
(exFAT 1.4.0, bindfs 1.18.4), which predate the merges and so carry the same
small patches.

SSHFS needs no change: upstream's 3.7.7 builds unmodified and passes the same
checks. The pinned 3.7.7 build carries one optional patch that lets a directory
listing answer the `stat` calls that follow it. The pin moved from 3.7.3 to
3.7.7 for two 2026 SSHFS advisories, CVE-2026-47187 and CVE-2026-48711: both
reproduce on QNX with 3.7.3 (an SFTP server's symlink read a file on the QNX
machine itself, and a crafted mount source ran a command) and neither does with
3.7.7 ([sshfs-advisories.txt](docs/proof/sshfs-advisories.txt)). Before the two
patches were offered, each was built and tested on QNX against its project's
current branch ([upstream-current.txt](docs/proof/upstream-current.txt)). These
are tested baselines, not a claim that every FUSE program or mount option
works.

## License

QFuse's own code is [MIT](LICENSE). The library it builds, `libfuse3.a`,
also contains two files of libfuse 3.16.2, its option parser and its logger,
which are LGPL 2.1, and installs libfuse's LGPL headers, so the built library
is `MIT AND LGPL-2.1-only`. A filesystem linked statically against it, which
is the only way it is built today, takes on LGPL 2.1 section 6: whoever
distributes it must let the recipient relink it against a changed library,
for example by supplying its object files, and its terms must allow changing
the program and reverse engineering to debug such changes. For the GPL filesystems ported here
that is met by their source. Upstream components keep their own licenses; see
[THIRD_PARTY.md](THIRD_PARTY.md). This repository contains source
and build instructions only: no SDK, licence files, target images, keys or
credentials.
