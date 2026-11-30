# Supported profile

QFuse provides source compatibility for a tested subset of high-level FUSE API
31 on QNX 8.0. The verified targets are x86_64 and aarch64le under QEMU. Physical
boards and independent developer reproduction require their own verification.

| Area | Supported behavior |
| --- | --- |
| Mounting | Root management; default root server or an explicitly kernel-authorized service UID, canonical absolute mount paths, one filesystem per process. Foreground execution, with optional background supervision through qfuse-mount. |
| Objects | Regular files, directories and symlinks. |
| Operations | getattr, readdir, open/create/read/write/truncate, unlink/mkdir/rmdir/rename, symlink/readlink, chmod/chown, utimens, statfs and supplied flush, fsync and fsyncdir callbacks (`fdatasync()` arrives as `fsync` with datasync set). `read_buf`, `write_buf` and `access` are not called: a filesystem with only `read_buf` or `write_buf` gets `ENOSYS`, which `scripts/port-audit.py` reports. A filesystem without `create` is given `mknod` and then `open`. |
| API versions | `FUSE_USE_VERSION` 30 to 316 of the high-level API link: the versioned `fuse_new_30` and `fuse_new_31`, `fuse_loop_mt_31`, `fuse_loop_mt_32` and `fuse_loop_mt_312`, and the `fuse_loop_cfg_*` functions libfuse 3.16 exports. QFuse sizes its own thread pool, so thread counts in a loop configuration are accepted and not used. |
| Negotiation | `init` is told protocol 7.38, `max_write` and `max_read` of 64 KiB and the one capability provided, `FUSE_CAP_READDIRPLUS`. A filesystem may lower the two sizes (not below 4 KiB) and clear the capability in `want`; both are honoured. `readdir` is passed `FUSE_READDIR_PLUS` when the client asked for attributes with the names and the filesystem wants it. `open` never sees `O_CREAT`, `O_EXCL`, `O_NOCTTY` or `O_TRUNC`; truncation is a separate `truncate` call. `fuse_session_fd()` returns -1: there is no FUSE device. `fuse_get_context()->umask` is 0, because QNX clients apply their umask before sending the request. |
| Handles | Read/write offsets, pread/pwrite, descriptor duplication, stable handles over supported rename/unlink/replacement and loader/pager references. A file is released before the filesystem is asked to remove or replace it. |
| Credentials | Kernel-authenticated caller UID/GID/PID and supplementary groups, parent search permissions and native owner/group/mode checks. As on Linux, only root (which mounts) may use a mount unless it was mounted with `-o allow_other`; root is always allowed, since QNX's own managers run as root, and a file already open is not checked again. Set-user-ID execution is disabled. The server acts as root, so `chmod` passes on only the mode the QNX permission rules grant the caller (an owner outside the file's group does not get the set-group-ID bit), and a new file gets its set-ID bits only after it belongs to the caller; in a set-group-ID directory, a caller outside the directory's group does not get the set-group-ID bit. |
| Execution | Native ELF loading through QNX's mmap helper. Actual passthrough and SSHFS execution are tested. |
| Failure | Client signal/timeouts, ordinary busy/idle unmount, explicit forced detach and process-level recovery, with optional restart of a filesystem process that dies and an optional check before each restart. |

## Resource and concurrency limits

The default profile admits 32 ordinary requests, retains at most 1,024 physical
OCBs including deferred cleanup (the last 64 only for root, so no other user can
lock root or `qfuse-unmount` out; an open refused at the limit gets `EMFILE`), indexes at most 8,192 namespace nodes, limits a
directory snapshot to 1 MiB and each read or write callback to 64 KiB. A
directory is read in one pass: the offsets a filesystem passes to `filler` are
ignored, and a directory whose entries exceed 1 MiB fails with `EOVERFLOW`. When the
node index is full, idle entries (no open, mapped or in-progress use) are
dropped, removed paths first and then the least recently added; without
`use_ino`, a dropped path receives a new inode number when it is next looked up,
so inode identity is stable only while a file is held open. A directory too large
for its snapshot to carry per-entry metadata is listed without that metadata and
clients fall back to individual `stat` calls. A client read or write larger
than 64 KiB is completed inside QFuse in several callbacks, so one call returns
the full count as it does on a native filesystem, up to 1 GiB per call; a
callback error after some data has moved is reported as the data moved.
Admission exhaustion returns `EAGAIN`. New opens fail when the physical
OCB budget is exhausted. The request pool can grow to 64 threads. Admitted
requests use at most 32 and queued closes at most 16, leaving receivers for
descriptor lifecycle and control messages.

Callbacks on different files may overlap. The tests demonstrate request
concurrency, callback overlap and clean four-CPU scheduling runs; no test asserts
simultaneous callback execution on distinct CPUs. Same-file I/O is serialized
by a priority-inheriting operation mutex, including open and stat on the same
file. Cancelled requests waiting for that mutex unwind and return their worker
and admission slot; a callback already running retains its resources until it
returns. A long listing (`ls -l`) of a directory containing a stalled file
can wait while it obtains that file's metadata, even though other files work.
Operation-mutex waiters use kernel timed waits with a 10 ms cancellation check;
the condition-variable namespace scheduler does not replace that separate retry.

