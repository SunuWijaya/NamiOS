#!/usr/bin/env python3
"""nami_names.py: the old -> NamiOS table, its rules, and no old names in what agents read and run."""
import os
import re
import subprocess
import sys
import tempfile
import unittest
import unittest.mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import nami_names as nn  # noqa: E402


class Rules(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.n = nn.Names()

    def test_new(self):
        for old, new in (
                ('kern.sweet_frame_info', 'nami.display.frame_info'),
                ('set sweet_frame_info=51 now', 'set nami.display.frame_info=51 now'),
                ('a `kern.sweet_*` switch', 'a `nami.*` switch'),
                ('xnu/src/bsd/dev/sweet_gpu.c:12', 'xnu/src/bsd/dev/nami/qcom/nami_qcom_gpu.c:12'),
                ('iokit/Kernel/arm/SweetSurface.cpp', 'iokit/Kernel/arm/nami/NamiSurface.cpp'),
                ('phone/hmetal/upstream/src/command.cpp', 'metal/core/command.cpp'),
                ('phone/hmetal/bench/plugin/HMPluginEnv.m', 'metal/plugin/HMPluginEnv.m'),
                ('phone/hmetal/', 'metal/'),
                ('SweetBattery publishes', 'NamiBattery publishes'),
                ('HakiosMetal.bundle, HakiosMetalHeap', 'NamiMetal.bundle, NamiMetalHeap'),
                ('/var/local/bin/sweetctl reboot; `sweetctl kill X`', '/var/local/bin/namictl reboot; `namictl kill X`'),
                ('kernel.development.sweet.gz', 'kernel.development.nami.gz')):
            self.assertEqual(self.n.new(old), new)

    def test_kept(self):
        for s in ('kern.sweet_venus_on', 'the sweet_locd_qmi default', 'sweet_gpu.c', 'SweetSurface.cpp:12', 'SweetSurface.*',
                  'HakiosMetal[backboardd 60 1]', 'phone/namictl/namictl.c', '/var/local/sweetctl/boot.conf',
                  'ensure_local_dir("sweetctl", 0755)', 'sweetdsc=3', 'xnu/src/bsd/dev/nami/qcom/nami_qcom_gpu.c', '~/ios27-redfin'):
            self.assertEqual(self.n.new(s), s)

    def test_now(self):
        self.assertEqual(self.n.now('kern.sweet_idle=2, then kern.sweet_idle'),
                         'kern.sweet_idle [now nami.sched.idle]=2, then kern.sweet_idle')
        self.assertEqual(self.n.now('see phone/hmetal/redfin/x.cpp:3'),
                         'see phone/hmetal/redfin/x.cpp [now metal/transport/x.cpp]:3')
        self.assertEqual(self.n.now('in phone/hmetal/; and'), 'in phone/hmetal/ [now metal/]; and')
        self.assertEqual(self.n.now('nothing old'), 'nothing old')

    def test_rewrite_leaves_the_record(self):
        with tempfile.TemporaryDirectory() as d:
            os.mkdir(os.path.join(d, 'tasks'))
            p = os.path.join(d, 'tasks', 'ABC-01.md')
            body = '# ABC-01\n| State | {} |\nkern.sweet_idle\n## Result log\n- kern.sweet_idle\n'
            for state, want in (('todo', body.replace('kern.sweet_idle', 'nami.sched.idle', 1)), ('done', body)):
                with open(p, 'w') as f:
                    f.write(body.format(state))
                subprocess.run([sys.executable, os.path.join(HERE, 'nami_names.py'), '--rewrite', p], check=True, capture_output=True)
                self.assertEqual(nn.read(p), want.format(state))


class Repo(unittest.TestCase):
    def test_table_is_true(self):
        """every new switch is declared in the kernel, every new file and folder exists"""
        src = subprocess.run(['git', '-C', nn.REPO, 'grep', '-hoE', r'_nami_[a-z]+ *, *OID_AUTO *, *\w+|\bQU?INT\(\w+', '--', 'xnu/src'],
                             capture_output=True, text=True).stdout
        have = {f'nami.{s}.{l}' for s, l in re.findall(r'_nami_([a-z]+) *, *OID_AUTO *, *(\w+)', src)}
        have |= {'nami.net.' + q for q in re.findall(r'QU?INT\((\w+)', src)}
        gone = [n for k, o, n in nn.table() if k == 'sysctl' and o not in nn.KEPT and n not in have]
        gone += [n for k, o, n in nn.table() if k in ('path', 'dir') and not os.path.exists(os.path.join(nn.REPO, n))]
        self.assertEqual(gone, [], 'renamed or removed since: update tools/agent/nami-names.tsv')

    def test_hint_covers_the_table(self):
        self.assertEqual([o for _, o, _ in nn.table() if not nn.HINT.search(o)], [])

    def test_single_exceptions_are_narrow(self):
        """each one is still needed, and another old name in the same file is still found"""
        for f, old in nn.ALLOWED_HERE:
            text = nn.read(os.path.join(nn.REPO, f))
            self.assertIn(old, [o for _, o, _ in nn.Names().left(text)], f'{f}: {old} is gone, drop the exception')
            self.assertNotIn(f, nn.ALLOWED)
            real, path = nn.read, os.path.join(nn.REPO, f)
            with unittest.mock.patch.object(nn, 'read', lambda p: text + '\nkern.sweet_idle\n' if p == path else real(p)):
                self.assertEqual([o for _, _, o, _ in nn.check([path])], ['kern.sweet_idle'])

    def test_no_old_names(self):
        bad = [f'{f}:{i}: {o} -> {n}' for f, i, o, n in nn.check()]
        self.assertEqual(bad, [], 'use the NamiOS names (AGENTS.md "NamiOS names and architecture")')


if __name__ == '__main__':
    unittest.main()
