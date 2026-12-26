"""Native Ghost backdrop contracts. Only mocks receive SWP_SHOWWINDOW."""
import ctypes as c
from pathlib import Path
import sys
import unittest
from unittest.mock import MagicMock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'arch/x86_64'))
import nexus_ghost_glass as glass


class GlassTest(unittest.TestCase):
    def setUp(self):
        self.user, self.gdi, self.dwm, kernel = (MagicMock() for _ in range(4))
        self.libs = dict(user32=self.user, gdi32=self.gdi, dwmapi=self.dwm, kernel32=kernel)
        self.reg = MagicMock()
        self.reg.QueryValueEx.return_value = (1, 4)
        self.user.CreateWindowExW.return_value = 23
        self.gdi.GetStockObject.return_value = 4
        self.gdi.CreateRoundRectRgn.return_value = 57
        self.dwm.DwmSetWindowAttribute.return_value = 0
        self.dwm.DwmExtendFrameIntoClientArea.return_value = 0
        kernel.GetModuleHandleW.return_value = 15
        self.system = MagicMock(platform='win32')
        self.system.getwindowsversion.return_value.build = 22621
        for p in (patch.object(glass, 'sys', self.system),
                  patch.object(glass, '_system', side_effect=self.libs.__getitem__),
                  patch.dict(sys.modules, winreg=self.reg),
                  patch.object(c, 'WINFUNCTYPE', getattr(c, 'WINFUNCTYPE', c.CFUNCTYPE),
                               create=True)):
            p.start()
            self.addCleanup(p.stop)

    def make(self):
        effect = glass.Glass()
        self.addCleanup(effect.close)
        return effect

    def test_move_hide_remap_and_resize(self):
        effect = self.make()
        self.assertFalse(effect.opaque)
        effect.apply(101, -600, 200, 500, 100, 12)
        ex, _, _, style, *_ = self.user.CreateWindowExW.call_args.args
        self.assertEqual(ex & 0x080000A8, 0x080000A8)
        self.assertFalse(style & 0x10000000)  # Initially hidden.
        self.assertTrue(style & 0x08000000)  # Disabled.
        panel, after, *args = self.user.SetWindowPos.call_args.args
        self.assertEqual((panel.value, after.value), (23, 101))
        self.assertEqual(args, [-600, 200, 500, 100, 0x50])
        self.assertEqual(self.user.SetWindowRgn.call_count, 2)
        self.gdi.CreateRoundRectRgn.assert_called_with(0, 0, 501, 101, 24, 24)
        self.gdi.DeleteObject.assert_not_called()
        effect.hide()
        self.assertEqual(self.user.ShowWindow.call_args.args[1], 0)
        effect.apply(101, 0, 300, 500, 100, 12)
        self.assertEqual(self.user.SetWindowPos.call_count, 2)
        self.assertEqual(self.user.SetWindowRgn.call_count, 2)
        effect.apply(101, 0, 300, 150, 48, 30)
        self.gdi.CreateRoundRectRgn.assert_called_with(0, 0, 151, 49, 48, 48)
        self.assertEqual(self.user.SetWindowRgn.call_count, 4)
        self.user.CreateWindowExW.assert_called_once()
        effect.close()
        effect.close()
        self.user.DestroyWindow.assert_called_once()
        self.user.UnregisterClassW.assert_called_once()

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

    def assert_solid(self):
        effect = self.make()
        self.assertTrue(effect.opaque)
        effect.apply(101, 0, 0, 150, 48, 15)
        self.user.SetWindowRgn.assert_called_once()
        self.user.CreateWindowExW.assert_not_called()

    def test_older_windows_clips_without_dwm(self):
        self.system.getwindowsversion.return_value.build = 19045
        self.make().apply(101, 0, 0, 150, 48, 15)
        self.user.SetWindowRgn.assert_called_once()
        self.user.CreateWindowExW.assert_not_called()

    def test_failed_region_is_released(self):
        self.user.SetWindowRgn.return_value = 0
        self.make().apply(101, 0, 0, 150, 48, 15)
        self.assertEqual(self.gdi.DeleteObject.call_args.args[0].value, 57)
        self.user.CreateWindowExW.assert_not_called()

    def test_dwm_failure_cleans_up_and_preserves_clipping(self):
        self.dwm.DwmSetWindowAttribute.return_value = -1
        effect = self.make()
        effect.apply(101, 0, 0, 150, 48, 15)
        effect.apply(101, 0, 0, 500, 120, 15)
        self.user.CreateWindowExW.assert_called_once()
        self.user.SetWindowPos.assert_not_called()
        self.user.DestroyWindow.assert_called_once()
        self.user.UnregisterClassW.assert_called_once()
        self.assertEqual(self.user.SetWindowRgn.call_count, 2)


@unittest.skipUnless(sys.platform == 'win32', 'Requires Windows')
class HiddenWindowTest(unittest.TestCase):
    def test_hidden_backdrop(self):
        effect = glass.Glass()
        self.addCleanup(effect.close)
        if effect.opaque or sys.getwindowsversion().build < 22621:
            self.skipTest('System backdrop unavailable or disabled')
        self.assertTrue(effect._create())
        win = glass.w.HWND(effect._window)
        user = effect._user
        self.assertFalse(user.IsWindowVisible(win))
        self.assertFalse(user.IsWindowEnabled(win))
        self.assertEqual(user.SendMessageW(win, 0x84, 0, 0), -1)  # HTTRANSPARENT
        self.assertEqual(user.SendMessageW(win, 0x21, 0, 0), 3)  # MA_NOACTIVATE
        material = c.c_int()
        self.assertEqual(effect._dwm.DwmGetWindowAttribute(
            win, 38, c.byref(material), c.sizeof(material)), 0)
        self.assertEqual(material.value, 3)
        self.assertTrue(effect._clip(win.value, 648, 120, 20))
        bounds = glass.w.RECT()
        self.assertEqual(user.GetWindowRgnBox(win, c.byref(bounds)), 3)  # COMPLEXREGION
        self.assertEqual((bounds.right, bounds.bottom), (648, 120))
        self.assertFalse(user.IsWindowVisible(win))
        effect.close()
        self.assertFalse(user.IsWindow(win))


if __name__ == '__main__':
    unittest.main()
