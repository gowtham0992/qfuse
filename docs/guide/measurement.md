# SSHFS small-file measurements

## Attribute cache (2026-11-27)

The same 5,000-file tree and helper, on the ARM guest, with the launcher's
normal SSHFS profile and then with `--cache 5` (attributes kept for five
seconds unless changed through the mount). One run each, not an average.

| Run | `ls -lR` SSHFS | Read loop SSHFS | `lstat` loop SSHFS | `lstat` loop native |
| --- | ---: | ---: | ---: | ---: |
| no cache | 23.21 s | 132.34 s | 40.87 s | 1.23 s |
| `--cache 5` | 22.12 s | 95.39 s | **16.17 s** | 1.16 s |

With the cache, 30,497 getattr calls were answered without asking the
filesystem and 10,104 were passed on: 75% fewer. The `lstat` loop is 2.5 times
faster and the read loop 28% faster. The first listing does not change beyond
run-to-run variation, because it already receives attributes with the
directory entries. Each loop still pays one round trip per file for the
file's own attributes: a five-second cache has expired by the time a
two-minute loop comes back to anything but the parent directories.

A first version emptied the cache whenever any file was closed, and measured
125.93 s for the read loop: no gain. Closing a handle that was opened
read-only cannot change an attribute, so it no longer empties the cache.
Raw output of all three runs: [attribute-cache.txt](../proof/attribute-cache.txt).

## Metadata opens without a filesystem handle (2026-11-19)

`stat`, `lstat`, `chmod`, `chown`, `utime` and `access` stopped calling the
filesystem's `open` and `release`, and an open stopped re-reading attributes
when no file operation intervened. Measured with the same helper, now with an
`lstat` phase added last, alternating the previous and current SSHFS
executables:

| Run | `ls -lR` SSHFS | Read loop SSHFS | `lstat` loop native | `lstat` loop SSHFS |
| --- | ---: | ---: | ---: | ---: |
| current | 24.64 s | 84.14 s | 1.25 s | **39.34 s** |
| previous | 23.29 s | 96.67 s | 1.27 s | 79.63 s |
| current | 23.85 s | 95.51 s | 1.26 s | **44.23 s** |
| previous | 24.06 s | 97.69 s | 1.22 s | 79.10 s |

`lstat` over SSHFS takes about half as long. Listing and reading did not change
beyond run-to-run noise. A diagnostic count explains the size of the gain: each
`lstat` of a file three directories below the mount root now makes four getattr
calls, one per parent directory for the search-permission check plus one for
the file, where it previously made eight callbacks. The parent lookups remain
because this profile disables attribute caching. Details, checksums of the two
executables and raw output: [stat-measurement.txt](../proof/stat-measurement.txt).

## Directory metadata batching (2026-11-07)

Author-run before/after samples measured a 5,000-file synthetic tree (10 directories,
500 files each, 97 deterministic bytes per file; 485,000 bytes total).

| Operation | Baseline native | Baseline SSHFS | Batched native | Batched SSHFS |
| --- | ---: | ---: | ---: | ---: |
| `ls -lR`, output discarded | 0.507 s | 91.834 s | 0.525 s | 22.982 s |
| Sequential verified read loop | 2.632 s | 95.400 s | 2.635 s | 92.180 s |

The directory-stat batching change made this listing about **4.0× faster**.
The read-loop difference is small and does not establish a read-speed gain.
Each column is one run, not an average. The initial 10× listing goal was not met.
The normal before/after runs used the same unchanged timing helper and two-guest
configuration, with the other guest idle. A separate preliminary run during
third-guest startup is excluded from this comparison.

The read loop opens every named file, checks all 97 bytes, checks EOF and closes
the descriptor. The native and remote data must match the published generator.
This is a small-file operation measurement, not large-file transfer throughput.
The listing phase ran first, followed by the read phase; native ran before SSHFS
within each phase.

## Environment and cache state

- Apple M4 Mac; Colima Linux ARM64 Docker host with four CPUs.
- QNX 8.0.0 aarch64le guest, four active Cortex-A57 vCPUs, 512 MiB RAM,
  native-host QEMU 8.2.2 with multi-threaded TCG.