`stat`, `lstat`, `chmod`, `chown`, `utime` and `access` do not call the
filesystem's `open` or `release`: they reach QFuse as opens that request no
access, or as permission-check opens, and need no filesystem handle. A
descriptor obtained that way cannot read, write or truncate (`EBADF`). An open
reads the file's attributes once, and again after taking the file's operation
lock only if some file operation completed in between. A `stat` reuses the
attributes its own open just read.

Namespace operations use bounded, queued path leases. Reads share a path;
mutations reserve their affected path, and rename reserves source and destination
atomically. Ancestor/descendant overlap counts as a conflict. Conflicting queued
leases preserve arrival order, so new readers cannot continually bypass an
already queued writer. Unrelated paths, including siblings in one directory,
can proceed concurrently. A queued directory rename behind a stalled read
also queues later requests beneath that directory until it can proceed or its
wait is cancelled; this is the tradeoff for preventing writer starvation.

Namespace waiters sleep on condition variables and are woken on release or
cancellation. A queued descriptor request revalidates its node path after a
rename. Directory reads reserve their subtree while building a snapshot; a
conflicting child mutation can therefore wait for a slow directory callback.
Noncanonical path spellings conservatively reserve the whole namespace. `-s`
preserves callback serialization while cancellation and administration remain
separate.

The namespace scheduler bounds active/queued leases at 64, with up to three
path keys of at most 4,096 bytes each; normal requests remain subject to the
32-request admission budget. Shared locks or transports inside a third-party
filesystem can still block otherwise independent callbacks.

Once a client has stopped waiting for an open, QFuse starts no further create,
open or truncate on its behalf; a handle the filesystem already opened or
created is released, and no descriptor is attached. A cancelled client wait does
not terminate the foreign callback. Private buffers,
SDK bindings and file handles remain owned until the operation unwinds. Writes
may have an uncertain outcome after cancellation. Callers must not blindly retry
side-effecting operations. Explicit flush/fsync errors are reported; deferred
release cannot report errors to a descriptor that has already closed.

With a supplied flush callback, an interrupted operation marks its open handle.
A later close defers that flush, returns `EAGAIN`, and leaves the descriptor
closed; do not retry its numeric fd. Deferred cleanup runs the pending flush
before final release, after retained operations have unwound. A handle without a
flush callback can close normally. Interruption history is shared by duplicate
handles and lasts for that open handle's lifetime.

Healthy closes queue for callback admission, their path lease and per-file
operation lock, including in multithreaded mode and under ordinary admission
pressure, and then report the actual flush result. That queue is bounded: a
close waits at most one second in total, and at most 16 closes wait for
admission at once. A close that exceeds either bound, is cancelled, or belongs
to an already interrupted handle defers its flush, returns `EAGAIN` and leaves
the descriptor closed. The bound exists because the kernel also closes
descriptors for a killed or exiting process, and that close cannot be unblocked;
without it a client could not exit while the filesystem stayed saturated. A
process holding several flush-capable descriptors on a saturated mount can
therefore take up to one second per descriptor to exit. Explicit fsync and
ordinary synchronous flush errors remain visible to callers; a deferred flush
cannot report an error to an already closed descriptor.

## Behaviour matched to QNX's own filesystem

