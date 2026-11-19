#!/usr/bin/env python3
"""Run the live lab for the narrated demo, printing each real command first.

Every line after a prompt is actual output. Scene titles match the narration
keys in examples/demo/narration.json. Requires a prepared live lab (`up`).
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

def scene(s): print('\n=== ' + s + ' ===', flush=True)
def say(prompt, command): print(f'{prompt} $ {command}', flush=True)
def live(action):
    subprocess.run([sys.executable, str(ROOT/'scripts/live-workflow.py'), action, '--arch', ARCH], check=True)
def target(command, shown=None):
    say('QNX', shown or command)
    subprocess.run(DOCKER+['exec', '-e', 'QEMU_CPU=Nehalem', '-e', 'QFUSE_ARCH='+ARCH,
        SDK, 'bash', '/workspace/scripts/target-exec.sh', command], check=True)

source = ROOT/'build/live-share/src/hello.c'
original = source.read_bytes()
paused = False
first, edited = 'First build from the laptop', 'Edited on the laptop; no deployment copy to QNX'
try:
    scene('Build on the laptop, run on QNX')
    source.write_bytes((ROOT/'examples/live/hello.c').read_bytes())
    say('laptop', 'scripts/build-live-example.sh src/hello.c    # QNX SDP qcc, output into the shared folder')
    live('build')
    say('QNX', f'qfuse-mount sshfs -F live_ssh_config qfuse-laptop:/data {MOUNT}')
    live('mount')
    say('QNX', f'{MOUNT}/{ARCH}/hello {MOUNT}/message.txt')
    live('run')

    scene('Edit on the laptop, run the new build')
    say('laptop', 'edit src/hello.c')
    print(f'-   "{first}"\n+   "{edited}"', flush=True)
    source.write_text(source.read_text().replace(first, edited))
    say('laptop', 'scripts/build-live-example.sh src/hello.c')
    live('build')
    say('QNX', f'{MOUNT}/{ARCH}/hello {MOUNT}/message.txt')
    live('run')

    scene('The filesystem is an ordinary QNX process')
    target('pidin -p qfuse-sshfs | head -8', 'pidin -p qfuse-sshfs')
    say('QNX', f'qfuse-mount status {MOUNT}')
    live('status')

    scene('The remote server stalls')
    say('laptop', 'pause the SFTP server')
    live('cut'); paused = True
    target(f'timeout 2 cat {MOUNT}/src/hello.c; echo "reader gave up: exit $?"',
           f'timeout 2 cat {MOUNT}/src/hello.c')
    say('QNX', f'qfuse-mount status {MOUNT}')
    live('status')
    say('QNX', f'qfuse-mount stop --force {MOUNT}')
    live('stop')

    scene('Server back: mount again and run')
    say('laptop', 'resume the SFTP server')
    live('restore'); paused = False
    say('QNX', f'qfuse-mount sshfs -F live_ssh_config qfuse-laptop:/data {MOUNT}')
    live('mount')
    say('QNX', f'{MOUNT}/{ARCH}/hello {MOUNT}/message.txt')
    live('run')

    scene('Tested natively: a held read cannot block other clients')
    target('/data/qfuse/test-stall --timer 2>&1 | grep -v "^QFuse:"', 'test-stall --timer')
finally:
    source.write_bytes(original)
    if paused: live('restore')
    # Clean up after the recording, off screen.
    subprocess.run([sys.executable, str(ROOT/'scripts/live-workflow.py'), 'stop', '--arch', ARCH],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
