"""Screen geometry for the floating Ghost controls, without a display or Tk."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
from nexus_ghost_float import FloatPosition


class FloatPositionTest(unittest.TestCase):
    guest = (100, 50, 1380, 850)
    work = (0, 0, 1600, 1000)

    def setUp(self):
        self.position = FloatPosition()

    def test_default_docks_and_collapse(self):
        place = self.position.place
        self.assertEqual(place(self.guest, self.work, 600, 100), (440, 660))
        self.assertEqual(place(self.guest, self.work, 600, 300), (440, 460))
        self.assertEqual(place(self.guest, self.work, 150, 48), (665, 712))
        self.assertEqual(place(self.guest, self.work, 600, 100, top=True), (440, 94))

    def test_short_guest_gives_up_insets_before_leaving_guest(self):
        guest = (20, 30, 620, 150)
        self.assertEqual(self.position.place(guest, self.work, 400, 100), (120, 30))
        self.assertEqual(self.position.place(guest, self.work, 400, 100, True), (120, 50))

    def test_negative_monitor_and_partly_visible_guest(self):
        work = (-1920, -1080, 0, -40)
        guest = (-2400, -1200, -1400, 200)
        self.assertEqual(self.position.place(guest, work, 600, 100), (-1920, -140))
        self.assertEqual(self.position.place(guest, work, 600, 100, True), (-1920, -1080))
        self.assertEqual(self.position.drag(40, -1300, guest, work, 600, 100), (-600, -1080))
        self.assertEqual(self.position.place(guest, work, 600, 100), (-600, -1080))

    def test_drag_follows_guest_and_keeps_bottom_center_through_resize(self):
        self.position.drag(305, 400, self.guest, self.work, 601, 120)
        place = self.position.place
        moved = (200, 20, 1480, 820)
        self.assertEqual(place(moved, self.work, 601, 120), (405, 370))
        self.assertEqual(place(moved, self.work, 601, 300), (405, 190))
        self.assertEqual(place(moved, self.work, 150, 48), (630, 442))
        self.assertEqual(place(moved, self.work, 601, 120), (405, 370))
        self.position.reset()
        self.assertEqual(place(moved, self.work, 600, 100, True), (540, 64))

    def test_expanding_at_edge_does_not_lose_dragged_position(self):
        self.position.drag(-100, 10, self.guest, self.work, 150, 48)
        self.assertEqual(self.position.place(self.guest, self.work, 600, 300), (0, 0))
        self.assertEqual(self.position.place(self.guest, self.work, 150, 48), (0, 10))

    def test_avoid_uses_opposite_dock_only_when_close(self):
        args = self.guest, self.work, 600, 100
        place = self.position.place
        self.assertEqual(place(*args, avoid=(750, 780)), (440, 94))
        self.assertEqual(place(*args, avoid=(750, 790)), (440, 660))
        self.assertEqual(place(*args, top=True, avoid=(440, 100)), (440, 660))
        self.assertEqual(place(*args, top=True), (440, 94))

    def test_avoid_does_not_change_dragged_position(self):
        args = self.guest, self.work, 600, 100
        self.position.drag(350, 100, *args)
        self.assertEqual(self.position.place(*args, avoid=(750, 150)), (440, 660))
        self.assertEqual(self.position.place(*args), (350, 100))

    def test_avoid_can_slide_sideways_on_short_screen(self):
        work = (0, 0, 1000, 120)
        x, y = self.position.place(work, work, 300, 120, avoid=(500, 60))
        self.assertTrue(0 <= x <= 700 and y == 0)
        self.assertTrue(x + 300 <= 476 or x >= 524)

    def test_no_clear_spot_keeps_preferred_position(self):
        work = (0, 0, 320, 140)
        self.assertEqual(self.position.place(work, work, 300, 120, avoid=(160, 70)), (10, 0))


if __name__ == '__main__':
    unittest.main()
