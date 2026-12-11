#!/usr/bin/env python3
"""Report how a FUSE filesystem's source lines up with what QFuse provides.

Run it on an unpacked source tree before trying to compile:

    python3 scripts/port-audit.py /path/to/filesystem-source

It reads C and C++ sources only; nothing is compiled or executed. It answers
the questions the porting guide asks by hand: which FUSE API the project uses,
which callbacks it fills in, which libfuse functions and mount options it
relies on, and where its operating-system-specific code is. What QFuse itself
supports is taken from this repository's own sources, so the answers follow
the library.

It is a reading aid. It can miss callbacks assigned in unusual ways and it
cannot tell whether a filesystem's logic depends on Linux behaviour.
"""
import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE_SUFFIXES = {'.c', '.h', '.cc', '.cpp', '.cxx', '.hpp', '.inc'}

# Callbacks that exist in struct fuse_operations (libfuse 3) and ones only
# libfuse 2 had. Whether QFuse calls one is read from src/core.c below.
OPERATIONS = ['getattr', 'readlink', 'mknod', 'mkdir', 'unlink', 'rmdir', 'symlink', 'rename',
              'link', 'chmod', 'chown', 'truncate', 'open', 'read', 'write', 'statfs', 'flush',
              'release', 'fsync', 'setxattr', 'getxattr', 'listxattr', 'removexattr', 'opendir',
              'readdir', 'releasedir', 'fsyncdir', 'init', 'destroy', 'access', 'create', 'lock',
              'utimens', 'bmap', 'ioctl', 'poll', 'write_buf', 'read_buf', 'flock', 'fallocate',
              'copy_file_range', 'lseek']
FUSE2_ONLY = ['getdir', 'utime', 'ftruncate', 'fgetattr']
WHY_NOT = {
    'link': 'hard links are not created',
    'setxattr': 'extended attributes are not provided', 'getxattr': 'extended attributes are not provided',
    'listxattr': 'extended attributes are not provided', 'removexattr': 'extended attributes are not provided',
    'lock': 'advisory locking is not provided', 'flock': 'advisory locking is not provided',
    'ioctl': 'no ioctl pass-through', 'poll': 'no poll support', 'bmap': 'not applicable',
    'fallocate': 'not called', 'copy_file_range': 'not called', 'lseek': 'not called',
    'write_buf': 'not called: writes go to the plain write callback, and fail with ENOSYS without one',
    'read_buf': 'not called: reads go to the plain read callback, and fail with ENOSYS without one',
    'access': 'not called: permissions are checked from getattr',
}
# Mount options: accepted ones come from the option table in src/qnx_backend.c.
KNOWN_OPTIONS = ['allow_other', 'allow_root', 'default_permissions', 'use_ino', 'readdir_ino',
                 'direct_io', 'kernel_cache', 'auto_cache', 'noauto_cache', 'big_writes',
                 'hard_remove', 'nonempty', 'intr', 'noforget', 'remember', 'auto_unmount',
                 'attr_timeout', 'entry_timeout', 'negative_timeout', 'ac_attr_timeout',
                 'max_read', 'max_write', 'max_readahead', 'blkdev', 'blksize', 'fsname', 'subtype',
                 'modules', 'nopath', 'sync_read', 'async_read', 'atomic_o_trunc']
