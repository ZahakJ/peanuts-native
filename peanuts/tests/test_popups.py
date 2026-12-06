"""Pop-ups over the game (dev.peanuts.ui.Popups): a card in the in-game menus' grey with a fine line in its kind's color along the edge it comes from, a
symbol in that color and a line or two of text; at the top it comes down from the top edge, at the bottom left and right it slides in from that side, at
the bottom center it comes up; when it goes it slips back toward its edge and fades, every move 330 ms eased out. The queue is plain Java
(PopupQueue): up to four on screen, newest at the edge, 32 waiting, one move at a time, a key that takes the place of the same key, the time plus its two
moves, text on two lines only when it is wider than the room.

The pure half runs on the JVM (android/app/src/jvmtest/java/dev/peanuts/ui/PopupQueueJvmTest.java); skipped without a JDK. The source checks say that
the four-finger tap shows a pop-up instead of a toast, in one marked upstream line, and that Settings › App › Pop-ups has its six rows, each explained."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
APP = REPO / 'android/app/src'
UI = APP / 'main/java/dev/peanuts/ui'
SRC = [UI / 'PopupQueue.java']
TEST = APP / 'jvmtest/java/dev/peanuts/ui/PopupQueueJvmTest.java'
ROWS = ['Pop-ups', 'Pop-up place', 'Pop-up time', 'Pop-up size', 'Pop-ups at once', 'Pop-up sound']


def read(p):
    return Path(p).read_text(encoding='utf-8')


@unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'no JDK')
class QueueJvm(unittest.TestCase):
    def test_rules(self):
        with tempfile.TemporaryDirectory() as d:
            c = subprocess.run(['javac', '-Xlint:all,-serial', '-Werror', '-encoding', 'UTF-8', '-d', d] + [str(s) for s in SRC] + [str(TEST)], capture_output=True, text=True)
            self.assertEqual(c.returncode, 0, c.stderr)
            r = subprocess.run(['java', '-cp', d, 'dev.peanuts.ui.PopupQueueJvmTest'], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout.strip(), 'ok')


class Wiring(unittest.TestCase):
    def test_pure(self):
        for s in SRC:
            self.assertNotIn('import android', read(s), s.name)

    def test_four_finger_tap(self):
        g = read(APP / 'main/java/dev/nxnative/android/GameActivity.java')
        body = g[g.index('private void fourFingerTap()'):]
        body = body[:body.index('\n    }\n')]
        self.assertNotIn('Toast', body, 'a pop-up over the game, not a toast')
        line = [x for x in body.splitlines() if 'Popups.info(' in x]
        self.assertEqual(len(line), 1, body)
        self.assertIn('"second-screen"', line[0], 'a second tap takes the first one\'s place')
        self.assertIn('// PEANUTS', line[0])

    def test_look_and_motion(self):
        p = read(UI / 'Popups.java')
        self.assertIn('new DecelerateInterpolator(1f)', p, 'every move eases out')
        self.assertIn('PopupQueue.MOVE_MS', p)
        # each place has its edge: the top three come down from the top, bottom left and right from their side, bottom center from the bottom
        self.assertIn('EDGE = {Edge.TOP, Edge.TOP, Edge.TOP, Edge.LEFT, Edge.BOTTOM, Edge.RIGHT}', p)
        self.assertIn('fill.setColor(Look.SHEET)', p, 'the in-game menus\' grey')
        self.assertIn('ACCESSIBILITY_LIVE_REGION_POLITE', p, 'TalkBack reads it without cutting in')
        self.assertIn('getRecommendedTimeoutMillis', p, 'and keeps it as long as Android asks')
        self.assertIn('setClickable(false)', p, 'touches go through to the game')
        self.assertIn('Sounds.play(a, UiTones.OPEN)', p, 'the one sound, only while Sounds is on')
        self.assertNotIn('Haptics.buzz', p, 'no vibration of its own')
        self.assertNotIn('Toast', p)

    def test_settings(self):
        p = read(UI / 'Popups.java')
        sec = read(UI / 'SettingsSections.java')
        helps = read(UI / 'SettingsHelp.java')
        self.assertIn('new Group("Pop-ups", ', sec, 'a group of its own in App')
        for r in ROWS:
            self.assertIn('"%s"' % r, p, r)
            self.assertIn('r("%s", ' % r, sec, r)
            self.assertIn('put(m, "%s", ' % r, helps, r)
        self.assertIn('Popups.rows(a, card);', read(UI / 'LibrarySettings.java'))
        self.assertIn('MODE_MULTI_PROCESS', p, 'the game\'s process reads the settings again from the file')


if __name__ == '__main__':
    unittest.main()
