#!/usr/bin/env python
# License: GPL v3 Copyright: 2026, Sasha Shlemov <shlemovalex@gmail.com>

from contextlib import ExitStack
from unittest import TestCase
from unittest.mock import patch


class TestDebugConfig(TestCase):
    def render_report(self, windows: bool) -> str:
        from kitty import debug_config as dc

        class Font:
            def identify_for_debug(self) -> str:
                return 'Test Mono\n/path/to/test-font.ttf'

        opts = dc.defaults
        with ExitStack() as stack:
            for name, value in (
                ('is_windows', windows), ('is_macos', False),
                ('version', lambda **kw: 'kitty test'),
                ('issue_data', lambda: ''),
                ('gpu_driver_version_string', lambda: 'test GPU'),
                ('current_fonts', lambda: {'medium': Font()}),
                ('kitty_exe', lambda: 'kitty'),
                ('glfw_get_system_color_theme', lambda: 'dark'),
                ('compare_opts', lambda *args: None),
            ):
                stack.enter_context(patch.object(dc, name, value))
            uname = stack.enter_context(patch.object(dc.os, 'uname', create=True))
            portable_uname = stack.enter_context(patch.object(dc.platform, 'uname'))
            compositor = stack.enter_context(patch.object(dc, 'compositor_name'))
            if windows:
                uname.side_effect = AttributeError("module 'os' has no attribute 'uname'")
                portable_uname.return_value = ('Windows', 'test-host', '11', 'test-build', 'AMD64', 'processor')
                compositor.side_effect = AssertionError('Windows has no X11/Wayland compositor')
            else:
                uname.return_value = ('Linux', 'test-host', 'test-release', 'test-version', 'x86_64')
                portable_uname.side_effect = AssertionError('Preserve the Unix system description')
                compositor.return_value = 'X11'
            report = dc.debug_config(opts)
            if windows:
                uname.assert_not_called()
                portable_uname.assert_called_once_with()
                compositor.assert_not_called()
            else:
                uname.assert_called_once_with()
                portable_uname.assert_not_called()
                compositor.assert_called_once_with()
        self.assertIn('Fonts:', report)
        self.assertIn('Test Mono', report)
        self.assertIn('Paths:', report)
        return report

    def test_windows_debug_config(self) -> None:
        report = self.render_report(True)
        self.assertIn('Windows test-host 11 test-build AMD64', report)
        self.assertNotIn('AMD64 processor', report)
        self.assertIn('Windows', report.split('Running under:', 1)[1].splitlines()[0])

    def test_unix_debug_config(self) -> None:
        report = self.render_report(False)
        self.assertIn('Linux test-host test-release test-version x86_64', report)
        self.assertIn('X11', report.split('Running under:', 1)[1].splitlines()[0])
