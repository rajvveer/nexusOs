"""Exercise Ghost corner clipping on mocks and a withdrawn Tk window."""
import ctypes as c
from ctypes import wintypes as w
from pathlib import Path
import sys
import unittest
from unittest.mock import MagicMock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost_glass as glass


class GlassTest(unittest.TestCase):
    def setUp(self):
        self.user, self.gdi, self.reg = MagicMock(), MagicMock(), MagicMock()
        self.reg.QueryValueEx.return_value = (1, 4)
        self.gdi.CreateRoundRectRgn.return_value = 57
        libs = dict(user32=self.user, gdi32=self.gdi)
        for p in (patch.object(glass, 'sys', MagicMock(platform='win32')),
                  patch.object(glass, '_system', side_effect=libs.__getitem__),
                  patch.dict(sys.modules, winreg=self.reg)):
            p.start()
            self.addCleanup(p.stop)

    def test_only_clip_the_foreground_and_reuse_on_moves(self):
        effect = glass.Glass()
        self.assertFalse(effect.opaque)
        effect.apply(101, -600, 200, 500, 66, 33)
        effect.apply(101, 0, 300, 500, 66, 33)
        self.gdi.CreateRoundRectRgn.assert_called_once_with(0, 0, 501, 67, 66, 66)
        self.user.SetWindowRgn.assert_called_once()
        hwnd, region, redraw = self.user.SetWindowRgn.call_args.args
        self.assertEqual((hwnd.value, region.value, redraw), (101, 57, True))
        self.gdi.DeleteObject.assert_not_called()
        effect.hide()
        effect.apply(101, 0, 300, 500, 66, 33)
        effect.apply(101, 0, 300, 150, 48, 33)
        self.gdi.CreateRoundRectRgn.assert_called_with(0, 0, 151, 49, 48, 48)
        effect.apply(102, 0, 300, 150, 48, 33)
        effect.close()
        effect.close()
        effect.apply(102, 0, 300, 500, 66, 33)
        self.assertEqual(self.user.SetWindowRgn.call_count, 4)
        self.user.CreateWindowExW.assert_not_called()
        self.user.SetWindowPos.assert_not_called()
        self.user.ShowWindow.assert_not_called()
        self.user.DestroyWindow.assert_not_called()

    def test_high_contrast(self):
        def high_contrast(action, size, data, flags):
            c.cast(data, c.POINTER(glass._HighContrast)).contents.flags = 1
            return True

        self.user.SystemParametersInfoW.side_effect = high_contrast
        self.assert_solid()
        self.reg.OpenKey.assert_not_called()

    def test_transparency_off(self):
        self.reg.QueryValueEx.return_value = (0, 4)
        self.assert_solid()

    def test_inaccessible_preferences(self):
        self.reg.OpenKey.side_effect = PermissionError()
        self.assert_solid()

    def assert_solid(self):
        effect = glass.Glass()
        self.assertTrue(effect.opaque)
        effect.apply(101, 0, 0, 500, 66, 33)
        self.user.SetWindowRgn.assert_called_once()

    def test_missing_system_library(self):
        with patch.object(glass, '_system', side_effect=OSError()):
            effect = glass.Glass()
        self.assertTrue(effect.opaque)
        effect.apply(101, 0, 0, 500, 66, 33)
        effect.close()
        self.user.SetWindowRgn.assert_not_called()

    def test_failed_region_is_released_and_retried(self):
        effect = glass.Glass()
        self.user.SetWindowRgn.side_effect = [0, 1]
        effect.apply(101, 0, 0, 500, 66, 33)
        effect.apply(101, 0, 0, 500, 66, 33)
        self.assertEqual(self.user.SetWindowRgn.call_count, 2)
        self.gdi.DeleteObject.assert_called_once()
        self.assertEqual(self.gdi.DeleteObject.call_args.args[0].value, 57)


@unittest.skipUnless(sys.platform == 'win32', 'Requires Windows')
class HiddenWindowTest(unittest.TestCase):
    def test_tk_color_key_and_alpha_survive_clipping(self):
        try:
            import tkinter as tk
        except ImportError:
            self.skipTest('Tk not installed')
        root = tk.Tk()
        root.withdraw()
        self.addCleanup(root.destroy)
        root.overrideredirect(True)
        root.attributes('-transparentcolor', '#010203')
        root.geometry('500x66')
        effect = glass.Glass()
        self.addCleanup(effect.close)
        user = glass._system('user32')
        user.GetAncestor.restype = w.HWND
        gdi = glass._system('gdi32')
        gdi.CreateRectRgn.restype = w.HRGN
        region = w.HRGN(gdi.CreateRectRgn(0, 0, 0, 0))
        self.addCleanup(gdi.DeleteObject, region)
        for alpha in (1.0, .88):
            with self.subTest(alpha=alpha):
                root.attributes('-alpha', alpha)
                root.update_idletasks()
                win = w.HWND(user.GetAncestor(w.HWND(root.winfo_id()), 2))  # GA_ROOT
                self.assertFalse(user.IsWindowVisible(win))
                effect.apply(win.value, 0, 0, 500, 66, 33)
                root.update_idletasks()
                bounds = w.RECT()
                self.assertEqual(user.GetWindowRgn(win, region), 3)  # COMPLEXREGION
                gdi.GetRgnBox(region, c.byref(bounds))
                self.assertEqual((bounds.right, bounds.bottom), (500, 66))
                for x, y in ((0, 0), (0, 65), (499, 0), (499, 65)):
                    self.assertFalse(gdi.PtInRegion(region, x, y))
                for x, y in ((0, 33), (499, 33), (250, 0), (250, 65)):
                    self.assertTrue(gdi.PtInRegion(region, x, y))
                key, opacity, flags = w.DWORD(), c.c_ubyte(), w.DWORD()
                self.assertTrue(user.GetLayeredWindowAttributes(
                    win, c.byref(key), c.byref(opacity), c.byref(flags)))
                self.assertEqual(flags.value, 3)  # LWA_COLORKEY | LWA_ALPHA
                self.assertEqual(key.value, 0x030201)
                self.assertEqual(opacity.value, round(255 * alpha))
                self.assertFalse(user.IsWindowVisible(win))
                effect.hide()


if __name__ == '__main__':
    unittest.main()
