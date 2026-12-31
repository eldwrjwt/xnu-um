# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest

from check_windowserver_metal import assess


class WindowServerMetalTest(unittest.TestCase):
    prefix = "2026-12-22 20:37:20.159 Df WindowServer[127:1c3] "
    metal = prefix + "[com.apple.SkyLight:default] Metal compositor activated."
    opened = prefix + "UMMetal: slot 2 opened by pid 127 (WindowServer)"
    drew = ("metald: activity 10.1 s, slot 2 (pid 127): 3 CBs (0 same shape as the slot's previous one), "
            "exec 5 ms, 3 passes (largest 64x32), 3 draws, 12 vertices, 0.1 Mpx")

    def test_own_compositor_and_render_work(self):
        self.assertTrue(assess([self.metal, self.drew, self.opened], 127)[0])

    def test_requires_matching_slot_pid_and_draws(self):
        for evidence in (self.drew.replace("127", "319"), self.drew.replace("slot 2", "slot 1"),
                         self.drew.replace("3 draws", "0 draws"), ""):
            with self.subTest(evidence=evidence):
                self.assertFalse(assess([self.metal, self.opened, evidence], 127)[0])
        self.assertFalse(assess([self.metal, self.drew], 127)[0])

    def test_later_software_fallback(self):
        fallback = self.metal.replace("Metal", "Software").replace("20.159", "21.000")
        self.assertFalse(assess([fallback, self.opened, self.drew, self.metal], 127)[0])


if __name__ == "__main__":
    unittest.main()
