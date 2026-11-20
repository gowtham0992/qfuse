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
`--local`, `--full`, `--stall`, `--saturation`, `--namespace`, `--readonly-sshfs` and
`--writable-sshfs`. The SFTP fixture profiles share a port and must run separately.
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
[core-builds.json](../proof/core-builds.json) identifies the 14 matching core files,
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
waits up to two seconds for an action in progress. Recovery took 97 ms on ARM and 84 ms on x86 in the final runs, and up to
479 ms in earlier ARM runs while the emulator host was busy
([new-gates.txt](../proof/new-gates.txt)); this is a functional figure, not a
hardware one. Descriptors held on the dead instance are not recovered.

## Real-time foundation

`test-realtime` confines itself, a filesystem and six priority-10 clients to
one CPU, beside a thread at priority 60 that sleeps for 1 ms in a loop, and
records how late each wake-up is in four three-second phases: no filesystem
activity, clients reading and listing continuously, the same with one callback
held inside the filesystem, and after the filesystem is killed. QFuse serves
each request at its client's priority, so the filesystem's work should never
run ahead of the priority-60 thread.

The check passes when the clients completed real work in the busy and stalled
phases, the loop lost no wake-ups, and its median lateness in every phase is
within 0.5 ms of the idle phase. It passes on both architectures. In the final
runs the priority-60 medians for the four phases were 0.92, 0.67, 0.67 and
0.81 ms on ARM and 1.07, 1.02, 1.02 and 1.06 ms on x86, about one clock tick,
while the clients completed between 1,063 and 1,413 operations per phase
([new-gates.txt](../proof/new-gates.txt)).

What this does and does not show: it is the QNX scheduler doing its job, with
QFuse not getting in its way by doing filesystem work at an elevated priority
or holding the CPU with interrupts or locks the loop needs. The verdict uses
medians because the guests are emulated: the 99th percentile and maximum are
printed but follow the host's scheduling of the virtual CPU, as the
[deadline investigation](../proof/deadline-investigation.txt) showed. It is not
a worst-case latency measurement, and no hard-real-time claim is made. A
second loop at priority 10 is printed for contrast only; the clients are
mostly waiting for replies, so it is not always delayed.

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
No physical medium, Windows host or volume larger than 32 MiB was tested, and
behaviour after a crash or forced stop mid-write is whatever the driver
provides: a check may be needed.
