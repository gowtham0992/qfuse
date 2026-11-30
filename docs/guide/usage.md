# Mount, inspect and stop

Run these tools on QNX as root, with their dependency libraries available.
Configure OpenSSH key authentication and a pinned server key before mounting.
Choose a dedicated data directory outside the management state directory.

```sh
qfuse-mount sshfs -F /root/.ssh/laptop_config developer@laptop:/build-output /data/laptop
qfuse-mount status /data/laptop
/data/laptop/hello
qfuse-mount stop /data/laptop
```

The convenience command defaults to read-only access. Add `--rw` only when you
intend remote writes and the SFTP server permits them. It uses the verified
SSHFS directory-cache/readahead settings.

As on Linux, a mount is for the user that mounted it, here root, unless it is
shared. For `qfuse-mount sshfs` add `--allow-other`; for any other filesystem
pass `-o allow_other` in its command. Without it, other users get `EACCES` at
the mount. Sharing an SSHFS or s3fs mount hands every local user the remote
session root opened, limited only by the remote files' permissions as they
appear on QNX, so share one only when that is what you want.

For another compatible foreground filesystem:

```sh
qfuse-mount start /data/example -- /path/to/filesystem -f /data/example
```

The launcher starts a new process group, captures a private log and waits for
native readiness. It stores kernel process/channel identity and an instance
nonce in `/data/qfuse/run`, mode 0700. `QFUSE_STATE_DIR` can select another trusted
native directory outside the mount. Use the same canonical absolute mount path
for later commands. Status and stop do not traverse the mounted folder.

Stop refuses live handles unless explicitly forced:

```sh
qfuse-mount stop --force /data/laptop
```