- Native reference: newly generated files on the guest's QNX6 data filesystem.
- Server: native ARM64 Ubuntu 24.04 OpenSSH internal-SFTP container serving a
  read-only Mac bind-mounted synthetic folder. Host filesystem sharing is part
  of this setup's cost.
- Transport: QEMU user networking/guest forwarding through loopback and `nc`.
  There is no physical network, injected network delay, or CPU isolation.
- The normal QFuse launcher SSHFS profile disables directory cache/readahead and
  uses zero attribute/entry TTLs. No operating-system cache was flushed. Both
  fixtures had just been written; the SSHFS mount was fresh. Reads followed the
  listings, so this must not be described as a cold-cache benchmark.

The [timing helper](../../examples/measure_share.c) uses QNX
`CLOCK_MONOTONIC` around the native command or read loop. SSH connection setup,
fixture creation, mounting and cleanup are outside the timings. `ls` process
startup is inside the listing timing. The baseline predates directory-stat batching; the optimized run enables it
without positive cache TTLs or changed helper code.
The [machine-readable record](../proof/share-measurement.json) includes the source
hash, dataset and nanosecond results. The baseline core was reused from public revision `9c4e672`. The
[optimized record](../proof/share-measurement-optimized.json) identifies the
rebuilt batching implementation; its later optional service-UID authorization
change does not participate in this measurement.

## Interpretation

Metadata-heavy walks and many small-file opens still have substantial overhead
in this setup. This result does not support a fast build-tree traversal claim. Focused
file access and source portability remain the demonstrated use; real workload
suitability needs its own measurement. This single sample provides no average,
p95, hardware latency, real-network estimate, comparison with NFS, or evidence
about another server implementation.

## Why the listing improves

SSHFS already receives child attributes in SFTP READDIR replies. Its QNX patch
flags them as complete only when size, UID/GID, permissions and timestamps are
present and symlinks are not being followed. QFuse can then return native QNX
stat extras alongside directory names. It checks the current caller's directory
search permission before every response. Explicit stat/open still revalidate;
this is directory snapshot metadata, not a positive-TTL authorization cache.
Partial upstream passthrough hints remain ordinary names/type hints.

A separate listing-only diagnostic counted 442 SFTP messages (324 LSTAT,
23 OPENDIR, 72 READDIR, 23 CLOSE). Instrumentation was a private SSHFS copy,
not the binary timed above. The old full-workload debug trace recorded 95,432
messages over both listing and reading; these counts have different scopes and
must not be presented as a like-for-like reduction. A private backend diagnostic
measured about 45 ms of directory-entry metadata conversion for 5,000 entries,
so further optimizing that conversion is not supported by the profile. The
remaining listing overhead has not been fully attributed.

## Reproduce the workload

Use a prepared [local live-share lab](live-workflow.md). Generate a dedicated
subdirectory under `build/live-share` on the host, with the following contents:

```python
from pathlib import Path
root = Path("build/live-share/measure-5000")
root.mkdir(mode=0o755)  # use a new name; do not overwrite existing data
for d in range(10):
    folder = root / f"d{d:02d}"
    folder.mkdir(mode=0o755)
    for f in range(500):
        p = folder / f"file-{f:04d}.bin"
        p.write_bytes(bytes((i*37 + (d*500+f)*19) & 255 for i in range(97)))
        p.chmod(0o644)
```

Compile `examples/measure_share.c` with the matching SDK `qcc` target and stage
the resulting helper privately on QNX. For this run the selector was
`-Vgcc_ntoaarch64le -std=c11 -O1 -Wall -Wextra -Werror`. Mount the live share, then
run the helper with the absolute mounted fixture path, for example:

```sh
timeout 900 /data/qfuse/measure-share /data/qfuse-laptop/measure-5000
```

The helper creates and normally removes its own native reference tree, printing
its path before timing. On an interrupted run, stop the owned mount/processes
and remove only that identified reference tree. Finally stop the share and
remove the generated host fixture and staged measurement helper. Do not leave
ad-hoc binaries on a shared verification target.
