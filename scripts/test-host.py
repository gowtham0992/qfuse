#!/usr/bin/env python3
"""Compile original upstream hello.c against the portable callback core.

This is an in-process callback test. It does NOT mount a filesystem.
"""
import argparse
import os
import shlex
import subprocess
import time
from pathlib import Path
from xml.sax.saxutils import escape

ROOT = Path(__file__).resolve().parents[1]
UPSTREAM = ROOT / '.cache/libfuse'
arguments = argparse.ArgumentParser(description=__doc__)
arguments.add_argument('--qnx', action='store_true', help='cross-compile with qcc; do not run the target executable on the host')
arguments.add_argument('--native', action='store_true', help='on QNX itself: build with cc, no sanitizers, and run the tests')
arguments.add_argument('--junit', type=Path, help='also write the results as JUnit XML to this file')
args = arguments.parse_args()
if args.qnx and args.native:
    raise SystemExit('Choose --qnx (cross-compile) or --native (on QNX), not both')
BUILD = ROOT / ('build/qnx' if args.qnx else 'build/host')
results = []

def run_test(name, command):
    """Run one test binary, record it for --junit, and stop on failure."""
    start = time.monotonic()
    completed = subprocess.run(command, capture_output=bool(args.junit), text=True)
    elapsed = time.monotonic() - start
    output = (completed.stdout or '') + (completed.stderr or '') if args.junit else ''
    if args.junit:
        print(output, end='')
    results.append((name, elapsed, completed.returncode, output))
    if completed.returncode:
        write_junit()
        raise SystemExit(f'{name} failed with status {completed.returncode}')

def write_junit():
    if not args.junit:
        return
    failures = sum(1 for _, _, code, _ in results if code)
    cases = []
    for name, elapsed, code, output in results:
        body = f'<failure message="exit status {code}">{escape(output[-4000:])}</failure>' if code else ''
        cases.append(f'  <testcase classname="qfuse" name="{escape(name)}" time="{elapsed:.3f}">{body}'
                     f'<system-out>{escape(output[-4000:])}</system-out></testcase>')
    args.junit.parent.mkdir(parents=True, exist_ok=True)
    args.junit.write_text('<?xml version="1.0" encoding="UTF-8"?>\n'
                          f'<testsuite name="qfuse-core" tests="{len(results)}" failures="{failures}">\n'
                          + '\n'.join(cases) + '\n</testsuite>\n')
subprocess.run(['python3', str(ROOT/'scripts/prepare-upstream.py'), str(BUILD)], check=True)
cc = shlex.split(os.environ.get('CC', 'qcc' if args.qnx else 'cc'))
flags = ['-std=c11', '-D_DEFAULT_SOURCE', '-D_DARWIN_C_SOURCE', '-D_FILE_OFFSET_BITS=64',
         '-g', '-O1', '-fno-omit-frame-pointer',
         '-I' + str(ROOT / 'include'), '-I' + str(UPSTREAM / 'include'), '-I' + str(BUILD)]
target_arch=os.environ.get('QFUSE_ARCH','x86_64')
if target_arch not in ('x86_64','aarch64le'):raise SystemExit('Unsupported QFUSE_ARCH')
if args.qnx:
    flags += ['-Vgcc_nto'+target_arch, '-D_QNX_SOURCE']
elif args.native:
    flags += ['-D_QNX_SOURCE']   # QNX's clang has no sanitizer runtimes
else:
    flags += ['-fsanitize=address,undefined']

def strict(extra):
    """Warnings stop the project's own builds; a distribution build on QNX
    (--native) must not fail because a newer compiler warns about more."""
    return [x for x in extra if x != '-Werror'] if args.native else list(extra)

def compile_one(source, output, extra=()):
    subprocess.run(cc + flags + strict(extra) + ['-c', str(source), '-o', str(output)], check=True)

objects = []
for name, source, extra in [
    ('core', ROOT / 'src/core.c', ['-Wall', '-Wextra', '-Werror']),
    ('hello', UPSTREAM / 'example/hello.c', ['-Dmain=qf_upstream_hello_main']),
    ('fuse_opt', BUILD / 'fuse_opt.c', []),
    ('fuse_log', UPSTREAM / 'lib/fuse_log.c', []),
    ('test_core', ROOT / 'tests/test_core.c', ['-Wall', '-Wextra', '-Werror']),
]:
    obj = BUILD / (name + '.o')
    compile_one(source, obj, extra)
    objects.append(str(obj))
binary = BUILD / 'test-core'
subprocess.run(cc + flags + objects + ['-pthread', '-o', str(binary)], check=True)
if args.qnx:
    print(f'Cross-compiled QNX {target_arch} callback test: {binary}; target execution still required.')
else:
    run_test('callback core with upstream hello.c', [str(binary)])

mutation = BUILD / 'test-mutation-core'
subprocess.run(cc + flags + strict(['-Wall', '-Wextra', '-Werror']) + [ str(ROOT/'tests/test_mutation_core.c'), str(BUILD/'core.o'), '-o', str(mutation)], check=True)
if not args.qnx:
    run_test('writable core', [str(mutation)])
    print('PASS writable core: callback state, caller context, handles, bounds and missing operations')

scope = BUILD / 'test-fi-scope'
subprocess.run(cc + flags + strict(['-Wall', '-Wextra', '-Werror']) + [ str(ROOT/'tests/test_fi_scope.c'), str(BUILD/'core.o'), '-o', str(scope)], check=True)
if not args.qnx:
    run_test('handle scope', [str(scope)])

namespace = BUILD / 'test-path-gate'
subprocess.run(cc + flags + strict(['-Wall', '-Wextra', '-Werror']) + [ str(ROOT/'tests/test_path_gate.c'), '-pthread', '-o', str(namespace)], check=True)
if not args.qnx:
    run_test('path gate', [str(namespace)])

write_junit()
