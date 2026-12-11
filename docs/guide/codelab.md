# Codelab: bring a Linux FUSE filesystem to QNX 8.0

**You will** take a filesystem written for Linux's FUSE API, the
[exFAT driver](https://github.com/relan/exfat), and run it on QNX 8.0 as a native
resource manager. You will add seven lines to its source. Then you will kill
it, watch QNX carry on, and have it restart itself.

**Time:** about 30 minutes, most of it compiling.
**You need:** your own activated QNX SDP 8.0 on a Linux x86_64 host, a QNX 8.0
target you can reach as root (a `mkqnximage` QEMU guest is enough). On the
host: `git`, `curl`, `python3`, `make`, `pkg-config` and `patch`.

The same eight steps apply to any filesystem that uses the high-level FUSE API
(`struct fuse_operations` and `fuse_main`). The last section is a checklist for
your own.

## 1. Why this works at all (2 min)

On Linux, a FUSE filesystem is a user process that receives file requests from
a kernel module through `/dev/fuse`. QNX never needed that module: on a
microkernel every filesystem is already a user process. A QNX *resource
manager* registers a path with `resmgr_attach()` and then receives `open`,
`read`, `write` and `stat` as messages straight from the client.

QFuse is a `libfuse3.a` that implements the FUSE API on top of that. The
filesystem's code keeps calling `fuse_main()` and filling in the same callback
table; underneath, QNX messages arrive instead of `/dev/fuse` packets.

```text
Linux:  application -> kernel VFS -> fuse.ko -> /dev/fuse -> libfuse -> your callbacks
QNX:    application -> message pass ------------------------> QFuse  -> your callbacks
```

## 2. Build and install QFuse (10 min)

First find out which processor your target has: run `uname -m` on it. A
laptop's QEMU guest is usually `x86_64`; use `aarch64le` for an ARM target.
Then, on the host, get QFuse and build it:

<!-- run: host -->
```sh
git clone https://github.com/gowtham0992/qfuse.git && cd qfuse
export QNX_SDP_ROOT="${QNX_SDP_ROOT:-$HOME/qnx800}"   # where your SDP is installed
source "$QNX_SDP_ROOT/qnxsdp-env.sh"
command -v qcc pkg-config patch python3 make curl     # all six must print a path
export QFUSE_ARCH=x86_64                              # or aarch64le, to match the target
export QFUSE_REPO="$PWD"
make install
source scripts/target-config.sh
echo "$QFUSE_INSTALL_PREFIX"
```

`make install` builds the library, the tools and the project's test programs,
which takes a minute or two. The install prefix now holds `lib/libfuse3.a`, the
FUSE headers, a `fuse3.pc` file for pkg-config, and the target tools
`bin/qfuse-mount` and `bin/qfuse-unmount`. Nothing is written into your SDP.

## 3. Take inventory before you compile (3 min)

Fetch the driver and look at what it asks of FUSE:

<!-- run: host -->
```sh
python3 scripts/fetch-exfat.py
rm -rf /tmp/exfat && mkdir -p /tmp/exfat && tar -xzf .cache/exfat-1.4.0.tar.gz -C /tmp/exfat --strip-components=1
python3 scripts/port-audit.py /tmp/exfat
cd /tmp/exfat
```

`port-audit.py` reads the source and compares it with what QFuse provides. For
this driver it reports the high-level API, all 22 callbacks called, every
libfuse function provided, the `-s` switch, and one file that stops on an
unknown platform: `libexfat/platform.h`. That last line is the whole port, as
step 4 shows. To see the same things by hand:

<!-- run: host -->
```sh
sed -n '/^static struct fuse_operations/,/^};/p' fuse/main.c
grep -n 'fuse_main\|"-s"' fuse/main.c
```

You are checking three things against the [supported profile](profile.md):

| Question | exFAT driver | Result |
| --- | --- | --- |
| High-level API (`fuse_operations`, `fuse_main`)? Low-level `fuse_lowlevel_ops` is not supported. | High-level | Fine |
| Which callbacks? | getattr, readdir, open, create, read, write, truncate, unlink, rmdir, mkdir, mknod, rename, utimens, chmod, chown, statfs, flush, fsync | All in the profile. `mknod` is only used for a filesystem that has no `create`; this one has both |
| Which mount options? | `allow_other`, `default_permissions`, `fsname=`, `ro`, and `-s` | All accepted. The driver adds `allow_other` itself, so every user can use the card, as on Linux; without it, only root, which mounts it, could |

`-s` matters. This driver is not thread-safe and asks FUSE for single-threaded
operation. QFuse honours that by serializing its callbacks, so you do not need
to add locking to code you did not write.

## 4. Compile, and meet the one real problem (5 min)

The driver normally generates a `config.h` with autoconf. Three definitions are
all it contains that matter here:

<!-- run: host -->
```sh
cat > libexfat/config.h <<'EOF'
#define PACKAGE "exfat"
#define VERSION "1.4.0"
#define FUSE_USE_VERSION 30
EOF
export PKG_CONFIG_LIBDIR=$QFUSE_INSTALL_PREFIX/lib/pkgconfig
unset PKG_CONFIG_SYSROOT_DIR        # a sysroot setting would be prefixed to the paths
qcc -Vgcc_nto$QFUSE_ARCH -std=gnu99 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -Ilibexfat \
    $(pkg-config --cflags fuse3) libexfat/*.c fuse/main.c $(pkg-config --libs fuse3) \
    -o mount.exfat-fuse
```

It stops here:

<!-- run: error -->
```text
libexfat/platform.h:70:2: error: #error Unknown platform
```

That is the entire port. The driver needs to know the byte order and how to
swap bytes, and has a branch per operating system. Add one for QNX, just above
the `#else`:

<!-- run: file: libexfat/platform.h -->
```c
#elif defined(__QNXNTO__)

#define exfat_bswap16(x) __builtin_bswap16(x)
#define exfat_bswap32(x) __builtin_bswap32(x)
#define exfat_bswap64(x) __builtin_bswap64(x)
#define EXFAT_BYTE_ORDER __BYTE_ORDER__
#define EXFAT_LITTLE_ENDIAN __ORDER_LITTLE_ENDIAN__
#define EXFAT_BIG_ENDIAN __ORDER_BIG_ENDIAN__
```

Or apply the same change from this repository, then compile again, and build
the formatter and the checker while you are there (they do not use FUSE at
all). This exact change was later
[merged into the driver](https://github.com/relan/exfat/pull/218), so a
checkout of its current development branch needs no patch; the 1.4.0 release
used here predates it.

<!-- run: host -->
```sh
patch -p1 < "$QFUSE_REPO/patches/exfat-qnx.patch"
qcc -Vgcc_nto$QFUSE_ARCH -std=gnu99 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -Ilibexfat \
    $(pkg-config --cflags fuse3) libexfat/*.c fuse/main.c $(pkg-config --libs fuse3) \
    -o mount.exfat-fuse
qcc -Vgcc_nto$QFUSE_ARCH -std=gnu99 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -Ilibexfat \
    libexfat/*.c mkfs/*.c -o mkexfatfs
qcc -Vgcc_nto$QFUSE_ARCH -std=gnu99 -D_QNX_SOURCE -D_FILE_OFFSET_BITS=64 -Ilibexfat \
    libexfat/*.c fsck/main.c -o exfatfsck
```

Not one line of the driver's FUSE code changed. `make exfat` in this repository
does all of step 3 and 4 for you, from a hash-checked download.

## 5. Mount it on QNX (3 min)

Copy the three programs and the launcher to a directory on the target. From
`/tmp/exfat` on the host, with `TARGET` set to however you reach your target as
root (for example `root@192.168.1.50`, or a host alias from your SSH
configuration):

<!-- run: host -->
```sh
TARGET=root@<address of your target>
ssh "$TARGET" mkdir -p /data/qfuse
scp mount.exfat-fuse mkexfatfs exfatfsck "$QFUSE_INSTALL_PREFIX/bin/qfuse-mount" "$TARGET":/data/qfuse/
```

Then, in a root shell on QNX:

<!-- run: qnx -->
```sh
cd /data/qfuse
dd if=/dev/zero of=card.img bs=1024k count=32
./mkexfatfs -n CARD card.img
mkdir -p /data/card
./qfuse-mount start /data/card -- /data/qfuse/mount.exfat-fuse /data/qfuse/card.img /data/card
echo "exFAT on QNX" > "/data/card/Hello from QNX.txt"
ls -l /data/card
df -h /data/card
```

`qfuse-mount start` runs the filesystem in the background and returns once the
path is actually being served. To use a block device instead of a file, QNX's
own loopback driver gives you one: `devb-loopback loopback fd=/data/qfuse/card.img &`
creates `/dev/lo0`, and you mount `/dev/lo0` in place of `card.img`.

## 6. Look at what you made (2 min)

<!-- run: qnx -->
```sh
pidin -p mount.exfat-fuse
./qfuse-mount status /data/card
```

It is one ordinary process with a handful of threads. No driver was loaded
into a kernel, and nothing else on the system changed. `status` answers over a
separate channel that does not go through the mounted folder, so it still works
when the filesystem itself is stuck.

## 7. Break it on purpose (3 min)

This is the part that would be a bad day on a monolithic kernel. A disk format
needs one more thing than a network filesystem does: after a crash the volume
should be checked before anyone writes to it again. So start the mount with a
supervisor and tell it what to run before each restart:

<!-- run: qnx -->
```sh
./qfuse-mount stop /data/card
./qfuse-mount start --restart --check "/data/qfuse/exfatfsck -p /data/qfuse/card.img" \
    /data/card -- /data/qfuse/mount.exfat-fuse /data/qfuse/card.img /data/card
./qfuse-mount status /data/card          # note the pid
slay -s KILL mount.exfat-fuse            # kill the driver
until ./qfuse-mount status /data/card 2>/dev/null | grep -q "restarted 1"; do sleep 1; done
./qfuse-mount status /data/card          # a new pid, "restarted 1 time(s)"
cat "/data/card/Hello from QNX.txt"      # served again, by the new process
```

The kernel removed the dead process's mount point and cleaned up after it. The
supervisor ran the check, and because it passed, started the filesystem again
at the same path. Had the check failed, the mount would have stayed down and
`status` would say why. Programs that had files open on the old instance get an
error and reopen; the rest of the target never noticed.

What survives a kill is what the driver had written to the volume. This
driver records a file's size and its clusters when the file is closed or
synced. In this repository's test the driver is killed three times in the
middle of a write, once with a client that syncs every file and once with one
that only writes and closes: every file that had been closed before a kill
reads back intact, the file being written at that moment is left empty, and
the volume passes its check afterwards. This is a killed process on a running
system; it says nothing about losing power, where the storage underneath
matters too.

One caveat about the driver you built in step 4: it is the release as
published. Killed at random points in the middle of writes, that driver can
leave a volume its own checker cannot repair (10 of 400 kills in this
repository's campaign, the same under Linux). `patches/exfat-crash-order.patch`,
offered upstream as [relan/exfat#220](https://github.com/relan/exfat/pull/220),
reorders its writes; with it the campaign found 0 of 400. Apply it before
step 4 if you will kill the driver while it writes. Killing it idle, as
above, is safe either way.

A filesystem that *hangs* is handled differently, and without killing anything:
a client can bound its own wait with a signal or QNX's `TimerTimeout()`, and
QFuse ends that wait even though the stuck callback has not returned.
`tests/test_stall.c` shows the exact calls.

## 8. Stop cleanly, and check the result elsewhere (2 min)

<!-- run: qnx -->
```sh
./qfuse-mount stop /data/card
```

A graceful stop lets the driver write its allocation bitmap and directory
entries. Copy `card.img` back to the host and let another exFAT implementation
judge it. On Linux, with the `exfatprogs` package:

<!-- run: host -->
```sh
scp "$TARGET":/data/qfuse/card.img .
fsck.exfat -n card.img
sudo mount -o loop card.img /mnt && cat "/mnt/Hello from QNX.txt" && sudo umount /mnt
```

On a Mac the image attaches as a normal exFAT volume
(`hdiutil attach -imagekey diskimage-class=CRawDiskImage card.img`).

To clean up the target: `rm -rf /data/card /data/qfuse` (and
`slay devb-loopback` if you started it).

## Checklist for your own filesystem

1. **API level.** It must use the high-level API. Projects built on
   `fuse_lowlevel_ops` are out of scope. `python3 scripts/port-audit.py
   <source directory>` answers this and the next two points from the source.
2. **Callbacks and options.** Compare with the [supported profile](profile.md).
   Extended attributes, file locking, `ioctl`, `poll` and `copy_file_range`
   are not provided.
3. **What your `init` is told.** QFuse reports protocol 7.38, a 64 KiB
   `max_write` and `max_read`, and one capability, `FUSE_CAP_READDIRPLUS`.
   Client reads and writes larger than that are completed for you in 64 KiB
   callbacks. If your filesystem has `mknod` and `open` but no `create`, files
   are created that way, as the Linux kernel does.
4. **Compile with `pkg-config fuse3`** from the QFuse install prefix. Expect
   the errors to be about the operating system (byte order, `d_type` in
   directory entries, Linux-only headers), not about FUSE. For `d_type`, see the
   directory adapter in the [porting guide](porting.md).
5. **Start read-only.** Mount with `-o ro`, compare what QNX clients see with
   the backing data, then enable writes.
6. **Threading.** If the filesystem passes `-s`, callbacks are serialized. If
   it does not, callbacks on different files really do overlap.
7. **Test the unhappy paths:** a stalled callback, a killed process, a busy
   stop, a remount, and several clients at once. The native tests in `tests/`
   are templates. This port is why that last one is on the list: with four
   concurrent clients the exFAT driver aborted, because QFuse could ask it to
   delete a file a moment before telling it the file was closed. libfuse never
   does that. The fix went into QFuse, not the driver, and
   `tests/test_release_order.c` now holds every filesystem to the same rule.
   If the filesystem keeps state on a disk, add a check before restart and
   kill it mid-write, as `tests/test_exfat_crash.c` does.
8. **Keep the patch small and send it upstream.** Of the four ports in this
   repository, exFAT needed 7 added lines, bindfs 4, SSHFS none, and s3fs 15
   (an order-of-shutdown fix in its own code). The exFAT and bindfs patches
   were offered to their projects with a note of what was tested, and both
   were merged within a day.

## What this does not give you

QFuse is experimental: a tested subset of the API, root-managed mounts, verified
in QEMU on x86_64 and aarch64le only. It makes no safety or hard-real-time
claim, and a FUSE filesystem is not a replacement for a qualified QNX
filesystem in a production system. It is a way to get the tools you already
know onto a QNX target today.
