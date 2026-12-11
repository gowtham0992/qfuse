# Verification scope

Native execution is the basis for QFuse's functionality claims. The current
profile has run on QNX 8.0 x86_64 and aarch64le under QEMU, with the owner's SDK
and private runtime. Both Linux build userlands use the same owner's host;
clean-clone rebuilds are not independent developer adoption.

## Processor configuration

Historical evidence predates the explicit SMP run and used one guest CPU;
receiver/worker counts in those transcripts are server threads, not processors.
The current lab defaults to four CPUs with multi-threaded TCG. Verify the actual
processor count with `pidin info` inside each guest. Held-callback tests prove
overlap and unrelated progress; append tests exercise serialization on one file.
No test asserts simultaneous callback execution on distinct CPUs. These are emulated SMP
functional checks, not physical-board or hardware-latency measurements.

[smp.txt](../proof/smp.txt) records completed native, namespace, saturation,
large-copy and SSHFS gates on both four-processor guests, plus the existing x86
bindfs port and shared-folder executable loading. It qualifies the failed setup
attempts and cleanup. The current source hashes and prior build manifests match;
the SMP run reused those binaries rather than performing another rebuild.

## Functional gates

- 51 named native-versus-mounted cases compare semantic returns, exact errno,
  deterministic bytes, sizes, owner/group/mode, link counts, explicit timestamps
  and selected filesystem geometry. Descriptor numbers are normalized. Device/
  inode identity, automatic timestamps and directory sizes are excluded.
- Separate permission, concurrency and lifecycle probes test authenticated
  clients, parent search/sticky permissions, appends, stable handles, native
  execution, unmount and process-death recovery.
- The 5,000-file gate uses actual native cp and diff, plus directory continuation,
  inode consistency, handle lifetime and remount checks.
- Stalled-callback probes hold an upstream read, require unrelated/default and
  priority-50 directory access, signal/kernel-timeout errors before release,
  descriptor close/exit and suppression of late replies to subsequent requests.
- Admission saturation fills all 32 payload slots and confirms kernel REPLY
  states before checking timeout errors. Read and open waiters are cancelled,
  then unrelated default/priority-50 access and absence of stranded mutex
  waiters are checked before releasing the original callback. Descriptor
  inheritance remains serviceable.
- Management probes verify kernel peer identity, root authorization, stale nonce
  rejection, bounded RPCs to a stopped process and graceful idle stop.
- Authenticated SSHFS tests cover readonly/writable operations, 200,037-byte data,
  larger partial I/O, wrong-host-key rejection, eight concurrent namespace
  clients and persisted remount.
- Namespace probes hold a read, mkdir or rename callback while sibling
  mkdir/create/write/rename/read/unlink workflows finish at default priority and
  priority 50. Queued condition waits are cancelled before the holder returns;
  queued descriptor reads survive parent rename; a queued truncate writer runs
  before a later reader observes EOF. An independently opened handle is closed
  during a held rename, and an unrelated release callback must still complete.
  Graceful stop preserves the active callback and queued reader until explicit
  release, then drains safely. Healthy serialized closes wait for their flush;
  supplied flush errors propagate. After interrupted I/O, close defers a
  deliberately stalled flush, returns `EAGAIN` with the fd demonstrably closed,
  and the flush executes and completes later in cleanup. The portable scheduler's FIFO/cancellation,
  atomic reservation, alias fallback and resource bounds also run on the host
  and QNX.
- The live workflow executes ELF binaries through SSHFS, changes laptop-side
  source/build output without target deployment copying, pauses SFTP, interrupts
  a reader, queries independent control, force-stops and remounts.

Reproduction on a prepared native target uses `scripts/run-conformance.sh` modes
`--local`, `--full`, `--stall`, `--saturation`, `--namespace`, `--parity`, `--random`,
`--readonly-sshfs`, `--writable-sshfs` and `--s3fs`. The SFTP fixture profiles and the
S3 fixture share a port and must run separately.
The live-share lab also uses that isolated port and must not overlap them.

`make check` runs host callbacks under address/undefined sanitizers and tests the
SDK-tool crash supervisor. It is not a filesystem mount test. Source/package
verification compiles locked upstream examples using installed pkg-config flags.

## Cancelled-waiter admission regression

The original saturation gate checked replies, then released the held callback.
It missed workers still blocked on the per-file operation mutex. The stronger
regression failed against the pre-fix ARM server: 32 cancelled clients returned,
but an unrelated open still failed with `EAGAIN` while the callback stayed held.
Both the read-lock and connect/open paths reproduced this admission exhaustion.
The `cancelled-waiters-before-*-arm.txt` files preserve those expected failures.

The updated read and open variants run on both architectures. While the original
callback remains held, all clients return their expected timeout/signal errors,
an unrelated file works at default priority and priority 50, and `pidin` shows
no stranded mutex waiters. No extra held read callback is entered. See
`cancelled-waiters-arm.txt` and `cancelled-waiters-x86.txt`.

This reclaims cancelled requests waiting for an operation lock. Requests already
executing foreign callbacks retain their slots, locks and buffers until those
callbacks return. Many independently stalled callbacks can still exhaust the
finite budget. This is not a claim of unlimited availability under arbitrary
filesystem failures or unlimited progress when shared backing dependencies are stalled.

## Honest limits

Functional deadlines are assertions on the QNX monotonic clock in controlled
QEMU scenarios. The separately scoped [small-file measurements](measurement.md)
report single-run elapsed times; no hardware latency guarantees or safety
certification are claimed. Cancellation does not roll back side effects
or stop arbitrary foreign code.

A few local runs encountered SSH handshake setup timeouts before their next
native command began. Connection setup allowance was raised independently of
filesystem deadlines; missing gates were run separately. Historical failures
remain in the private development record.

Independent-person builds, real-world adoption and upstream acceptance must be
reported only when an outside participant actually provides them. Public CI
host checks and another container do not substitute for those outcomes.

## Reproduce the recording

With the optional live lab prepared and an idle ARM mount, run
`scripts/record-demo.py build/demo/live.cast -- python3 scripts/demo-live.py`
from the host, setting `QFUSE_DOCKER_CONTEXT` and `QFUSE_ARCH` as needed.
The recording captures actual command output, edits only the generated example,
restores its source afterward, and restores SFTP if the demo exits while paused.
`docs/proof/live-current.txt` is the captured successful transcript.