A seeded random-operation test runs the same calls on a native directory and
through a mount and compares every result
([verification](verification.md#random-operations-against-the-native-filesystem)).
What it found and QFuse now matches:

- **A path ending in `/` or `/.` names a directory.** On a file it gives
  `ENOTDIR`; a final symlink is followed, even by `lstat`, `readlink`,
  `unlink`, `mkdir` and `rmdir`, so `rmdir("link/")` removes the directory the
  link names and `mkdir("link/")` creates it. Creating a file or symlink at
  `new/` gives `ENOTDIR` and at `new/.` gives `ENOENT`. `rmdir("dir/.")` gives
  `EINVAL`.
- **Errors come in the native order.** `EEXIST` and `ENOENT` are reported
  before a missing write permission on the directory, and opening an existing
  file with `O_CREAT` needs no write permission on its directory.
  `unlink` of a directory gives `EPERM`.
- **Rename.** A symlink among the destination's directories is followed. A
  directory moved into itself gives `EINVAL` whether or not the rest of the
  path exists. A directory over a file gives `ENOTDIR` and a file over a
  directory `EISDIR`, decided before an open destination is hidden.
- **Ownership and mode.** A new symlink belongs to the caller. A new file never
  has the sticky bit. A write or truncate by anyone but root clears the set-ID
  and sticky bits; opening with `O_TRUNC` does not. Only root gives a file away, and an owner can move a file
  only to a group the owner is in (`EACCES` otherwise).
- **Small things.** `fsync` of a directory succeeds. A write of no bytes
  changes nothing, including the size other descriptors see.

A directory removed while a descriptor to it is open is not kept alive:
natively the descriptor still answers `fstat` and `fchmod`, through a mount it
gets `ENOENT`. Files removed while open are kept, as described below.

When a rename, rmdir or unlink by an ordinary user is refused for more than
one reason at once (no write permission, the sticky rule, a directory that is
not empty), QFuse and QNX's filesystem can name a different one of them. The
cases the tests pin are listed in `tests/test_parity.c`.

Two native behaviours are deliberately not copied. In a sticky directory,
QNX's filesystem lets a user remove a symlink, or a file the user may write,
without write permission on the directory; QFuse still requires it. And QNX's own filesystem lets a
user who does not own a file change its group to one of the user's own groups.
QFuse lets only the owner do that.

## Behaviour shared with Linux FUSE

These are properties of the FUSE model that QFuse reproduces rather than
improves on. Each is the same with libfuse on Linux.

- **Names are matched exactly.** QFuse, like libfuse, tracks open files by the
  path the client used. On a case-insensitive filesystem such as exFAT, a file
  opened as `Photos/foo.txt` and removed as `PHOTOS/FOO.TXT` is not recognised
  as open, and the removal reaches the driver while it still holds the file.
  The exFAT driver aborts on that, on Linux and here
  ([linux-case-variant.txt](../proof/linux-case-variant.txt)); under
  `--restart` it is checked and served again. Use one spelling per file.
- **A file removed while its handle is still held is hidden, not removed.** It
  is renamed to `.qfuse-hidden.<random>.<n>` in the same directory (libfuse:
  `.fuse_hidden`) and removed after its release. The random part is chosen
  when the filesystem starts, so another client cannot occupy the name in
  advance. A directory cannot be removed
  while it contains one. Unlink and rmdir each wait up to 100 ms for a release
  that is already on its way before falling back to this; the wait ends as
  soon as the release completes or the client is interrupted.
- **Releases run one at a time.** A release callback that never returns holds
  up every later release; opens then fail once the 1,024-handle budget is used,
  and an ordinary stop waits. `stop --force`, or a supervised restart after a
  kill, recovers the mount.
- **A blocked callback is not signalled.** `fuse_interrupted()` reports that the
  client has gone; the callback thread is not interrupted, as with libfuse's
  default `nointr`. QFuse frees the client and its admission slot regardless.

## Boundaries

Low-level FUSE, ordinary unprivileged mounting, xattrs, advisory locking, generic ioctl/poll,
hard-link/device/FIFO creation, general writable mmap and transparent SSHFS
reconnect recovery are outside the supported profile. Linux FUSE caching and
configuration semantics are not generally emulated. Unknown mount options are
rejected. Supported compatibility options include `use_ino` (honor nonzero
callback inode numbers), `allow_other` (without it only root may use the
mount, as on Linux), `allow_root` (accepted; root is always allowed), and
`attr_timeout` and `entry_timeout`. Both default to zero: every
stat, open and path lookup asks the filesystem. They are mount options only:
values a filesystem writes into `fuse_config` in its `init` callback are not
used, so caching is on only when whoever mounts asks for it. A positive value, at most 3600
seconds, turns on QFuse's attribute cache for the shorter of the two; one left
out follows the other. Any operation through the mount that can change an
attribute (create, write, truncate, rename, unlink, mkdir, rmdir, chmod, chown,
utimens, fsync, and closing a handle that could write) discards everything the
cache holds, so only a change made behind the filesystem's back, on the SSH
server for example, can be seen late, and by no more than the timeout. Names
that do not exist are never remembered: `negative_timeout` must be zero.
Access times updated by reads are not tracked while the cache is on.

The verified SSHFS profile disables directory cache/readahead and uses synchronous
readdir. Complete, explicitly flagged FUSE directory attributes can accompany
native QNX directory entries as stat extras, avoiding a separate remote stat for
every listed child. This metadata belongs to the existing per-open directory
snapshot; explicit stat/open operations still refresh metadata. Every reply
checks the current caller's directory search permission before exposing extras.
Partial type/inode hints fall back to ordinary entries; malformed full-stat hints
are rejected. The passthrough example mirrors the backing namespace and does not
confine exports. Out-of-band backing-object replacement has no general identity
or race guarantee; the live build workflow uses immutable versioned executables
and atomically replaced relative symlinks.

Functional deadline assertions in QEMU are not hardware latency measurements,
performance evaluations, hard-real-time guarantees or safety certification. A
third-party filesystem must support concurrent callbacks for multithreaded use.
An uncooperative callback can delay graceful shutdown; explicit process killing
is the recovery boundary.

The filesystem implementation and SSHFS/SSH dependencies execute as the mount
owner, root in the default profile. Native caller-permission checks do not
sandbox that process. The optional [dedicated service profile](security.md)
uses an enforcing QNX policy and non-root UID. Its ARM QEMU verification covers
a real SSHFS mount and specific privilege denials; it is not a general
production policy or complete sandbox guarantee.
