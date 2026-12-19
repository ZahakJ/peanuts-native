"""The GPU timestamp period is measured at device creation (vka_dev.c ts_calibrate, DM_VK_TS_CAL; the decision is vka_tscal.h, tested by
engine/host/tests/t_android_tscal.c) before anything reads it. The period scales every GPU time the host reads, the GPU clock floor and the ADPF reports among
them, so it holds for every game: DM_VK_TS_CAL is a kill switch (default 1), not a default gate (vka_dgates.h)."""
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEV = ROOT / 'engine/gfx/vk_android/vka_dev.c'
GATES = ROOT / 'engine/gfx/vk_android/vka_dgates.h'
SWITCHES = ROOT / 'peanuts-docs/reference/env_switches.tsv'


class TsCal(unittest.TestCase):
    def test_measured_at_device_creation(self):
        s = DEV.read_text(encoding='utf-8')
        init = s[s.index('static int init_once(void) {'):]
        init = init[:init.index('\n}\n')]
        self.assertIn('ts_calibrate();', init)
        self.assertLess(init.index('ts_calibrate();'), init.index('completion_main'))
        self.assertIn('if (!VKA_ENV("DM_VK_TS_CAL", 1)', s)

    def test_every_game_not_a_default_gate(self):
        self.assertNotIn('"DM_VK_TS_CAL"', GATES.read_text(encoding='utf-8'))
        rows = [l.split('\t') for l in SWITCHES.read_text(encoding='utf-8').splitlines() if l.startswith('DM_VK_TS_CAL\t')]
        self.assertEqual(len(rows), 1)
        self.assertFalse(any(c.strip() for c in rows[0][3:]), 'no epoch, old default or retire date')


if __name__ == '__main__':
    unittest.main()
