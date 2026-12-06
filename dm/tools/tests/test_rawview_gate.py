# PEANUTS: the DM_VK_UBWC_RAWVIEW gate (#640)
"""DM_VK_UBWC_RAWVIEW (raw uint views of packed formats, uncompressed images, the compression-control extension) is off unless a profile's option turns it on:
only Xenoblade Chronicles: Definitive Edition's profile has the option, and the sources read it with a default of 0 at every site."""
import re
import subprocess
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
VK = REPO / 'dm/gfx/vk_android'
XC = REPO / 'dm/games/0100FF500E34A000/game.tsv'


class RawViewGate(unittest.TestCase):
    def test_only_xc_profile_sets_it(self):
        out = subprocess.run(['git', 'grep', '-l', 'DM_VK_UBWC_RAWVIEW', '--', 'dm/games/*/game.tsv'], cwd=REPO, capture_output=True, text=True).stdout.split()
        self.assertEqual(out, ['dm/games/0100FF500E34A000/game.tsv'])
        rows = XC.read_text(encoding='utf-8')
        self.assertRegex(rows, r'(?m)^option\tDM_VK_UBWC_RAWVIEW\t[^\t]+\t[^\t]+\trestart$')
        self.assertRegex(rows, r'(?m)^recommend\tany\toption\.DM_VK_UBWC_RAWVIEW=on$')

    def test_sources_default_off(self):
        tex = (VK / 'vka_tex.c').read_text(encoding='utf-8')
        self.assertRegex(tex, r'static int rawview_on\(void\) \{ return VKA_ENV\("DM_VK_UBWC_RAWVIEW", 0\); \}')
        self.assertEqual(len(re.findall(r'DM_VK_UBWC_RAWVIEW", ', tex)), 1, 'one read, through rawview_on')
        self.assertIn('if (rawview_on() && (v == VK_FORMAT_B10G11R11_UFLOAT_PACK32', tex, 'the class_twin rows')
        self.assertIn('if (nfl > 1 && f->kind <= 2 && rawview_on())', tex, 'the uncompressed images')
        dev = (VK / 'vka_dev.c').read_text(encoding='utf-8')
        self.assertIn('int x_icc = icc_env && atoi(icc_env) && has_ext(', dev, 'the device extension')
        self.assertIn('"DM_VK_UBWC_RAWVIEW"', (VK / 'vka_ctl.c').read_text(encoding='utf-8'), 'restart-only table')


if __name__ == '__main__':
    unittest.main()
