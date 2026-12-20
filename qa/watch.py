"""Verify one-shot native watches and their metadata fallback with real filesystem edits."""
import json
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import unittest


class WatchTests(unittest.TestCase):
    def setUp(self):
        """Preserve independent initial, changed and control snapshots."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        self.src = self.work/'src'
        self.src.mkdir()
        self.path = self.src/'a.ts'
        self.path.write_text('function a() { return 0; }')
        (self.src/'fixed.ts').write_text('function same() {}')

    def start(self, *args):
        """Keep a real command channel open to test cancellation."""
        self.proc = subprocess.Popen([LOCAL,self.src,self.work/'base','--session',*args],
                                     stdin=subprocess.PIPE,stdout=subprocess.PIPE,bufsize=0)
        self.addCleanup(self.finish)
        self.assertEqual(self.read()['parsed'],2)

    def finish(self):
        """Fail a hung watch promptly and preserve crash diagnostics."""
        try:
            self.proc.communicate(b'quit\n',timeout=6)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.communicate()
            raise
        self.assertEqual(self.proc.returncode,0)

    def send(self, command):
        """Keep stdout unbuffered so select can see every pipelined reply."""
        self.proc.stdin.write((command+'\n').encode())

    def read(self):
        """Allow a complete periodic reconciliation if OS events are disabled."""
        self.assertTrue(select.select([self.proc.stdout],[],[],7)[0],'watch timed out')
        reply = json.loads(self.proc.stdout.readline())
        self.assertNotIn('error',reply)
        return reply

    def arm(self, name):
        """An idle request must neither publish a snapshot nor consume a command."""
        self.send(f'watch {self.work/name}')
        self.assertFalse(select.select([self.proc.stdout],[],[],0.35)[0])
        self.assertFalse((self.work/name).exists())

    def checked(self, name):
        """A fresh process must produce identical output after every event."""
        result = self.read()
        cold = self.work/(name+'-cold')
        subprocess.run([LOCAL,self.src,cold],check=True,stdout=subprocess.DEVNULL,timeout=10)
        for file in ('graph.ctg','facts.cti'):
            self.assertEqual((self.work/name/file).read_bytes(),(cold/file).read_bytes())
        return result

    def test_notify(self):
        """A real event wakes a registered backend. Empty directories require re-arming."""
        self.start()
        self.arm('changed')
        self.path.write_text('function a() { return 1; }')
        event = self.checked('changed')
        self.assertEqual((event['filesRead'],event['walked']),(1,False))
        backend = event['watchBackend']
        print(f"watch backend={backend} wake={event['watchWake']}",flush=True)
        if REQUIRE_NATIVE or backend!='poll':
            expected = {'linux':'inotify','darwin':'fsevents','win32':'ReadDirectoryChangesW'}
            self.assertEqual(backend,expected[sys.platform])
            self.assertEqual(event['watchWake'],'notification')
        self.arm('nested')
        sub = self.src/'sub'
        sub.mkdir()
        self.assertFalse(select.select([self.proc.stdout],[],[],0.35)[0])
        staging = self.work/'staging'
        staging.write_text('function b() {}')
        path = sub/'b.ts'
        staging.replace(path)
        created = self.checked('nested')
        self.assertEqual((created['parsed'],created['filesRead']),(1,1))
        self.arm('moved')
        path.replace(self.path)
        moved = self.checked('moved')
        self.assertEqual((moved['deleted'],moved['filesRead']),(1,1))

    def test_poll(self):
        """Portable mode handles an already pending edit and an idle timer wake."""
        self.start('--poll')
        self.path.write_text('function rename() {}')
        self.send(f"watch {self.work}/pending")
        self.assertEqual(self.checked('pending')['watchWake'],'pending')
        self.arm('removed')
        self.path.unlink()
        reply = self.checked('removed')
        self.assertEqual((reply['watchBackend'],reply['watchWake'],reply['deleted']),('poll','timer',1))

    def test_cancel(self):
        """Repeated cancellation must not consume the next command or leak a snapshot."""
        self.start()
        for index in range(12):
            target = self.work/f'cancel-{index}'
            self.send(f'watch {target}\nrefresh {self.work}/same-{index}')
            self.assertTrue(self.read()['cancelled'])
            self.assertEqual(self.read()['filesRead'],0)
            self.assertFalse(target.exists())


if __name__=='__main__':
    LOCAL = sys.argv[1]
    REQUIRE_NATIVE = '--require-native' in sys.argv[2:]
    unittest.main(argv=sys.argv[:1])