The optional `scripts/render-demo.py` uses Pillow and ffmpeg to make a captioned
MP4. Supply `--font` for a local monospace font on Linux. It labels deliberately
slowed playback; the video is a functional demonstration, not a benchmark.

The current ARM 5,000-file transcript includes native cp and diff. An x86 rerun
under nested host emulation was manually stopped to free the target for final
checks; its partial copy is not counted as a passed run. Historical transport or
SDK-tool crashes are not silently treated as native test passes.

Public host CI has passed. The [upstream recipe PR](https://github.com/qnx-ports/build-files/pull/334)
is open, and [independent reproduction](https://github.com/gowtham0992/qfuse/issues/1)
is requested. Neither an open PR nor the author's own extra userland build is
an accepted contribution or an independent user result.

## Current source and native package

`core-builds.json` records the core source hashes of the current native builds.
`namespace-arm.txt` and `namespace-x86.txt` cover scoped transactions, cancellation,
cleanup independence, writer ordering, graceful shutdown and close/flush error
handling. The `namespace-before`, `namespace-cleanup-before`, `serial-close-before`
and `interrupted-close-before` records are expected negative controls on earlier
builds. Historical walkthroughs and clone records retain their original scope.

`native-sdk-build.txt` summarizes conventional QNX make build/staging, installed
pkg-config checks, header-only installation and safe uninstall. The
`native-sdk-runtime-*` records run the named 51-case oracle using unchanged
passthrough linked from that installed native package, on each QEMU guest.
The proposed upstream SDK workflow is a compile/package job; it is not a claim
that public GitHub CI has booted QNX or that a maintainer has approved the job.

The native recipe has four host regressions for recursive staging configuration.
They model SDK defaults overriding exported variables and verify environment and
command-line staging, the private default, and rejection of an SDK destination.
The regression failed on the old recipe; the SDK dry run also checks all six
binary install destinations.

A clean checkout of the published staging fix and upstream fork recipe also
built and verified both architectures in Ubuntu 24.04, with every output in the
private staging root and no QFuse products under the SDK. This remains the
author's own SDK, not independent-user reproduction. One earlier attempt failed
in the host emulator and is not counted as a successful build.

## Guest payload hygiene

`scripts/deploy-completion-tests.sh` names the current applications and native
probes. `exec-probe` is a maintained helper built from `tests/exec_probe.c` and
loaded through the mount by `tests/test_lifecycle.c`; it is not an obsolete
control binary. Optional bindfs and its probe come from the bindfs recipe.

Historical `second-*`, clone/package-check copies and pre-fix control binaries
have been removed from the guests. Repeating an optional clean-clone or package
check requires explicitly deploying its freshly built outputs; the current suite
does not rely on historical binaries being left on the target. Historical
transcripts retain their recorded scope. The licensed SDK, private runtime and
current build outputs remain in the owner's private environment.

## Current engineering update

The current core was rebuilt from private source snapshots for both architectures;
[core-builds.json](../proof/core-builds.json) identifies the 15 matching core files,
and every deployed target file was checksum-matched to that build before testing.
The earlier SMP transcripts above retain their historical scope. Runs on the
current core, each guest tested while the other was idle:

- Complete native suites on [ARM](../proof/current-native-arm.txt) and
  [x86](../proof/current-native-x86.txt): all 51 cases, the 5,000-file
  copy/diff, the limits and open edge-case test, stall, namespace and
  saturation gates, with scheduling-gap figures.
- [Limits, open edge cases and handle-free metadata opens](../proof/limits.txt)
  and [close gates](../proof/bounded-close.txt) on both architectures.
- [Interleaved SSHFS measurement](../proof/stat-measurement.txt) of the previous
  and current builds.
- [SSHFS read-only and writable checks](../proof/current-sshfs.txt) on both
  architectures, including the wrong-host-key rejection and eight concurrent
  namespace clients.
- [Rebuilt bindfs](../proof/current-bindfs.txt) on x86 with the current library.
- [Release-before-removal, restart, real-time and exFAT gates](../proof/new-gates.txt)
  on both architectures, and the [exFAT interchange with macOS](../proof/exfat-macos-roundtrip.txt)
  on ARM. These are described in the last four sections of this page.
- The [terminal recording](../proof/demo-current.txt) behind the narrated video:
  a supervised SSHFS mount killed and restarted, a paused server, the exFAT
  exchange with macOS and the real-time table, on ARM.

Not repeated on the current core, and therefore scoped to earlier core
revisions (`096aa6d` and before): the [optional enforcing service
profile](security.md), the 2026-11-07 [listing measurements](measurement.md) and
the live-share walkthrough. The `improved-*` transcripts in `docs/proof` are
those earlier runs. The [native recipe/package check](../proof/native-recipe-current.txt)
was rerun on the current core.

The new close-pressure regression failed against the previous server: after
admission became available, a healthy close returned EAGAIN. It now waits for
admission/path/operation ownership and succeeds. Same-file or conflicting-path
close waits and actual flush errors are checked separately. An interrupted
handle still defers cleanup; descriptor numbers must not be retried.

Directory metadata tests compare native stat extras with explicit lstat,
including virtual device/inode, mode, owner/group, links, size and timestamp.
They verify partial-hint fallback, malformed null-stat rejection, mirrored-root
listing and stripping extras when a root-primed snapshot is read without search
permission. These tests run on both architectures.

Earlier combined runs retained failures: x86 timed interruption/isolation and
ARM saturation deadlines failed while multiple guests/workloads were active.
A later investigation reproduced them: the unchanged tests passed 144 of 144
runs with one guest active, failed once in 120 runs with both guests active,
and failed repeatedly once the emulator host was deliberately starved of CPU.
The deadline tests now carry a scheduling-gap probe (`tests/gap_probe.h`): a
priority-60 thread per guest CPU records how long a 1 ms sleep overran. Client
lateness tracked those overruns, which reached about half a second under
starvation and stayed under 40 ms on an idle host. The failures are therefore
attributed to the emulator not scheduling guest CPUs. See
[deadline-investigation.txt](../proof/deadline-investigation.txt) for counts
and limits. This does not establish availability under host oversubscription,
and no deadline was loosened: a late reply still fails, with the probe's
figures printed beside it.

## Limits and open edge cases

An outside review found that the node index only freed paths after unlink, so
after 8,192 distinct paths every new path failed with `ENFILE` until remount;
that a directory too large to carry per-entry metadata failed to list at all;
that a read-only open with `O_TRUNC` reached the truncate callback without
write access; and that creating a mode 0444 file for writing failed and left
the file behind. `test-limits` compares five open edge cases with the native
filesystem, lists one directory of 8,392 entries with metadata requested,
touches 8,392 distinct paths and then opens and creates new ones, and checks
that a descriptor held across that churn keeps its data and inode. Against the
previous server three of its five checks failed
([limits-before-arm.txt](../proof/limits-before-arm.txt)); all five pass on
both architectures now ([limits.txt](../proof/limits.txt)).

## Interrupted opens and launcher state

`test-cancel-open` holds the filesystem inside getattr, create or open, signals
the waiting client, releases the hold, and then requires that no file was
created after the client gave up, that the filesystem's handle was released,
and that graceful unmount succeeds. `test-launcher-stale` kills a managed
mount, points its state record at another live instance, and requires
`qfuse-mount start` to replace the record. Against the previous build the
create, open and launcher cases failed: a file appeared after the interrupt,
an orphaned descriptor kept the mount busy (`EBUSY`), and start refused the
stale record ([cancel-open-before-x86.txt](../proof/cancel-open-before-x86.txt)).
All pass on both architectures now ([limits.txt](../proof/limits.txt)).

## Metadata without a filesystem open

`test-limits` also runs the fixture with an open log and checks that `stat`,
`lstat`, `access` and `chmod` reach the filesystem's `open` callback zero times
while an ordinary read still opens. With the previous core the same check
logged five opens ([stat-open-before-x86.txt](../proof/stat-open-before-x86.txt)).
The complete native, SSHFS and bindfs runs above include this change.

## Bounded close

The close-admission change above introduced a defect that its own regression
did not cover. A close sent on behalf of a killed process cannot be unblocked,
so with admission full that process could not exit, and each such close kept a
receiver thread. `test-stall-load --close-exit` kills 40 clients that hold
healthy flush-capable descriptors while all 32 slots are occupied. Against the
previous server none exited within five seconds and a live close never
returned ([close-exit-before-arm.txt](../proof/close-exit-before-arm.txt)); a
shell probe on the same build saw a new open block for 22 seconds.

A close now waits at most one second in total for admission, its path lease
and the operation mutex, at most 16 closes wait for admission at once, and the
cancel monitor expires the deadline. On both architectures all 40 killed
clients are reaped about one second after `SIGKILL`, a new open still receives
`EAGAIN` while those closes are queued, and a live close under a persistent
stall returns `EAGAIN` after one second with the descriptor closed
([bounded-close.txt](../proof/bounded-close.txt)). Transient pressure still
queues: the close-pressure regression continues to pass.

## Release before removal

Porting the exFAT driver exposed a promise libfuse makes that QFuse did not
keep. A client's close returns before the filesystem's release callback has
run; an unlink or a replacing rename sent straight afterwards reached the
filesystem while it still held the file's handle. Passthrough and SSHFS
tolerate that. The exFAT driver aborts, as it is entitled to: libfuse never
does it.

`test-release-order` uses a fixture filesystem (`tests/order_fs.c`) that counts
such requests and can make every release take 20 ms. Three clients create,
close and unlink 60 files; a file is replaced by rename just after its close;
a file is unlinked while open; and an unlink is sent while its file's release
is queued behind a 400 ms one. Against the previous library the filesystem
counted 57 of the 60 removals as arriving for a file it still held, and three
of the four checks failed
([release-order-before-arm.txt](../proof/release-order-before-arm.txt)). All
four pass on both architectures now, with no such request
([new-gates.txt](../proof/new-gates.txt)).

## Restart after a crash

`test-restart` starts the hello filesystem with `qfuse-mount start --restart`,
kills it with `SIGKILL` twice, and requires the same path to be served again
by a new process each time, with `status` reporting the restart. It then
checks that a graceful stop and a forced stop are both final, and that a mount
started without `--restart` stays down when killed. The previous launcher
rejects the option. The first version passed on ARM and failed three of five
checks on the faster x86 guest, where a stop issued just after a restart found
the supervisor still holding the action lock
([restart-before-x86.txt](../proof/restart-before-x86.txt)); the launcher now
waits up to two seconds for an action in progress. Recovery took 101 ms on ARM
and 100 ms on x86 in the final runs, and up to 479 ms in earlier ARM runs
while the emulator host was busy ([new-gates.txt](../proof/new-gates.txt));
this is a functional figure, not a hardware one. Descriptors held on the dead
instance are not recovered.

A stateless filesystem can simply be started again. One that keeps state on a
disk should be checked first, so `--restart` takes `--check COMMAND`: the
supervisor runs the command before every restart and serves the mount again
only if it succeeds. Two more checks cover this: a passing command runs exactly
once before the restart, and a failing one leaves the mount down, with `status`
reporting the command's exit status and `stop` clearing the state. The previous
launcher rejects `--check`
([fuse-contract-before-arm.txt](../proof/fuse-contract-before-arm.txt)).

### exFAT killed while writing

`test-exfat-crash` mounts an exFAT volume with
`--restart --check "exfatfsck -p <volume>"`, using the checker from the same
upstream project, and kills the driver with `SIGKILL` three times while a
client is in the middle of writing a 192 KiB file. It does this twice: with a
client that calls `fsync` on every file, and with one that only writes and
closes. Each time the volume is checked and served again, every file completed
before a kill reads back byte for byte, a new file can be written, and after a
clean stop the volume passes a read-only check. The file being written at each
kill was left empty, or had no entry yet. Recovery, including the check, took at
most 385 ms on ARM and 458 ms on x86
([new-gates.txt](../proof/new-gates.txt)).

The same kills with no check before the restart also left a volume that passes
its check. So in this test the check found nothing to repair: this driver
writes a file's entry and the allocation bitmap whenever a file is closed or
synced, and that held up. The check is there for the cases a test does not
reach. After the run an image was copied to macOS, where `fsck_exfat` accepted
it ([exfat-crash-macos.txt](../proof/exfat-crash-macos.txt)).

What this does not show: a killed process is not a power failure. The system
kept running, so everything the driver had written reached the volume. Losing
power also involves the storage and its caches, and no physical medium was
tested.

## libfuse behaviour that filesystems rely on

`test-compat` uses a fixture filesystem (`tests/compat_fs.c`) that records what
it is given. It was written after an adversarial review of this project, done
with a second AI model, pointed at places where a reimplementation of libfuse
typically differs from the original; each point was checked against the code
before anything was changed. Six of its
seven checks failed on the previous library
([fuse-contract-before-arm.txt](../proof/fuse-contract-before-arm.txt)) and all
pass now on both architectures:

- **One client call is completed in full.** A single 300,000-byte `write` and
  `read` used to return 65,536, the size of one message. They now return
  300,000, in callbacks of at most 64 KiB, as a native filesystem and Linux
  FUSE do. Appending writes and reads that reach the end of the file are
  covered.
- **`init` is told real values.** It used to receive an all-zero
  `fuse_conn_info`; it now gets protocol 7.38, `max_write` and `max_read` of
  64 KiB and `FUSE_CAP_READDIRPLUS`.
- **`readdir` is asked for attributes.** A filesystem that follows the FUSE 3
  convention and supplies attributes only when passed `FUSE_READDIR_PLUS` was
  never asked. It is asked now whenever the client requested attributes with
  the names.
- **Create without a `create` callback.** A filesystem with `mknod` and `open`
  only could not create files. QFuse now does what the Linux kernel does:
  `mknod`, then `open` without the creation flags.
- **rmdir after close and unlink.** When a file's release was still queued, its
  unlink hid the file inside the directory and an immediate `rmdir` failed with
  `ENOTEMPTY`. `rmdir` now waits up to 100 ms for that release, like unlink.
- **direct_io with size 0** already worked and still does: a file that reports
  size 0 and sets `direct_io` is read to the end of its content.

- **Only `open`, `create` and `opendir` set the handle.** In libfuse,
  `readdir` and `releasedir` get a fresh `fuse_file_info` filled from the
  handle `opendir` returned, and the file callbacks get the kernel's
  per-request copy, so whatever another callback writes into `fi` is
  dropped. QFuse kept every change. SSHFS 3.7.7's directory cache, on by
  default, swaps `fi->fh` inside `readdir`, so on QFuse any directory listing
  on a plain `sshfs` mount crashed SSHFS in `releasedir`. It was found while
  packaging SSHFS for QNX's `apk` repository. `qfuse-mount sshfs` and every
  SSHFS test here turned that cache off, which is why nothing caught it.
  `tests/test_fi_scope.c` now checks every callback that takes a handle, and
  the read-only SSHFS suite runs once more with SSHFS's own defaults. Before
  the fix, 11 callbacks saw an overwritten handle and SSHFS died with
  `SIGSEGV` on both guests; after it, all pass
  ([fi-scope.txt](../proof/fi-scope.txt)).
- **The rest of `fuse_file_info`.** A review found three more details where
  libfuse and QFuse differed: `flush` must see `fi->flush` set, a handle
  whose `open` set `noflush` must not be flushed, and callbacks after `create`
  must not see `O_CREAT`, `O_EXCL`, `O_NOCTTY` or `O_TRUNC` (Linux strips them
  once the file is open). The same test now checks all three, through
  `create` and through `mknod` followed by `open`. Before the fix: flush saw
  the flag unset twice, a `noflush` handle was flushed, and two callbacks saw
  creation flags; after it, none ([fi-scope.txt](../proof/fi-scope.txt)).

`test-lifecycle` gained one more: after a program has been run from the mount
and has exited, an ordinary unmount used to fail with a general "busy". It now
fails with `ETXTBSY` while the system's memory manager still holds the image,
and the tools say so; it succeeds once that reference is dropped.

Two behaviours that the review raised turned out to be the same on Linux and are documented
rather than changed: names are matched exactly, so on case-insensitive exFAT
removing an open file through a different spelling reaches the driver, which
aborts on Linux as well ([linux-case-variant.txt](../proof/linux-case-variant.txt));
and releases run one at a time. See
[the supported profile](profile.md#behaviour-shared-with-linux-fuse).

## Second review: the server acts as root

A second adversarial review, with a security reviewer added and a rule that
every claim quote the line it relied on, found ten real defects. Eleven checks
were added; all fail on the previous build
([review-fixes-before-arm.txt](../proof/review-fixes-before-arm.txt)) and pass
on both architectures now ([new-gates.txt](../proof/new-gates.txt)):

- **Set-group-ID through `chmod`.** `test-modes` has an unprivileged user do
  the same thing on the native filesystem and through a passthrough mount, and
  compares the result. An owner who is not in a file's group asked for mode
  02755: natively the set-group-ID bit is dropped, through the mount it was
  granted, because the server passed on the mode the client asked for instead
  of the one QNX's `iofunc_chmod()` allowed. Now both give 0755. Creating a
  file with mode 06755 and `chmod 04755` on one's own file match the native
  result before and after; the server now adds set-ID bits to a new file only
  after it has been handed to its owner. The mount has always been `nosuid`.
- **The wrong reason for a refused unmount.** The count of handles held by
  the memory manager, added the day before, was never decreased on a normal
  close. After a program had been run once, an unmount with a client's file
  open was refused as "only a program is held" instead of "busy". Found by
  reading; `test-lifecycle` now holds a file open for five seconds after
  running a program and requires `EBUSY` throughout.
- **A reply buffer smaller than the count.** A client that asks for 131,072
  bytes into a 4,096-byte reply buffer was told it had read 131,072 and its
  file position moved that far. It is now told 4,096.
- **What `init` chooses.** A filesystem that lowers `max_write` and `max_read`
  to 16 KiB and declines readdir-plus was ignored; it now gets 16 KiB
  callbacks and is not asked for attributes.
- **Creation flags at `open`.** `O_CREAT`, `O_EXCL` and `O_TRUNC` reached the
  filesystem's `open`. They no longer do, and truncation arrives as its own
  callback, as on Linux.
- **Predictable hidden names.** The name given to a file removed while open
  contained the process id and a counter, so another client could occupy it.
  It now contains a random value chosen at start.
- **`rewinddir`** now shows files created since the directory was first read.
- **The wait for a release** no longer polls, and a client interrupted during
  it is let go at once: 22 ms after a signal sent at 20 ms, instead of at the
  end of the wait.
- **The supervisor.** A `stop` during a running check now ends the check and
  leaves no state; a filesystem that exits abnormally more than five times in
  a minute, or whose restart attempt fails, is left down with the reason shown
  by `status`.

`fuse_session_fd()` was also added, returning -1. With it, upstream SSHFS
needs no source change at all.

Raised in the same review and not changed, with the reason:

- "Internal mutexes lack priority inheritance": on QNX 8.0 `PTHREAD_PRIO_INHERIT`
  is the default mutex protocol.
- "One call can transfer 1 GiB while holding a slot": true, and the same is
  true of any long operation; the cap stays, and a transfer can be interrupted
  between 64 KiB pieces.
- "The check has no time limit": deliberate. A filesystem check on a large
  volume takes as long as it takes, and `stop` ends it.

## The patches against upstream's current code

The ports are pinned to releases. Before the three patches were offered
upstream, each was checked against the project's current branch
([upstream-current.txt](../proof/upstream-current.txt)):

- **exFAT** master built with the project's own autotools build for both
  architectures and passed `test-exfat` and `test-exfat-crash` on both guests.
  Offered as [relan/exfat#218](https://github.com/relan/exfat/pull/218).
- **SSHFS** master (3.7.7, about 500 changed lines in `sshfs.c` since the
  pinned 3.7.3) builds with no source change and passes the read-only and
  writable SFTP checks on both guests. `meson` was not run for the cross
  build. A one-line guard had first been offered as libfuse/sshfs#410; it was
  withdrawn when `fuse_session_fd()` made it unnecessary.
- **bindfs** master has the same `src/` as the pinned 1.18.4. A probe on the
  guest shows why the patch is needed: a directory opened with `O_RDONLY`
  alone fails `fchdir()` and the `*at()` calls with `ENOTDIR` on QNX 8.0.
  Offered as [mpartel/bindfs#187](https://github.com/mpartel/bindfs/pull/187),
  which adds the flag wherever it is defined rather than on QNX only; bindfs's
  own test suite on Linux gives the same result with and without it.

Both were merged by their maintainers on 22 November 2026, so the exFAT
driver's and bindfs's development branches now build for QNX 8.0 without a
patch. The pinned releases used here predate the merges.

## SSHFS security advisories

SSHFS 3.7.6 fixed two advisories published in 2026, and the port was pinned to
3.7.3 until 28 November 2026. Both apply on QNX:

- **CVE-2026-47187** (critical): an SFTP server returns symlink targets that
  leave the mount. On Linux the kernel resolves them on the client; on QNX a
  resource manager that answers with a symlink makes the client resolve the
  target in its own namespace, so the effect is the same.
- **CVE-2026-48711** (high): a mount source such as
  `[-oProxyCommand=CMD]:/path`, with a path-valued `sftp_server`, makes `ssh`
  run `CMD` on the client.

`tests/test_sshfs_symlinks.c` checks both against a real OpenSSH SFTP server.
The share holds three symlinks:

- one inside the share, which must keep working;
- one absolute and one `../`-relative, both pointing at a file the test writes
  on the QNX guest.

Since a review on 29 November it also holds a symlinked directory that
points out of the share, and a two-hop chain whose second link escapes, and
every version runs twice, with SSHFS's defaults and with `dir_cache=no`. A run
in which SSHFS cannot start fails rather than passes. The test then starts
SSHFS with the crafted source.

**With 3.7.3, on both guests and in both cache modes:**
- all four escapes read the QNX machine's own file (5 failures with the
  crafted source);
- the crafted source ran its command.

**With 3.7.7:**
- the escaping symlinks return `EPERM`, which is upstream's new default,
  `contain_symlinks`;
- the symlink inside the share still works;
- nothing runs.

The read-only and writable SSHFS suites pass unchanged on 3.7.7
([sshfs-advisories.txt](../proof/sshfs-advisories.txt)).

The optional QNX patch was rebased onto 3.7.7's new directory-listing code: 14
added lines, previously 11. Upstream's `contain_symlinks` rejects every
absolute symlink target, including harmless ones on a trusted server.
`-o no_contain_symlinks` turns it off for a server you control.

## Packaged and built on QNX itself

QNX publishes open-source software for its self-hosted systems as `apk` packages,
built from recipes in [qnx-ports/aports](https://github.com/qnx-ports/aports). Its
rules ask for a native build on both architectures and a `check()` that writes JUnit
XML. [`integration/aports/qfuse/APKBUILD`](../../integration/aports/qfuse/APKBUILD)
meets them, and was run on two QNX 8.0 self-hosted build systems, x86_64 and
aarch64, made with QNX's own `mkdistro`. On each system:

- `abuild -r` built `qfuse` and `qfuse-dev` with QNX's clang;
- its `check()` ran the callback core, writable core and path gate tests and wrote
  JUnit XML;
- `apk add qfuse qfuse-dev` installed them;
- libfuse's unmodified `hello.c` then compiled with `pkg-config fuse3` alone and
  mounted with the installed `qfuse-mount`, serving `Hello World!`.

Before this, `build-native.sh` required the SDK's `qcc` and `test-host.py` required
sanitizers, so neither ran on QNX itself
([aports-qfuse.txt](../proof/aports-qfuse.txt)). Both recipes are submitted, as [qnx-ports/aports#839](https://github.com/qnx-ports/aports/pull/839) and [#840](https://github.com/qnx-ports/aports/pull/840).
The build systems run in QEMU under emulation, not on hardware.

## Real-time foundation

`test-realtime` confines itself, a filesystem and four priority-10 clients to
one CPU, beside two identical threads, one at priority 60 and one at priority
10, that each ask to run every millisecond and record how late they do. The
filesystem (`tests/busy_fs.c`) uses 5 ms of processor time for every read, as
one that decompresses or decrypts would. There are four three-second phases: no
filesystem activity, clients reading continuously, the same with one callback
held inside the filesystem, and after the filesystem is killed.

QNX runs a resource manager's work at the priority of the client that asked
for it, and QFuse keeps that, so three things are checked:

1. Every callback ran at priority 10, the clients' priority.
2. The load is real: the priority-10 loop, which has to take turns with that
   work, is at least 1 ms later than when the system was quiet.
3. The priority-60 loop lost no turns and its median lateness in every phase
   is within 0.5 ms of the quiet phase.

All three pass on both architectures. In the final runs:

| Median lateness, µs | busy | one callback stalled |
| --- | ---: | ---: |
| ARM, priority 60 | 248 | 247 |
| ARM, priority 10 | 2,179 | 2,263 |
| x86, priority 60 | 226 | 224 |
| x86, priority 10 | 2,122 | 2,191 |

The loops use QNX high-resolution timers, so these figures are not rounded to
the 1 ms tick ([new-gates.txt](../proof/new-gates.txt)).

The test also runs both loops with no filesystem activity and after the
filesystem is killed, as the reference its verdicts compare with; those phases
involve no QFuse work and are not tabulated here. A loop that falls behind runs its
overdue turns as soon as it gets the processor, so one long delay produces
several late samples; that is why the verdict compares medians and why the
priority-60 loop is also required to complete every turn.

What this does and does not show: it is the QNX scheduler doing its job, with
QFuse not getting in its way by doing filesystem work at an elevated priority
or holding the CPU with interrupts or locks the loop needs. A client at a
higher priority would have its filesystem work run at that priority; the
designer chooses. The verdicts use medians because the guests are emulated:
the 99th percentile and maximum are printed but follow the host's scheduling
of the virtual CPU, as the
[deadline investigation](../proof/deadline-investigation.txt) showed. It is not
a worst-case latency measurement, and no hard-real-time claim is made. An
earlier version of this test used a filesystem that mostly waited for I/O; its
priority-10 loop was not delayed, so it showed no contrast and was replaced.

## Priority ceiling

`test-ceiling` asks the question the test above leaves open: what if the
client is more important than the control loop? A 1 kHz loop at priority 50
shares one CPU with the same processor-using filesystem and with a client at
priority 55 that asks for 5 ms of filesystem work, rests 2 ms and repeats.

1. Control, no ceiling: every callback ran at 55 and the priority-50 loop's
   median lateness rose by about 2 ms. This is QNX priority inheritance doing
   what it is designed to do.
2. With `QFUSE_MAX_PRIORITY=20`: every callback for the priority-55 client ran
   at 20, and the loop completed every turn with a median within 0.5 ms of its
   quiet value.
3. A priority-10 client's callbacks still ran at 10. The ceiling lowers; it
   never raises.
4. `qfuse-mount start --max-priority 20` gave the same result.

Median lateness of the priority-50 loop, microseconds:

| guest | priority-55 client, no ceiling | priority-55 client, ceiling 20 |
|---|---:|---:|
| ARM | 2,114 | 236 |
| x86 | 1,839 | 228 |

On the build before this change the same test fails verdicts 2 to 4: the
variable is ignored, the callbacks run at 55 and the loop's median is 2,360 µs
(ARM) and 2,801 µs (x86). Both runs, and the spike that decided the design,
are in [priority-ceiling.txt](../proof/priority-ceiling.txt). The same limits
as the test above apply: emulated guests, medians, no worst-case or
hard-real-time claim.

## Server-side deadline

`test-deadline` mounts a filesystem whose callbacks block for ever and makes
one plain POSIX call per process, with no `TimerTimeout()` and no signal.

1. Control, no deadline: a priority-40 `read()` is still waiting after 500 ms.
2. With `QFUSE_DEADLINE=30:50`: a priority-40 `read()` returns `ETIMEDOUT`
   after 53 ms (ARM) and 52 ms (x86).
3. So do `stat()` and `open()`, which stall in `getattr` and in `open`: 52 ms
   each on ARM, 51 and 52 ms on x86.
4. Priority 30 itself has the deadline; a priority-10 `read()` is left waiting.
5. With five callbacks stuck, a priority-40 open and read of another file
   succeeds, in 2 ms (ARM) and 4 ms (x86).
6. `qfuse-mount start --deadline 30:50` gives the same result (51 ms).
7. With CPU-bound threads at priority 20 on every CPU, above the server's own
   priority 10, a priority-40 `read()` still gets `ETIMEDOUT`, after 52 ms (ARM)
   and 72 ms (x86).

The verdict accepts 50 to 250 ms: never before the deadline, and up to four
more deadlines for the monitor thread and an emulated guest. On the previous
build, verdicts 2, 3, 4 and 6 fail because every call is still waiting.
[Both runs](../proof/deadline-and-events.txt).

Verdict 7 came from a regression run that failed once under heavy machine
load: the deadline was never applied, rather than applied late. The monitor
thread that answers stalled clients ran at the server's priority, 10, so any
thread busy above that on every CPU starved it, which is exactly when a
deadline matters. It now runs at the priority of the most important client it
is watching: the worker that receives a request raises it, since a starved
thread cannot raise itself, and the monitor lowers itself when no such client
is waiting. On the previous
build verdict 7 fails on both guests ("still waiting after 500 ms"); the same
monitor also handles clients whose own timeouts expire. [The runs](../proof/deadline-under-load.txt).

8. With `--max-priority 20` and `--deadline 30:400`, and priority-25 threads
   busy on every CPU, a priority-40 `read()` gets `ETIMEDOUT` after 403 ms
   (ARM) and 412 ms (x86). A review pointed out that the monitor used to stay
   under the ceiling, so load between the ceiling and the client starved it;
   on the previous build this verdict fails on both guests. The monitor now
   follows the client above the ceiling: it does no filesystem work, it only
   answers ([deadline-ceiling.txt](../proof/deadline-ceiling.txt)). That
   run left one case open, a request sent while the load already runs;
   item 9 closes it.

9. With the same options, the load can also already be running when a
   request is sent: a priority-40 `stat()` whose `getattr` stalls gets
   `ETIMEDOUT` after 402 ms on both guests. Workers now wait for requests at
   the deadline's priority, and QFuse's own handling of a request runs at the
   client's priority up to that level; only the filesystem's callbacks drop to
   the ceiling. On v0.9.1 the call is still waiting after 500 ms on both
   guests: the deadline can only be answered once a request has reached a
   callback or a wait, and at the ceiling it never got there.
10. A filesystem sent `SIGTERM` while a callback is stuck must leave the
    namespace at once. A new `stat()` on the mount gets `ENOENT` from the
    directory underneath after 1 ms; on v0.9.1 it waits, because the name was
    only detached after every worker, including the stuck one, had finished.
    [Both runs](../proof/round4-fixes.txt).

## Fourth review round

Each item below has a check that fails on the v0.9.1 build and passes on the
fixed one, on both guests ([round4-fixes.txt](../proof/round4-fixes.txt)).

- **`allow_other`.** It was accepted and not used: every local user could use
  a mount root had started, where Linux FUSE allows only the user that
  mounted it. `test-modes` mounts a passthrough without the option: a second
  user's `stat()` now gets `EACCES` (it succeeded on v0.9.1), root's works,
  and a mount with the option still serves everyone. `qfuse-mount sshfs`
  gained `--allow-other`.
- **Set-group-ID on create.** A user outside a set-group-ID directory's group
  creating a file with mode 06755 got `6755` through the mount; native QNX
  gives `4755`. Now `4755` on both.
- **Open-file limit.** An unprivileged user holding every handle also locked
  root out (997 handles, then root's open refused). The last 64 of the 1,024
  are now kept for root: the user is refused at 960 with `EMFILE`, and root
  still opens.
- **`fdatasync` and directories.** `fdatasync()` reached `fsync` with
  datasync 0, and `fsync()` of a directory never reached `fsyncdir`. Now one
  datasync call, one full call and one `fsyncdir` call, as in libfuse
  (`test-compat`).
- **Versioned symbols.** The installed `fuse.h` maps `fuse_new` and
  `fuse_loop_mt` to `fuse_new_30`, `fuse_loop_mt_32` or `fuse_loop_mt_312`
  depending on `FUSE_USE_VERSION`, and the library had none of them. A
  program built for 30, 32 or 312 did not link; all three now link and run
  (`test-abi-30`, `-32`, `-312`).
- **The packages, on both self-hosted systems.** The `sshfs` package did not
  depend on `glib`: installed on a system without it, `sshfs` could not load
  `libglib-2.0.so.0`. And `qfuse-mount sshfs` looked only for `qfuse-sshfs`,
  the SDK build's name, while the package installs `sshfs`, so the README's
  command failed after `apk add`. With the fixed recipes `glib` comes in with
  `sshfs`, and `qfuse-mount sshfs` mounts a folder served by the system's own
  sshd and reads from it; with the v0.9.1 ones neither works
  ([aports-qfuse.txt](../proof/aports-qfuse.txt), section 7).
- **Three fixes checked by reading only**, without a failing test.
  `qfuse-unmount` identifies a mount with an open that takes no filesystem
  handle and bounds the wait, so it no longer depends on the handle limit or
  on the filesystem's open callback; the regression's unmount checks pass
  with it. A hidden
  file whose removal fails no longer keeps its node for ever (showing it
  needs a build with a small node limit), and `qfuse-mount stop` lets go of
  the mount's lock before waiting for a supervisor that is about to restart,
  instead of making it time out (the window is a few milliseconds).
- **The ceiling test's timing claim.** It said the loop "misses no turn",
  but a loop that falls behind catches up in a burst, so counting turns
  cannot show a missed one. It now counts turns more than 1 ms late and
  compares them with the quiet phase.

The supplementary-group case added alongside passes on v0.9.1 too: QNX's
permission checks already see those groups. It stays as a parity check.

## Fifth review round

One code finding, with a check that fails on v0.9.2 and passes on the fixed
build on both guests ([round5-fixes.txt](../proof/round5-fixes.txt)).

- **Handles kept for root, through `openfd()`.** A mount allows 1,024 open
  handles and keeps the last 64 for root. `openfd()` makes a new handle from
  a descriptor that is already open, without an `open()`, and the reserve was
  not applied there. `test-limits` has three unprivileged processes call
  `openfd()` until refused: on v0.9.2 they reached 1,021 handles and root's
  `open()` then failed with `EMFILE`; now they stop at 957 and root's works.

The full regression after the fix is 242 PASS, 0 FAIL on each guest. On the
x86_64 guest the ceiling timing check first failed while other programs on
the host were using several cores, and passed five times running once the
host was quiet; all fifteen runs, with the host's load, are in the same
file. Its limits were not changed.

## System log

`test-events` starts a supervised mount with a ceiling, a deadline and a
check, runs a priority-40 read into the deadline, kills the filesystem with
`SIGKILL`, waits for the restart and stops the mount. `slog2info -b qfuse`
must then contain the mount line with its ceiling and deadline, the deadline
reply naming the client's process ID and priority, the kill, the check's
verdict, the restart with its duration, and the requested stop. All six are
present on both guests; the lines are in the same
[proof file](../proof/deadline-and-events.txt).

## Attribute cache

`test-cache` mounts the upstream passthrough example over a native directory,
so it can change a file behind the mount's back as well as through it.

1. Without the option, a file grown behind the mount is reported at its new
   size at once.
2. With `-o attr_timeout=2,entry_timeout=2`, the same change is not seen at
   once, which shows the cache is in use, and is seen after 2.3 s. So is a
   file removed behind the mount.
3. Every change made through the mount is seen at once: write, truncate,
   chmod, rename, unlink, create, mkdir and rmdir.
4. A name that did not exist is not remembered: created natively, it appears
   at once.

On the previous build the mount with these options is refused, so the test
fails at its first verdict. Seven verdicts pass on both guests; the runs and
the SSHFS measurement are in
[attribute-cache.txt](../proof/attribute-cache.txt). A getattr that overlaps a
change is never kept: one counter for the whole mount advances before and
after every changing callback, and a result is kept only if the counter did
not move while it was fetched.

## Random operations against the native filesystem

`test-random-ops` makes two empty directories on the guest's own filesystem.
One is used directly; the other through a QFuse mount of the upstream
passthrough example. A generator seeded with a number produces a list of
operations, and each one is run on both: 26 kinds, from `open` with twenty flag
combinations through `pwrite`, `ftruncate`, `dup`, `rename`, `symlink`,
`chown` and `utimensat`, on five names up to three directories deep, with paths
that end in `/` or `/.`, pass through `..`, or are too long. About one in
seven runs as user 1000 instead of root. The return value, errno, bytes read,
attributes and directory listings must be the same, and every 250 operations
the two trees are walked and compared name by name and byte by byte.

When the two differ, the test removes operations while a difference remains
and prints the shortest list it found, with both results for each step.

On the build before this test, seed 1 differs at operation 55 and is reduced
to two steps:

```text
    1  mkdir("d", 0750) as root  ->  0 errno 0
    2  unlink("d") as root
         natively:          -1 errno 1
         through the mount: -1 errno 21
```

Working through what it found changed QFuse in the ways below; each is now
part of a named case in `test-parity`, which runs the reduced sequence natively and
through the mount. Three were wrong results rather than wrong error codes:

- A `pwrite` of no bytes beyond the end of a file made other descriptors see
  the file as that long.
- A `write` of no bytes on an `O_APPEND` descriptor moved its position to the
  end, so the next `read` returned nothing.
- Renaming a directory onto a file that was open replaced the file instead of
  failing with `ENOTDIR`.

It also found a crash in a fix of its own before that fix was committed: the
filesystem process died on an open with `O_TRUNC` by an ordinary user. The
core dump pointed at the new code, which was removed; natively such an open
keeps the set-ID bits anyway.

The rest are listed in the [profile](profile.md#path-error-order-and-ownership-rules):
paths ending in `/` or `/.`, the order errors are reported in, rename through a
symlinked directory, ownership of new symlinks, and the sticky and set-ID bits.
On the previous build all 18 `test-parity` cases fail; on this build all 18
pass on both guests.

On this build, 60 seeds of 2,000 generated operations each (about 75,000
compared operations per guest, 478 whole-tree comparisons) gave no difference
on either guest, and the regression runs ten more seeds. Generated operations
whose descriptor slot is empty are not run and not counted.

The test checks itself with `--faulty`: the same passthrough source linked with
a `truncate` that leaves one byte when asked for a length that is 5 more than
a multiple of 13. QFuse is unchanged. The test must report it and reduce it;
it does, to two operations (create a file, truncate it).

What the comparison leaves out, and why, is at the top of
`tests/test_random_ops.c`: a file removed while open is hidden rather than
removed (the FUSE model), a directory removed while open is not kept alive, a
group change by a user who does not own the file is refused where QNX's
filesystem allows it, and when both sides refuse an ordinary user's rename,
rmdir or unlink, the reason named may differ. It runs one client at a time;
the concurrency tests are separate. The runs are in
[random-operations.txt](../proof/random-operations.txt).

## s3fs

`make s3fs` builds s3fs-fuse 1.97 and `test-s3fs` mounts a synthetic S3
service with it; the [porting guide](porting.md#optional-s3fs-port) lists what
it covers. Without `patches/s3fs-qnx.patch` the test fails one verdict: s3fs
aborts with "mutex lock failed" when it stops. With it, 13 verdicts pass on
both guests, and the service then confirms it holds the expected bytes and
that every request was correctly signed (5 more). With `QFUSE_DEADLINE=30:50`
a priority-40 `read()` of an object the service never answers for returned
`ETIMEDOUT` after 53 ms (ARM) and 51 ms (x86) while another object was read.
The runs are in [s3fs.txt](../proof/s3fs.txt).

Against a real S3 server, SeaweedFS 4.55 in its official container, the same test
with `QFUSE_S3_REAL_SERVER=1` passes its 11 verdicts on both guests (the deadline
check needs the synthetic service and is left out). SeaweedFS's own listing then
shows each object at its size, and the SHA-256 of `data.bin`, `big.bin` and `moved`
read straight from SeaweedFS matches the bytes the test wrote:
[s3fs-seaweedfs.txt](../proof/s3fs-seaweedfs.txt).

## exFAT kill campaign

`test-exfat-campaign` kills the exFAT driver 200 times, each time at a random
moment while a client runs a random mix of creates (half of them synced),
truncates, renames, removals, `mkdir` and `rmdir`. After each kill,
`exfatfsck -n` records whether the volume needs repair, `exfatfsck -p` repairs
it, a second `exfatfsck -n` must find no errors, and the remounted volume must
still hold every operation that had completed: each file with its exact bytes,
each directory, and nothing that was removed. The operation in progress at the
kill may have happened or not, and is resolved from what is found. A finding is
recorded with that operation, and the campaign goes on with a fresh volume.

It found three crash-ordering problems in the exFAT driver itself, all of which
`exfatfsck` 1.4.0 cannot repair or undo:

| Interrupted operation | What is left | Without the patch | With it |
| --- | --- | ---: | ---: |
| Shrinking a file | The entry records more data than its cluster chain holds; reading the file fails with `EIO` | 8 of 400 kills | 0 of 400 |
| Writing an entry for a new or grown file or directory | The entry points to a cluster the bitmap marks free | 2 of 400 | 0 of 400 |
| Rename | The file is under neither name | 1 of 400 | 2 of 400 |

The counts are from one 200-kill run per guest for each driver build, with the
same seed. `patches/exfat-crash-order.patch` reorders the writes for the first
two: the smaller size is recorded before the chain is cut, and the cluster bitmap
is written before any entry that uses it. A process that dies in between now
leaves clusters marked used that nothing refers to, which is harmless. The rename
is left alone: the driver erases the old entry before writing the new one, and
the reverse order would briefly leave two names sharing one file's clusters, so
that deleting either later would damage the other. It needs a design change in
the driver, not a reordering.

Under real Linux FUSE, with the same driver source and no QFuse involved, each
of the three can be produced every time by stopping the driver with gdb between
its two writes and killing it there; with the patch, the two it covers leave a
clean volume instead, including a file truncated to zero. In a random-kill loop
under Linux, an interrupted shrink also left the unrepairable error after 2 of
52 interrupted truncates, and an interrupted rename lost a file. So these are
properties of the driver, which QFuse runs unchanged. The two fixes are
offered upstream as two small commits on the driver's current master,
[relan/exfat#220](https://github.com/relan/exfat/pull/220), and the rename as an
issue, [relan/exfat#221](https://github.com/relan/exfat/issues/221).

The test checks itself with `--corrupt`, which changes one byte of a completed
file inside the image after the first kill: the campaign reports that file as
changed. It prints two verdicts, one for the volumes and one for the completed
operations, so that the known rename case fails its own line without hiding the
rest. With the patch, the volume verdict passes on both guests and the
operations verdict fails on ARM for the one rename. The runs, the Linux
reference and a QNX observation made along the way (a stopped client that stays
stopped after `SIGKILL`) are in
[exfat-campaign.txt](../proof/exfat-campaign.txt).

## exFAT

`test-exfat` formats a 32 MiB image on the target with the ported `mkexfatfs`,
mounts it through `qfuse-mount`, and checks reported size, a 300 KiB file
across clusters, rename, a Unicode name, case-insensitive lookup with the
original case preserved in listings, truncate, four concurrent client
processes creating, verifying and deleting files, everything again after a
clean stop and remount by a new driver process, and that a read-only mount
refuses writes. It passes on both architectures
([new-gates.txt](../proof/new-gates.txt)).

Interchange was checked by hand on ARM: macOS formatted an exFAT image and
wrote files to it; on QNX the image was attached with `devb-loopback` and
mounted from `/dev/lo0`; QNX read the Mac's files and wrote its own; back on
macOS, `fsck_exfat` reported the volume OK and the checksum of a 300 KB file
written on QNX matched ([exfat-macos-roundtrip.txt](../proof/exfat-macos-roundtrip.txt)).
No physical medium, Windows host or volume larger than 32 MiB was tested.
Killing the driver in the middle of a write is covered
[above](#exfat-killed-while-writing).
