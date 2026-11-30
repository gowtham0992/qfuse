#!/usr/bin/env python3
"""Run the live lab for the narrated demo, printing each real command first.

Every line after a prompt is actual output. Scene titles match the narration
keys in examples/demo/narration.json. Requires a prepared live lab (`up`), the
exFAT port deployed to the target, and macOS on the host for the exFAT scene.
"""
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
ARCH = os.environ.get('QFUSE_ARCH', 'aarch64le')
if ARCH not in ('aarch64le', 'x86_64'): raise SystemExit('Unsupported architecture')
DOCKER = ['docker'] + (['--context', os.environ['QFUSE_DOCKER_CONTEXT']] if os.environ.get('QFUSE_DOCKER_CONTEXT') else [])
SDK = os.environ.get('QFUSE_SDK_CONTAINER', 'qfuse-dev')
MOUNT = '/data/qfuse-laptop'
WORK = ROOT/'build/demo'
CARD = WORK/'card.dmg'

def scene(s): print('\n=== ' + s + ' ===', flush=True)
def say(prompt, command): print(f'{prompt} $ {command}', flush=True)
def live(action):
    subprocess.run([sys.executable, str(ROOT/'scripts/live-workflow.py'), action, '--arch', ARCH], check=True)
def sdk(arguments, **kw):
    return subprocess.run(DOCKER+['exec', '-e', 'QEMU_CPU=Nehalem', '-e', 'QFUSE_ARCH='+ARCH, SDK]+arguments, check=True, **kw)
def target(command, shown=None, quiet=False):
    if not quiet: say('QNX', shown or command)
    sdk(['bash', '/workspace/scripts/target-exec.sh', command],
        **({'stdout': subprocess.DEVNULL, 'stderr': subprocess.DEVNULL} if quiet else {}))
def mac(shown, command, quiet=False):
    """Run a host command; hdiutil's deprecation notices on stderr are not shown."""
    if not quiet: say('Mac', shown)
    return subprocess.run(command, shell=True, check=True, text=True, cwd=WORK, stderr=subprocess.DEVNULL,
                          stdout=subprocess.PIPE if quiet else None).stdout
def cleanup():
    quiet = {'stdout': subprocess.DEVNULL, 'stderr': subprocess.DEVNULL}
    subprocess.run([sys.executable, str(ROOT/'scripts/live-workflow.py'), 'stop', '--arch', ARCH], **quiet)
    subprocess.run(DOCKER+['exec', '-e', 'QFUSE_ARCH='+ARCH, SDK, 'bash', '/workspace/scripts/target-exec.sh',
        '/data/qfuse/qfuse-mount stop --force /data/card; slay -f devb-loopback; rm -f /data/qfuse/card.img; rmdir /data/card'], **quiet)
    subprocess.run(DOCKER+['exec', '-e', 'QFUSE_ARCH='+ARCH, SDK, 'bash', '/workspace/scripts/target-exec.sh',
        '/data/qfuse/qfuse-mount stop --force /data/stall; rmdir /data/stall'], **quiet)
    subprocess.run('hdiutil detach /Volumes/CARD', shell=True, **quiet)