# Functions declared by libfuse 3's public headers (fuse.h, fuse_common.h,
# fuse_opt.h, fuse_log.h) and the session helpers high-level programs also
# use. A project's own functions that merely start with "fuse_" are not these.
LIBFUSE_API = set("""
fuse_apply_conn_info_opts fuse_buf_copy fuse_buf_size fuse_clean_cache fuse_daemonize fuse_destroy
fuse_exit fuse_fs_new fuse_get_context fuse_get_session fuse_getgroups fuse_interrupted
fuse_invalidate_path fuse_lib_help fuse_log fuse_loop fuse_loop_cfg_convert fuse_loop_cfg_create
fuse_loop_cfg_destroy fuse_loop_cfg_set_clone_fd fuse_loop_cfg_set_idle_threads
fuse_loop_cfg_set_max_threads fuse_loop_mt fuse_lowlevel_notify_inval_inode fuse_lowlevel_version
fuse_main fuse_main_real fuse_mount fuse_new fuse_notify_poll fuse_open_channel fuse_opt_add_arg
fuse_opt_add_opt fuse_opt_add_opt_escaped fuse_opt_free_args fuse_opt_insert_arg fuse_opt_match
fuse_opt_parse fuse_parse_cmdline fuse_parse_conn_info_opts fuse_pkgversion fuse_pollhandle_destroy
fuse_remove_signal_handlers fuse_session_exit fuse_session_exited fuse_session_fd fuse_session_loop
fuse_session_loop_mt fuse_session_mount fuse_session_new fuse_session_unmount fuse_session_destroy
fuse_set_log_func fuse_set_signal_handlers fuse_start_cleanup_thread fuse_stop_cleanup_thread
fuse_unmount fuse_version
""".split())
# Macros in fuse.h that select a versioned function. QFuse implements the
# variants for FUSE_USE_VERSION 30 and 31.
ALIASES = {'fuse_main': 'fuse_main_real', 'fuse_new': 'fuse_new_31', 'fuse_loop_mt': 'fuse_loop_mt_31'}
LINUX_HEADERS = {
    'linux/': 'Linux kernel header', 'sys/xattr.h': 'extended attributes', 'attr/xattr.h': 'extended attributes',
    'endian.h': 'byte order (QNX: compiler built-ins or <gulliver.h>)', 'byteswap.h': 'byte swapping (QNX: compiler built-ins)',
    'sys/fsuid.h': 'setfsuid/setfsgid', 'sys/sysmacros.h': 'device number macros', 'mntent.h': 'mount table',
    'sys/vfs.h': 'statfs (QNX: <sys/statvfs.h>)', 'sys/statfs.h': 'statfs (QNX: <sys/statvfs.h>)',
    'sys/inotify.h': 'inotify', 'sys/epoll.h': 'epoll', 'sys/eventfd.h': 'eventfd', 'sys/signalfd.h': 'signalfd',
    'sys/prctl.h': 'prctl', 'sys/capability.h': 'capabilities', 'sys/mount.h': 'mount(2) flags differ on QNX',
}


