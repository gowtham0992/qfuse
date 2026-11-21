"""The porting audit must tell the high-level API from the low-level one and
name what QFuse does not provide."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1]/'scripts/port-audit.py'

HIGH = '''
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <endian.h>
static struct fuse_operations ops = {
    .getattr = my_getattr, .readdir = my_readdir, .open = my_open, .read = my_read,
    .mknod = my_mknod, .setxattr = my_setxattr,
};
int main(int argc, char **argv) { fuse_helper_of_mine(); return fuse_main(argc, argv, &ops, NULL); }
'''
LOW = '''
#define FUSE_USE_VERSION 34
#include <fuse_lowlevel.h>
static const struct fuse_lowlevel_ops ops = { .lookup = my_lookup };
int main(void) { struct fuse_session *se = fuse_session_new(0, &ops, sizeof(ops), 0); fuse_reply_err(0, 0); return !se; }
'''

class PortAudit(unittest.TestCase):
    def audit(self, source):
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder)/'fs.c').write_text(source)
            run = subprocess.run([sys.executable, str(SCRIPT), folder], capture_output=True, text=True)
        return run.returncode, run.stdout

    def test_high_level_filesystem_is_a_candidate(self):
        code, text = self.audit(HIGH)
        self.assertEqual(code, 0, text)
        self.assertIn('API level: high-level', text)
        self.assertIn('called by QFuse:   getattr, mknod, open, read, readdir', text)
        self.assertIn('NOT called:        setxattr (extended attributes are not provided)', text)
        self.assertIn('no create callback; QFuse creates files with mknod and then open', text)
        self.assertIn('<endian.h>', text)
        # A project's own function that starts with "fuse_" is not a libfuse call.
        self.assertNotIn('fuse_helper_of_mine', text)
        self.assertIn('all of them are provided by QFuse', text)
        self.assertIn('Verdict: a candidate', text)

    def test_low_level_filesystem_is_out_of_scope(self):
        code, text = self.audit(LOW)
        self.assertEqual(code, 2, text)
        self.assertIn('LOW-LEVEL API', text)
        self.assertIn('Verdict: out of scope', text)

if __name__ == '__main__':
    unittest.main()