WORK.mkdir(parents=True, exist_ok=True)
source = ROOT/'build/live-share/src/hello.c'
original = source.read_bytes()
paused = False
cleanup()
for stale in (CARD, WORK/'card-back.dmg'): stale.unlink(missing_ok=True)
try:
    scene('A card formatted on a Mac')
    mac('hdiutil create -size 24m -fs ExFAT -layout NONE -volname CARD card.dmg',
        'hdiutil create -size 24m -fs ExFAT -layout NONE -volname CARD card.dmg >/dev/null')
    mac('hdiutil attach card.dmg; echo "Written on macOS" > "/Volumes/CARD/From my Mac.txt"; hdiutil detach /Volumes/CARD',
        'hdiutil attach -nobrowse card.dmg >/dev/null && echo "Written on macOS" > "/Volumes/CARD/From my Mac.txt" '
        '&& hdiutil detach /Volumes/CARD >/dev/null')
    say('laptop', 'scp card.dmg qnx:/data/qfuse/card.img')
    sdk(['bash', '/workspace/scripts/target-copy.sh', '/workspace/build/demo/card.dmg', '/data/qfuse/card.img'])
    target('(devb-loopback loopback fd=/data/qfuse/card.img >/dev/null 2>&1 &); sleep 1; mkdir -p /data/card; '
           '/data/qfuse/qfuse-mount start --restart --check "/data/qfuse/exfatfsck -p /dev/lo0" /data/card -- '
           '/data/qfuse/mount.exfat-fuse /dev/lo0 /data/card | sed -n 2p',
           'devb-loopback loopback fd=/data/qfuse/card.img &   # QNX block device /dev/lo0\n'
           'QNX $ qfuse-mount start --restart --check "exfatfsck -p /dev/lo0" /data/card -- \\\n'
           '          mount.exfat-fuse /dev/lo0 /data/card')
    target('cat "/data/card/From my Mac.txt"; uname -sr > "/data/card/Written on QNX.txt"; ls /data/card | grep -v "^\\._"',
           'cat "/data/card/From my Mac.txt"; uname -sr > "/data/card/Written on QNX.txt"; ls /data/card')

    scene('Kill the exFAT driver')
    target('slay -f -s KILL mount.exfat-fuse; sleep 3; /data/qfuse/qfuse-mount status /data/card',
           'slay -s KILL mount.exfat-fuse; sleep 3; qfuse-mount status /data/card')
    target('cat "/data/card/Written on QNX.txt"; /data/qfuse/qfuse-mount stop /data/card',
           'cat "/data/card/Written on QNX.txt"; qfuse-mount stop /data/card')
    target('slay -f devb-loopback; true', quiet=True)   # slay's exit status is the number of processes it signalled
    say('laptop', 'scp qnx:/data/qfuse/card.img card-back.dmg')
    with (WORK/'card-back.dmg').open('wb') as back:
        sdk(['bash', '/workspace/scripts/target-exec.sh', 'cat /data/qfuse/card.img'], stdout=back)
    device = mac('', 'hdiutil attach -nomount card-back.dmg', quiet=True).split()[0]
    mac(f'hdiutil attach -nomount card-back.dmg; fsck_exfat -n {device} | tail -1',
        f'fsck_exfat -n {device} 2>&1 | tail -1')
    mac('', f'diskutil mount {device} >/dev/null', quiet=True)
    mac('cat "/Volumes/CARD/Written on QNX.txt"', 'cat "/Volumes/CARD/Written on QNX.txt"; hdiutil detach /Volumes/CARD >/dev/null')

    scene('A laptop folder on QNX, over SSH')
    source.write_bytes((ROOT/'examples/live/hello.c').read_bytes())
    say('laptop', 'scripts/build-live-example.sh src/hello.c    # QNX SDP qcc, output into the shared folder')
    live('build')
    say('QNX', f'qfuse-mount sshfs --restart -F live_ssh_config qfuse-laptop:/data {MOUNT}')
    live('mount-restart')
    say('QNX', f'{MOUNT}/{ARCH}/hello {MOUNT}/message.txt')
    live('run')

    scene('The server stops answering')
    say('laptop', 'pause the SFTP server')
    live('cut'); paused = True
    target(f'timeout 2 cat {MOUNT}/src/hello.c; echo "reader gave up: exit $?"',
           f'timeout 2 cat {MOUNT}/src/hello.c')
    say('QNX', f'qfuse-mount status {MOUNT}')
    live('status')
    say('laptop', 'resume the SFTP server')
    live('restore'); paused = False
    say('QNX', f'{MOUNT}/{ARCH}/hello {MOUNT}/message.txt')
    live('run')

    scene('Filesystem work runs at its client\'s priority')
    target('/data/qfuse/test-realtime 2>&1 | grep -v "^QFuse:"', 'test-realtime')

    scene('A deadline for a program that set none')
    target('mkdir -p /data/stall; /data/qfuse/qfuse-mount start --max-priority 20 --deadline 30:50 /data/stall -- '
           '/data/qfuse/qfuse-busy -f -o ro /data/stall | sed -n 2p',
           'qfuse-mount start --max-priority 20 --deadline 30:50 /data/stall -- \\\n'
           '          busy-fs -f -o ro /data/stall    # its reads never return')
    target('on -p 40 cat /data/stall/stall-demo 2>&1; echo "exit status $?"',
           'on -p 40 cat /data/stall/stall-demo')
    target('slog2info -b qfuse | grep -E "deadline|mounted" | tail -2 | sed "s/^.* events[*]* *[0-9]* *//"',
           'slog2info -b qfuse | tail -2')
    target('/data/qfuse/qfuse-mount stop --force /data/stall | tail -1', 'qfuse-mount stop --force /data/stall')
finally:
    source.write_bytes(original)
    if paused: live('restore')
    # Clean up after the recording, off screen.
    cleanup()