def provided_by_qfuse():
    """What this checkout of QFuse implements, read from its sources."""
    core = (ROOT / 'src/core.c').read_text()
    called = set(re.findall(r'\bops\.([a-z_]+)', core))
    functions = set()
    for path in list((ROOT / 'src').glob('*.c')) + list((ROOT / 'src').glob('*.inc')):
        functions |= set(re.findall(r'^[A-Za-z_][A-Za-z0-9_ \*]*?\b(fuse_[a-z0-9_]+)\(', path.read_text(), re.M))
    # The option parser and logging are upstream libfuse files built unchanged.
    functions |= {'fuse_opt_parse', 'fuse_opt_add_arg', 'fuse_opt_insert_arg', 'fuse_opt_free_args',
                  'fuse_opt_add_opt', 'fuse_opt_add_opt_escaped', 'fuse_opt_match', 'fuse_log',
                  'fuse_set_log_func'}
    functions |= {alias for alias, real in ALIASES.items() if real in functions}
    backend = (ROOT / 'src/qnx_backend.c').read_text()
    table = re.search(r'const struct fuse_opt options\[\] = \{(.*?)FUSE_OPT_END', backend, re.S)
    options = set()
    for text in re.findall(r'\{"([^"]+)"', table.group(1) if table else ''):
        options.add(text.split('=')[0].lstrip('-') if not text.startswith('-') else text)
    zero_only = {text.split('=')[0] for text in re.findall(r'\{"([a-z_]+=0)"', table.group(1) if table else '')}
    return called, functions, options, zero_only


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', lambda m: '\n' * m.group(0).count('\n'), text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def audit(source):
    files = sorted(p for p in source.rglob('*') if p.is_file() and p.suffix in SOURCE_SUFFIXES
                   and '.git' not in p.parts)
    if not files:
        raise SystemExit(f'No C or C++ sources under {source}')
    called, functions, options, zero_only = provided_by_qfuse()
    found = {
        'high': [], 'low': [], 'versions': set(), 'callbacks': {}, 'fuse2': {}, 'used': {},
        'option_hits': {}, 'single': [], 'headers': {}, 'branches': [], 'd_type': [], 'unknown_platform': [],
    }
    for path in files:
        try:
            raw = path.read_text(errors='replace')
        except OSError:
            continue
        text = strip_comments(raw)
        name = str(path.relative_to(source))
        if re.search(r'\bstruct\s+fuse_operations\b|\bfuse_main\s*\(|\bfuse_new\s*\(', text):
            found['high'].append(name)
        if re.search(r'\bfuse_lowlevel_ops\b|\bfuse_session_new\s*\(|\bfuse_reply_[a-z]+\s*\(', text):
            found['low'].append(name)
        found['versions'] |= set(re.findall(r'FUSE_USE_VERSION\s+(\d+)', text))
        for block in re.findall(r'struct\s+fuse_operations\s+\w+\s*=\s*\{(.*?)\};', text, re.S):
            for op in re.findall(r'\.\s*([a-z_]+)\s*=', block):
                (found['callbacks'] if op in OPERATIONS else found['fuse2'] if op in FUSE2_ONLY else {}).setdefault(op, name)
        for op in re.findall(r'\b\w+(?:\.|->)([a-z_]+)\s*=\s*&?\w+\s*;', text):
            if op in OPERATIONS and re.search(r'fuse_operations', text):
                found['callbacks'].setdefault(op, name)
        for call in set(re.findall(r'\b(fuse_[a-z0-9_]+)\s*\(', text)) & LIBFUSE_API:
            found['used'].setdefault(call, name)
        for literal in re.findall(r'"((?:[^"\\]|\\.)*)"', text):
            for option in KNOWN_OPTIONS:
                if re.search(r'(?<![A-Za-z_])' + re.escape(option) + r'(?![A-Za-z_])', literal):
                    found['option_hits'].setdefault(option, name)
        if re.search(r'"-s"', text):
            found['single'].append(name)
        for header in re.findall(r'#\s*include\s*[<"]([^>"]+)[>"]', text):
            for key, meaning in LINUX_HEADERS.items():
                if header.startswith(key) if key.endswith('/') else header == key:
                    found['headers'].setdefault(header, (name, meaning))
        if re.search(r'__linux__|__APPLE__|__FreeBSD__|__CYGWIN__|__NetBSD__|__OpenBSD__', text):
            found['branches'].append(name)
        if re.search(r'#\s*error[^\n]*(platform|unsupported|unknown)', text, re.I):
            found['unknown_platform'].append(name)
        if re.search(r'\bd_type\b', text):
            found['d_type'].append(name)
    return found, called, functions, options, zero_only


