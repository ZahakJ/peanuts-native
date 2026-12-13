"""A submission's GPU time goes to the frame the game submitted it in (vka_exec.c vka_rp_sub_begin: g_job_frame, which the replay worker sets per job through
vka_exec_sub_frame), not to the frame the game is at when the worker records it (g_frame), behind DM_VK_GPU_TIME_JOB, a default gate (vka_dgates.h). The worker runs about a
frame behind, so with g_frame two submissions recorded during one game frame both counted there and the frame before read no GPU time."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EXEC = ROOT / 'dm/gfx/vk_android/vka_exec.c'
GATES = ROOT / 'dm/gfx/vk_android/vka_dgates.h'


class GpuTimeFrame(unittest.TestCase):
    def setUp(self):
        s = EXEC.read_text(encoding='utf-8')
        self.begin = s[s.index('void vka_rp_sub_begin('):]
        self.begin = self.begin[:self.begin.index('\n}\n')]

    def test_booked_to_the_job_frame(self):
        b = self.begin
        self.assertIn('uint64_t gf = g_job_frame_set && VKA_ENV("DM_VK_GPU_TIME_JOB", 1) ? g_job_frame : g_frame;', b)
        self.assertIn('g_slot_frame[k] = gf;', b)
        self.assertIn('gpu_tag_begin(gf);', b)
        self.assertNotRegex(b, r'g_slot_frame\[k\] = g_frame;')

    def test_a_default_gate(self):
        self.assertRegex(GATES.read_text(encoding='utf-8'), r'X\("DM_VK_GPU_TIME_JOB", \d+u, 0\)')


if __name__ == '__main__':
    unittest.main()