A program executed from the mount stays mapped by the system's memory manager
while it runs, and for a moment after it exits. A stop issued then is refused
with that specific reason ("only a program that was run from this mount is
still held") rather than a general "busy"; it succeeds about a second after
the program has exited. This is the memory manager's reference, not a leaked
descriptor.

Force first requests shutdown and then can kill the identified process group if
callbacks do not drain. It waits for process disappearance before reporting a
forced stop. Forced termination can leave backing cleanup or writes incomplete.
A changed instance is rejected rather than signalled using an unchecked PID.

A filesystem told to stop while one of its callbacks is stuck leaves the
namespace at once: new lookups reach the directory underneath, while the
process waits for the stuck callback or for `--force`. `qfuse-unmount`
identifies the mount without opening a filesystem handle, so the handle limit
and the filesystem's open callback do not stand in its way; if the mount does
not answer within five seconds it says so and suggests `qfuse-mount stop
--force`.

## Keep a filesystem's work below your real-time threads

QNX runs a resource manager's work at the priority of the client that asked
for it, and QFuse does the same by default. That is usually what you want, but
it means a high-priority thread that reads from a mount makes the filesystem's
code, which is third-party code written for Linux, run at that high priority
too. `--max-priority` sets a ceiling:

```sh
qfuse-mount start --max-priority 20 /data/card -- /data/qfuse/mount.exfat-fuse /dev/lo0 /data/card
qfuse-mount sshfs --max-priority 20 -F /root/.ssh/laptop_config developer@laptop:/build-output /data/laptop
```

Each request's callbacks then run at the client's priority or at the ceiling,
whichever is lower. A priority-10 client's work still runs at 10; a
priority-55 client's work runs at 20 and can no longer hold up a priority-50
thread. The option goes before `--restart`, and a restarted filesystem keeps
the same ceiling. A filesystem started without the launcher reads the same
value from the environment variable `QFUSE_MAX_PRIORITY`.

The cost falls on the high-priority client: its request is served at the
ceiling, so it waits behind anything that runs above the ceiling. Give such a
client a deadline (`TimerTimeout()`, or a signal) if it must not wait. The
ceiling covers the callbacks that answer requests; QFuse's own code around
them runs at the ceiling too, or up to the deadline's priority when a
`--deadline` is set (see below). The filesystem's own
background threads run at the priority the process was started with, lowered
to the ceiling if that was higher.

With a ceiling the mount's channel is created with `_NTO_CHF_FIXED_PRIORITY`.
Lowering a worker thread inside the callback is not enough: on a channel that
inherits, the next higher-priority sender raises it again
([measured](../proof/priority-ceiling.txt)).

## Give important clients a deadline they did not ask for

A QNX program can protect itself from a stuck filesystem with `TimerTimeout()`
or a signal. A program ported from Linux, or a shell command, just calls
`read()`, `stat()` or `open()` and waits for as long as the callback is stuck.
`--deadline PRIORITY:MILLISECONDS` puts the deadline on the server side:

```sh
qfuse-mount sshfs --deadline 30:50 -F /root/.ssh/laptop_config developer@laptop:/build-output /data/laptop
qfuse-mount start --max-priority 20 --deadline 30:50 /data/card -- /data/qfuse/mount.exfat-fuse /dev/lo0 /data/card
```

A request from a client at priority 30 or above is then answered with
`ETIMEDOUT` 50 ms after it arrived if the filesystem has not answered by
then. Clients below that priority wait as before. The filesystem's callback is
not interrupted, exactly as when a client unblocks itself: it finishes in its
own time and its late answer is discarded. A descriptor whose request timed
out should be closed and opened again. Without the launcher, set
`QFUSE_DEADLINE=30:50`.

The deadline is checked by a monitor thread that runs at the priority of the
most important client it is watching, so a busy system below that priority
does not delay it. It does so even above `--max-priority`: the monitor does
no filesystem work, it only sends `ETIMEDOUT`, so a ceiling does not let
threads between the ceiling and the client hold up the answer
([measured](../proof/deadline-ceiling.txt)).

With both options, workers wait for requests at the deadline's priority, and
QFuse's own handling of a request runs at the client's priority up to that
level; only the filesystem's callbacks drop to the ceiling. So a request sent
while threads above the ceiling already keep every CPU busy is still received
and answered at its deadline, and third-party code still never runs above the
ceiling ([measured](../proof/deadline-ceiling.txt)). The answer comes at the
deadline or a few milliseconds after it, not before. It is a bound on waiting
for this mount, not a hard-real-time guarantee.

## See what happened in the system log

QFuse writes its events to QNX's system logger, in a buffer set named `qfuse`:

```sh
slog2info -b qfuse
```

```text
qfuse.1363993  /data/card: mounted read-only; priority ceiling 20; deadline 50 ms for priority 30 and above (0 = none)
qfuse.1363992  /data/card: served by pid 1363993, supervised, with a check before each restart
qfuse.1363993  /data/card: deadline: client pid 1376278 at priority 40 got ETIMEDOUT after 51 ms (message type 0x101); the callback is still running
qfuse.1363992  /data/card: pid 1363993 was ended by signal 9
qfuse.1363992  /data/card: check before restart passed after 106 ms
qfuse.1363992  /data/card: served again by pid 1417238, 171 ms after the old process ended (restart 1)
qfuse.1363992  /data/card: pid 1417238 ended after a requested stop; not restarting
```

The filesystem process logs the mount, each deadline reply and each client
that stopped waiting, with the client's process ID and priority. The
supervisor logs every abnormal exit, the check's verdict and how long it took,
each restart with the time the path was away, and the reason whenever it
leaves a mount down. `libslog2` is loaded at run time, so a filesystem still
links with `-lfuse3` alone; on a target without `slogger2` the log is simply
absent.

## Spend fewer round trips on attributes

By default QFuse keeps no attributes: every `stat`, every `open` and every
directory on the way to a file asks the filesystem again. That is exact, and
over SSH it is slow. `--cache` keeps attributes for a number of seconds:

```sh
qfuse-mount sshfs --cache 5 -F /root/.ssh/laptop_config developer@laptop:/build-output /data/laptop
```

Any other filesystem takes the standard FUSE options instead, for example
`-o attr_timeout=5,entry_timeout=5` on its own command line.

Everything you change through the mount is visible at once, because any such
change empties the cache. What can be late, by at most the timeout, is a
change made on the other side: a file the laptop rebuilt, or one it deleted.
For a build folder that the laptop keeps writing, keep the timeout short or
leave the cache off. In the lab, with 5,000 small files over SSHFS, a 5 second
cache answered 75% of attribute requests itself, made a loop of `lstat` calls
2.5 times faster and a loop that opens and reads every file 28% faster; it
did not change the time of a first directory listing
([measurements](measurement.md)).

## Restart a filesystem that dies

A filesystem here is one ordinary process. If it crashes or is killed, the
kernel removes its mount point and nothing else on the target is affected; add
`--restart` and the launcher also brings it back:

```sh
qfuse-mount sshfs --restart -F /root/.ssh/laptop_config developer@laptop:/build-output /data/laptop
qfuse-mount start --restart /data/example -- /path/to/filesystem -f /data/example
```

A small supervisor process stays behind, waits for the filesystem process and
starts it again at the same path after an abnormal exit. `qfuse-mount status`
reports how many times that has happened. A requested stop, graceful or forced,
is final. So is a clean exit by the filesystem itself. The supervisor gives up
after more than five abnormal exits within a minute, so a filesystem that cannot
start does not loop forever.

A filesystem that died may have left its storage inconsistent. `--check` names
a command that the supervisor runs, with `sh`, before every restart; the mount
is served again only if it succeeds:

```sh
qfuse-mount start --restart --check "/data/qfuse/exfatfsck -p /dev/lo0" /data/card -- \
    /data/qfuse/mount.exfat-fuse /dev/lo0 /data/card
```

If the check fails, nothing is restarted. `qfuse-mount status` then reports
that the mount is down, the check's exit status and the file holding its
output, and `qfuse-mount stop` clears that state. While a check is running,
`status` reports a pending restart; `stop` ends the check and leaves nothing
behind. The supervisor also gives up, and `status` says why, when the
filesystem has exited abnormally more than five times within a minute or when
a restart attempt itself fails.

The check is run by `sh -c` as root, with the launcher's environment. Treat
its text like a root shell script: do not build it from device labels, file
names or anything else an unprivileged user or a removable medium controls.

`start`, `stop` and `status` wait up to two seconds for another action on the
same mount, such as a restart in progress, before reporting that one is under
way.

Descriptors that clients held on the old instance are not carried over: those
clients see errors and must open their files again. Paths opened after the
restart work normally. In the native test the path was served again about
0.1 s after `SIGKILL` on the emulated guests, and up to 0.5 s when their host
was busy; SSHFS additionally has to reconnect to its server.

The lower-level `qfuse-unmount` utility remains available for native detach with
mount identity checking. `-f` requests explicit forced detach. The library itself
uses foreground execution; the launcher supplies background lifecycle handling.

A QNX application can arm `TimerTimeout()` for SEND and REPLY waits. The native
probes exercise this API directly. Ordinary signal-based timeout utilities also
work for the tested stalled-request scenario. Client cancellation frees the wait;
the foreign operation and its buffers may remain live until it returns or the
filesystem process is killed.
