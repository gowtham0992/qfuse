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

A program executed from the mount keeps the file open through the QNX loader
for a moment after it exits, so a stop issued immediately afterwards can report
busy; it succeeds about a second later. This is the loader's reference, not a
leaked descriptor, and it also occurred with earlier builds.

Force first requests shutdown and then can kill the identified process group if
callbacks do not drain. It waits for process disappearance before reporting a
forced stop. Forced termination can leave backing cleanup or writes incomplete.
A changed instance is rejected rather than signalled using an unchecked PID.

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