def report(source, found, called, functions, options, zero_only):
    out = []
    say = out.append
    say(f'QFuse porting audit of {source}')
    say('')
    low_only = found['low'] and not found['high']
    if found['high']:
        say('API level: high-level (struct fuse_operations / fuse_main), which QFuse provides.')
        say('  in: ' + ', '.join(found['high'][:6]))
    if found['low']:
        say('API level: the LOW-LEVEL API (fuse_lowlevel_ops / fuse_reply_*) is used. QFuse does not provide it.')
        say('  in: ' + ', '.join(found['low'][:6]))
    if not found['high'] and not found['low']:
        say('API level: no use of the FUSE API was recognised in these sources.')
    versions = sorted(found['versions'], key=int)
    if versions:
        note = ''
        if any(int(v) < 30 for v in versions):
            note = '  (below 30 is the libfuse 2 API, with different callback signatures; QFuse provides 30 to 316)'
        elif all(int(v) > 316 for v in versions):
            note = '  (QFuse provides versions 30 to 316; build with -DFUSE_USE_VERSION=316 or lower if the project allows)'
        say('FUSE_USE_VERSION: ' + ', '.join(versions) + note)
    say('')
    supported = sorted(op for op in found['callbacks'] if op in called)
    missing = sorted(op for op in found['callbacks'] if op not in called)
    say(f'Callbacks filled in: {len(found["callbacks"])}')
    if supported:
        say('  called by QFuse:   ' + ', '.join(supported))
    for op in missing:
        say(f'  NOT called:        {op} ({WHY_NOT.get(op, "not provided")})')
    for op in sorted(found['fuse2']):
        say(f'  libfuse 2 only:    {op} (used in the project\'s libfuse 2 code path; build its FUSE 3 path)')
    if 'create' not in found['callbacks'] and 'mknod' in found['callbacks']:
        say('  note: no create callback; QFuse creates files with mknod and then open.')
    say('')
    unknown = sorted(call for call in found['used'] if call not in functions)
    say(f'libfuse functions called: {len(found["used"])}')
    if unknown:
        for call in unknown:
            say(f'  not provided by QFuse: {call}  (first seen in {found["used"][call]})')
    else:
        say('  all of them are provided by QFuse.')
    say('')
    if found['option_hits']:
        say('Mount options mentioned in string literals:')
        for option in sorted(found['option_hits']):
            if option in zero_only:
                verdict = 'accepted only with the value 0'
            elif option in options:
                verdict = 'accepted'
            else:
                verdict = 'not accepted by QFuse: check whether the project passes it on or uses it itself'
            say(f'  {option}: {verdict}')
    if found['single']:
        say('The single-threaded switch "-s" appears: when a filesystem passes it, QFuse runs one callback at a time.')
    say('')
    if found['headers']:
        say('Linux-specific headers:')
        for header, (name, meaning) in sorted(found['headers'].items()):
            say(f'  <{header}> in {name}: {meaning}')
    if found['unknown_platform']:
        say('A per-platform header that stops on an unknown system (add a __QNXNTO__ branch here):')
        say('  ' + ', '.join(found['unknown_platform'][:6]))
    elif found['branches']:
        say('Files with per-operating-system branches (check whether QNX needs one):')
        say('  ' + ', '.join(found['branches'][:8]))
    if found['d_type']:
        say('dirent d_type is used, which QNX does not have: see the directory adapter in docs/guide/porting.md.')
        say('  in: ' + ', '.join(found['d_type'][:6]))
    say('')
    if low_only:
        say('Verdict: out of scope. This filesystem is written against the low-level API.')
        code = 2
    elif not found['high']:
        say('Verdict: nothing to assess.')
        code = 2
    else:
        blockers = len(unknown) + (1 if versions and all(int(v) < 30 for v in versions) else 0)
        if found['low']:
            say('Verdict: mixed. Only the parts built on the high-level API can be ported.')
        elif blockers:
            say(f'Verdict: portable in principle, with {blockers} thing(s) to resolve first (listed above).')
        else:
            say('Verdict: a candidate. Expect the work to be in the operating-system code, not the FUSE code.')
        if missing:
            say(f'  {len(missing)} callback(s) will never be called; features that depend on them will be absent.')
        code = 0 if not blockers and not found['low'] else 1
    say('Next: docs/guide/codelab.md walks through a port; docs/guide/profile.md lists what is supported.')
    return '\n'.join(out) + '\n', code


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('source', type=Path, help='unpacked source tree of the filesystem')
    arguments = parser.parse_args()
    if not arguments.source.is_dir():
        raise SystemExit(f'{arguments.source} is not a directory')
    text, code = report(arguments.source, *audit(arguments.source))
    sys.stdout.write(text)
    return code


if __name__ == '__main__':
    sys.exit(main())
