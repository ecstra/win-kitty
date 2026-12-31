#!/usr/bin/env python
# License: GPL v3 Copyright: 2026, Kovid Goyal <kovid at kovidgoyal.net>

import ctypes
import io
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from contextlib import contextmanager, redirect_stdout, suppress
from types import SimpleNamespace
from unittest.mock import patch

from kitty.constants import kitty_base_dir, kitty_exe

from .base import BaseTest, is_windows, parse_bytes

only_on_windows = unittest.skipUnless(is_windows, 'checks features that were missing on Windows')
AF_UNIX = 1  # Winsock's, which CPython does not define on Windows


def once_free(use, path: str, timeout: float = 10):
    # Windows refuses a file for as long as the program that made it, or a virus
    # scanner after it, has it open, which is a moment longer than it takes to appear
    end = time.monotonic() + timeout
    while True:
        try:
            return use(path)
        except PermissionError:
            if time.monotonic() > end:
                raise
            time.sleep(0.01)


def silent_wav(seconds: float, format_tag: int = 1, bits: int = 16) -> bytes:
    samples = bytes(int(8000 * seconds) * bits // 8)
    fmt = struct.pack('<HHIIHH', format_tag, 1, 8000, 1000 * bits, bits // 8, bits)
    chunks = b'WAVEfmt ' + struct.pack('<I', len(fmt)) + fmt + b'data' + struct.pack('<I', len(samples)) + samples
    return b'RIFF' + struct.pack('<I', len(chunks)) + chunks


class FakeAtexit:

    def __init__(self) -> None:
        self.unlinked: list[str] = []

    def unlink(self, path: str) -> None:
        self.unlinked.append(path)


class sockaddr_un(ctypes.Structure):
    _fields_ = [('sun_family', ctypes.c_ushort), ('sun_path', ctypes.c_char * 108)]


def winsock() -> ctypes.WinDLL:
    socket.socket().close()  # Python's socket module has started Winsock
    ws2 = ctypes.WinDLL('ws2_32')
    ws2.socket.restype = ctypes.c_size_t
    ws2.connect.argtypes = [ctypes.c_size_t, ctypes.c_void_p, ctypes.c_int]
    ws2.closesocket.argtypes = [ctypes.c_size_t]
    return ws2


def connects_over_unix_socket(path: str) -> bool:
    # CPython cannot make an AF_UNIX socket on Windows, so the client is
    # Winsock's own, as kitten @ dials it
    ws2 = winsock()
    s = ws2.socket(AF_UNIX, socket.SOCK_STREAM, 0)
    addr = sockaddr_un(AF_UNIX, os.fsencode(path))
    try:
        return ws2.connect(s, ctypes.byref(addr), ctypes.sizeof(addr)) == 0
    finally:
        ws2.closesocket(s)


@only_on_windows
class WindowsFeaturesTest(BaseTest):

    def test_listen_on_unix_socket(self):
        from kitty.boss import listen_on
        with tempfile.TemporaryDirectory() as tdir:
            path = os.path.join(tdir, 'kitty.sock')
            atexit = FakeAtexit()
            fd, spec = listen_on(f'unix:{path}', atexit)  # type: ignore[arg-type]
            try:
                self.assertEqual(spec, f'unix:{path}')
                self.assertEqual(atexit.unlinked, [path])
                self.assertTrue(os.path.exists(path))
                self.assertTrue(connects_over_unix_socket(path))
            finally:
                winsock().closesocket(fd)
                os.unlink(path)

    def test_abstract_unix_socket_says_why(self):
        from kitty.boss import listen_on
        with self.assertRaises(ValueError) as cm:
            listen_on('unix:@kitty', FakeAtexit())  # type: ignore[arg-type]
        self.assertIn('abstract', str(cm.exception).lower())

    def test_dragged_file_links_name_windows_paths(self):
        from kitty.utils import windows_file_url
        host = socket.gethostname()
        for url, expected in (
            ('file:///C:/Users/me/a%20b.txt', 'file:///C:/Users/me/a%20b.txt'),
            ('file://localhost/D:/x.txt', 'file:///D:/x.txt'),
            (f'file://{host}/c/Users/me/x.txt', 'file:///C:/Users/me/x.txt'),
            (f'file://{host.upper()}/c/Users/me', 'file:///C:/Users/me'),
            ('file:///cygdrive/d/work/notes.md', 'file:///D:/work/notes.md'),
            ('file:///c', 'file:///C:/'),
            ('file://another-machine/C:/x.txt', 'file://another-machine/C:/x.txt'),
            ('file:///home/me/x.txt', 'file:///home/me/x.txt'),
            ('https://example.com/a%20b', 'https://example.com/a%20b'),
        ):
            with self.subTest(url=url):
                self.assertEqual(windows_file_url(url), expected)
        # A shell's runtime knows where its own paths lie, /tmp on the temp
        # folder for Git Bash among them, so the mapping is the runtime's
        mounts = {'/home/me/notes.txt': 'C:\\msys64\\home\\me\\notes.txt', '/tmp/a b': 'C:\\Users\\me\\AppData\\Local\\Temp\\a b'}

        def windows_path_of(path: str) -> str:
            return mounts.get(path, '')

        for url, expected in (
            (f'file://{host}/home/me/notes.txt', 'file:///C:/msys64/home/me/notes.txt'),
            ('file:///tmp/a%20b', 'file:///C:/Users/me/AppData/Local/Temp/a%20b'),
            ('file:///etc/unknown', 'file:///etc/unknown'),
            ('file:///mnt/c/Users/me/x.txt', 'file:///C:/Users/me/x.txt'),
            ('file:///c/Users/me', 'file:///C:/Users/me'),
        ):
            with self.subTest(url=url):
                self.assertEqual(windows_file_url(url, windows_path_of), expected)

    def test_posix_paths_come_from_the_shells_own_runtime(self):
        import shutil
        import tempfile

        from kitty.utils import posix_path_converter
        python = shutil.which('python')
        bash = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(python))), 'usr', 'bin', 'bash.exe') if python else ''
        convert = posix_path_converter(bash) if bash and os.path.exists(bash) else None
        if convert is None:
            self.skipTest('no MSYS2 bash beside the Python running the tests')
        self.assertIsNone(posix_path_converter(os.path.join(os.environ['SystemRoot'], 'System32', 'cmd.exe')))
        root = os.path.dirname(os.path.dirname(os.path.dirname(bash)))
        self.assertEqual(os.path.normcase(convert('/usr/bin')), os.path.normcase(os.path.join(root, 'usr', 'bin')))
        self.assertIn(os.path.normcase(convert('/tmp')), (os.path.normcase(os.path.join(root, 'tmp')), os.path.normcase(tempfile.gettempdir())))
        # A shell started through msys2_shell.cmd, in the MSYS2 folder itself
        through_script = posix_path_converter(os.path.join(root, 'msys2_shell.cmd'))
        self.assertIsNotNone(through_script)
        assert through_script is not None
        self.assertEqual(os.path.normcase(through_script('/usr/bin')), os.path.normcase(os.path.join(root, 'usr', 'bin')))

    def test_listen_on_tmp_lands_in_the_temp_folder(self):
        from kitty.main import expand_listen_on
        # The user's own temp folder, whatever TMP an MSYS2 shell set, as kitten takes it
        with tempfile.TemporaryDirectory() as tdir, patch.dict(os.environ, {'LOCALAPPDATA': tdir, 'TMP': os.path.join(tdir, 'msys64', 'tmp')}):
            self.assertEqual(expand_listen_on('unix:/tmp/mykitty', False, {}), f'unix:{os.path.join(tdir, "Temp", "mykitty")}')

    def test_listen_on_a_missing_folder_says_so(self):
        from kitty.boss import listen_on
        with tempfile.TemporaryDirectory() as tdir:
            path = os.path.join(tdir, 'missing', 'kitty.sock')
            with self.assertRaises(ValueError) as cm:
                listen_on(f'unix:{path}', FakeAtexit())  # type: ignore[arg-type]
            self.assertIn('does not exist', str(cm.exception))

    def test_plus_commands_handing_off_to_kitten_keep_its_exit_code(self):
        exe = os.path.join(os.path.dirname(kitty_exe()), 'kitty-console.exe')

        def run(*args: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run([exe] + list(args), capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL)

        p = run('+shebang', 'C:/nope/missing.py')
        self.assertEqual(p.returncode, 1, p.stderr)
        p = run('+kitten', 'clipboard', '--no such option')
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertIn('--no such option', p.stderr)

    def test_plus_commands_handing_off_to_kitten_keep_accented_letters(self):
        try:
            'é'.encode('mbcs')
        except UnicodeEncodeError:
            self.skipTest('the ANSI code page here has no é')
        exe = os.path.join(os.path.dirname(kitty_exe()), 'kitty-console.exe')
        p = subprocess.run([exe, '+kitten', 'clipboard', '--Café'], capture_output=True, encoding='utf-8', errors='replace',
                           timeout=60, stdin=subprocess.DEVNULL)
        self.assertIn('--Café', p.stderr)

    def test_help_from_another_terminal_lists_every_option(self):
        exe = os.path.join(os.path.dirname(kitty_exe()), 'kitty-console.exe')
        p = subprocess.run([exe, '--help'], capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn('--listen-on', p.stdout)
        self.assertNotIn('\x1b', p.stdout)

    def test_help_in_a_console_prints_without_a_pager(self):
        from kitty.cli import parse_args

        class Console(io.StringIO):
            def isatty(self) -> bool:
                return True

            def fileno(self) -> int:
                return 1

        out = Console()
        with redirect_stdout(out), patch('subprocess.Popen', side_effect=AssertionError('Windows has no pager for the help')):
            with self.assertRaises(SystemExit):
                parse_args(['--help'])
        self.assertIn('--listen-on', out.getvalue())

    def test_images_load_from_paths_with_letters_outside_ascii(self):
        # Programs send image paths as UTF-8, which the C runtime's narrow open
        # read in the ANSI code page, opening a different name
        from .graphics import load_helpers

        s, g, pl, sl = load_helpers(self)
        data = os.urandom(32 * 1024)
        with tempfile.TemporaryDirectory() as tdir:
            folder = os.path.join(tdir, 'café ünï')
            os.mkdir(folder)
            path = os.path.join(folder, 'imágé.rgba')
            with open(path, 'wb') as f:
                f.write(data)
            sl(path, s=1024, v=8, t='f', expecting_data=data)

    def test_open_in_kitty_passes_the_folder_including_a_drive_root(self):
        # The C runtime reads a backslash before a closing quote as an escaped
        # quote, and a drive's root, as Explorer hands it over, ends in one
        import re

        shell32 = ctypes.WinDLL('shell32')
        shell32.CommandLineToArgvW.restype = ctypes.POINTER(ctypes.c_wchar_p)
        shell32.CommandLineToArgvW.argtypes = [ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_int)]
        kernel32 = ctypes.WinDLL('kernel32')
        kernel32.LocalFree.argtypes = [ctypes.c_void_p]

        def argv_of(cmdline: str) -> list[str]:
            n = ctypes.c_int()
            p = shell32.CommandLineToArgvW(cmdline, ctypes.byref(n))
            try:
                return [p[i] for i in range(n.value)]
            finally:
                kernel32.LocalFree(p)

        with open(os.path.join(kitty_base_dir, 'packaging', 'windows', 'kitty.iss'), encoding='utf-8') as f:
            iss = f.read()
        verbs = re.findall(r'Subkey: "Software\\Classes\\([^"]+?)\\shell\\kitty\\command";.*?ValueData: "(.*?)"; Tasks', iss)
        self.ae(sorted(k for k, v in verbs), ['Directory', 'Directory\\Background', 'Drive'])
        for key, value in verbs:
            for folder in ('D:\\', r'C:\Users\me', r'C:\Program Files\some app'):
                cmdline = value.replace('""', '"').replace('{app}', r'C:\Program Files\kitty').replace('%V', folder)
                argv = argv_of(cmdline)
                self.ae(argv[-2], '--directory', cmdline)
                self.ae(os.path.normcase(os.path.abspath(argv[-1])), os.path.normcase(folder), f'{key}: {cmdline}')

    def test_swapping_stderr_moves_the_handle_programs_inherit(self):
        # kitty.exe is a GUI program, whose C runtime leaves the process's
        # standard handles alone on dup2, so a program started after a test
        # swapped stderr and back inherited a closed handle
        import msvcrt

        kernel32 = ctypes.WinDLL('kernel32')
        kernel32.GetStdHandle.restype = ctypes.c_void_p
        with tempfile.TemporaryFile() as f:
            orig = os.dup(2)
            os.dup2(f.fileno(), 2)
            try:
                self.ae(kernel32.GetStdHandle(-12), msvcrt.get_osfhandle(2))
            finally:
                os.dup2(orig, 2)
                os.close(orig)
        self.ae(kernel32.GetStdHandle(-12), msvcrt.get_osfhandle(2))

    def test_saved_sessions_keep_the_windows_folder_of_an_msys2_shell(self):
        # An MSYS2 shell reports its folder at the prompt as a POSIX path, which
        # no Windows program can start in
        from types import SimpleNamespace

        from kitty.window import Window

        window = SimpleNamespace(
            get_cwd_of_child=lambda oldest=False: r'C:\Users\me\proj',
            screen=SimpleNamespace(last_reported_cwd=f'file://{socket.gethostname()}/home/me/proj'.encode()),
            at_prompt=True,
            child_is_remote=False,
            child=SimpleNamespace(cwd='C:\\'),
        )
        self.ae(Window.cwd_for_serialization.fget(window), r'C:\Users\me\proj')

    def test_program_names_drop_the_exe(self):
        # Tab titles show nvim, and the ssh checks know ssh.exe as ssh
        from kittens.ssh.utils import is_kitten_cmdline
        from kitty.utils import program_name

        for path, name in (
            (r'C:\Program Files\Neovim\bin\nvim.exe', 'nvim'),
            ('nvim', 'nvim'),
            (r'C:\Windows\System32\OpenSSH\ssh.EXE', 'ssh'),
            ('archive.exe.old', 'archive.exe.old'),
        ):
            self.ae(program_name(path), name)
        self.assertTrue(is_kitten_cmdline([r'C:\kitty\bin\kitten.exe', 'ssh', 'host']))

    def test_programs_carry_their_product_and_version(self):
        # Code signing asks every signed file to name its product and version,
        # read here as Explorer's file properties read them
        from kitty.constants import kitten_exe, str_version

        version = ctypes.WinDLL('version')
        version.GetFileVersionInfoSizeW.argtypes = [ctypes.c_wchar_p, ctypes.c_void_p]
        version.GetFileVersionInfoW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p]
        version.VerQueryValueW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_uint)]

        def details(path: str) -> dict[str, str]:
            size = version.GetFileVersionInfoSizeW(path, None)
            self.assertTrue(size, f'{path} carries no version details')
            buf = ctypes.create_string_buffer(size)
            self.assertTrue(version.GetFileVersionInfoW(path, 0, size, buf))
            ans = {}
            for key in ('ProductName', 'FileDescription', 'FileVersion', 'ProductVersion'):
                p, n = ctypes.c_void_p(), ctypes.c_uint()
                if version.VerQueryValueW(buf, f'\\StringFileInfo\\040904B0\\{key}', ctypes.byref(p), ctypes.byref(n)):
                    ans[key] = ctypes.wstring_at(p, n.value).rstrip('\0')
            return ans

        launcher = os.path.dirname(kitty_exe())
        for exe in (kitty_exe(), os.path.join(launcher, 'kitty-console.exe'), kitten_exe()):
            d = details(exe)
            self.ae(d.get('ProductName'), 'win-kitty', exe)
            self.assertTrue(d.get('FileDescription'), exe)
            self.ae(d.get('FileVersion'), str_version, exe)
            self.ae(d.get('ProductVersion'), str_version, exe)

    def test_kittens_on_this_machine_count_as_local(self):
        # A kitten proves it runs on kitty's machine by an id made from
        # Windows' MachineGuid, see tools/utils/machine_id/windows.go
        import hashlib
        import hmac
        import winreg

        from kitty.machine_id import machine_id

        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\Microsoft\Cryptography', 0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY) as k:
            guid = winreg.QueryValueEx(k, 'MachineGuid')[0].strip()
        salt = 'tty-dnd-protocol-machine-id'
        self.ae(machine_id(salt), hmac.new(salt.encode(), guid.encode(), hashlib.sha256).hexdigest())

    def test_the_quick_access_hotkey_parses(self):
        from kittens.panel.main import hotkey_from_spec
        from kitty.fast_data_types import GLFW_FKEY_F12, GLFW_MOD_ALT, GLFW_MOD_CONTROL, GLFW_MOD_SUPER

        self.ae(hotkey_from_spec('ctrl+alt+grave'), (ord('`'), GLFW_MOD_CONTROL | GLFW_MOD_ALT))
        self.ae(hotkey_from_spec('super+f12'), (GLFW_FKEY_F12, GLFW_MOD_SUPER))
        self.ae(hotkey_from_spec('ctrl+alt+q'), (ord('q'), GLFW_MOD_CONTROL | GLFW_MOD_ALT))
        for off in ('', 'none'):
            self.assertIsNone(hotkey_from_spec(off))
        for bad in ('ctrl+', 'hyperspace+x'):
            with self.assertRaises(ValueError):
                hotkey_from_spec(bad)

    def test_a_hotkey_needs_modifiers_windows_has(self):
        from kittens.panel.main import hotkey_from_spec

        # Dropping the modifier would grab the bare key from every program
        for spec in ('kitty_mod+grave', 'hyper+x', 'meta+x'):
            with self.assertRaises(ValueError, msg=spec):
                hotkey_from_spec(spec)

    def test_kittens_refuse_to_start_in_other_terminals(self):
        # A console of its own, hidden, stands in for Windows Terminal's
        from kitty.constants import kitten_exe

        env = {k: v for k, v in os.environ.items() if k not in ('KITTY_WINDOW_ID', 'KITTY_PID', 'KITTY_LISTEN_ON')}
        p = subprocess.Popen(
            [kitten_exe(), 'unicode_input'], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            _, err = p.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            p.kill()
            _, err = p.communicate()
        self.assertEqual(p.returncode, 1)
        self.assertIn(b'needs to run inside the kitty terminal', err)

    def test_the_quick_access_terminal_has_no_hotkey_unless_set(self):
        from kittens.panel.main import hotkey_from_spec, parse_panel_args
        from kittens.quick_access_terminal.main import definition

        self.assertIsNone(hotkey_from_spec(definition.option_map['hotkey'].defval_as_string))
        args, _ = parse_panel_args(['--hotkey=ctrl+alt+grave'])
        self.ae(args.hotkey, 'ctrl+alt+grave')
        args, _ = parse_panel_args([])
        self.assertIsNone(hotkey_from_spec(args.hotkey))

    def test_opacity_reads_back_what_was_asked_for(self):
        # set_background_opacity +0.1 and the remote control toggle work from
        # what background_opacity_of() reads back, so it has to be the opacity
        # asked for, never the alpha after the acrylic discount, which is 0
        # with blur on (win-kitty issue 3)
        from kitty.fast_data_types import simulate_background_opacity_change as change

        for blur in (0, 1):
            self.set_options({'background_blur': blur})
            for asked in (0.0, 0.1, 0.7, 0.8, 0.95):
                self.assertAlmostEqual(change(asked), asked, places=5, msg=f'blur {blur}')
            self.ae(change(1.0), 1.0)
        # A window that cannot be transparent is opaque whatever was asked for
        self.ae(change(0.7, False), 1.0)

    def test_edit_and_clone_requests_refuse_other_machines(self):
        # A program in a window sends these as escape codes, which the
        # standalone ConPTY and the MSYS2 bridge pass through, and kitty
        # touching a path on another machine has Windows sign in to it with
        # the user's login hash
        from base64 import standard_b64encode

        from kitty.launch import CloneCmd, EditCmd, parse_opts_for_clone

        def msg(cwd: str, *args: str) -> str:
            fields = [('cwd', cwd), *(('a', a) for a in args)]
            return ','.join(f'{k}={standard_b64encode(v.encode()).decode()}' for k, v in fields)

        def edit(cwd: str, *args: str) -> str:
            return msg(cwd, *args) + ',file_inode=1:2:3'

        share = r'\\nohost.invalid\share'
        here = tempfile.gettempdir()
        for m in (
            edit(share, 'x.txt'),
            edit(here, share + r'\x.txt'),
            edit(here, '--cwd', share, 'x.txt'),
            edit(here, '--logo', share + r'\logo.png', 'x.txt'),
            edit(here, r'\\.\COM1'),
        ):
            with self.assertRaises(ValueError, msg=m):
                EditCmd(m, False)
        for args in (['--cwd', share], ['--logo', share + r'\logo.png']):
            with self.assertRaises(ValueError, msg=str(args)):
                parse_opts_for_clone(args)
        with self.assertRaises(ValueError):
            CloneCmd(msg(share))
        # launch() expands variables and ~ before it touches a path, and on
        # every Windows sign in %LOGONSERVER% is \\<computer name>, so a share
        # hidden behind a variable is refused as it will be opened
        with patch.dict(os.environ, {'KITTY_TEST_SHARE': r'\\nohost.invalid'}):
            for m in (
                edit(here, r'--cwd=%KITTY_TEST_SHARE%\s', 'x.txt'),
                edit(here, r'--cwd=$KITTY_TEST_SHARE\s', 'x.txt'),
                edit(here, r'--logo=$KITTY_TEST_SHARE\s\logo.png', 'x.txt'),
            ):
                with self.assertRaises(ValueError, msg=m):
                    EditCmd(m, False)
            with self.assertRaises(ValueError):
                CloneCmd(msg(r'%KITTY_TEST_SHARE%\s'))
        # Paths on this machine still open
        c = EditCmd(edit(here, '--cwd', here, 'x.txt'), True)
        self.ae(c.opts.cwd, here)
        self.ae(CloneCmd(msg(here, '--cwd', here)).cwd, here)

    def test_native_programs_keep_their_graphics_escapes(self):
        # The ConPTY inside Windows renders a screen of its own and drops the
        # escapes it does not know, kitty's graphics protocol among them, so a
        # native nvim drew empty image boxes (win-kitty issue 4). kitty starts
        # programs on Microsoft's standalone ConPTY, which passes them through.
        from kitty import fast_data_types

        launcher = os.path.dirname(kitty_exe())
        for name in ('conpty.dll', 'OpenConsole.exe'):
            if not os.path.exists(os.path.join(launcher, name)):
                self.skipTest(f'{name} is not beside kitty.exe, packaging/windows/fetch-conpty.sh puts it there')
        image = b'\x1b_Ga=T,f=24,s=1,v=1;AAAA\x1b\\'
        # cmd, a console program as nvim is, echoes the escape as it is
        cmd = os.environ.get('COMSPEC') or 'cmd.exe'
        read_fd, write_fd, pty_id = fast_data_types.open_pty(80, 24)
        env = tuple(f'{k}={v}' for k, v in os.environ.items())
        fast_data_types.spawn(pty_id, cmd, os.getcwd(), (cmd, '/d', '/c', f'echo {image.decode()} done'), env)
        out = b''
        while b'done' not in out:
            data = os.read(read_fd, 4096)
            if not data:
                break
            # The pseudo console asks the terminal where its cursor is and what
            # it is before it lets the program's output through
            if b'\x1b[6n' in data:
                os.write(write_fd, b'\x1b[1;1R')
            if b'\x1b[c' in data:
                os.write(write_fd, b'\x1b[?62;c')
            out += data
        self.assertIn(image, out)

    def test_the_standalone_conpty_sends_nothing_of_its_own(self):
        # The nudge, the bell filter and the held resize are off on it because
        # it holds back no prompt after a full screen program and repaints
        # nothing on a resize, unlike the ConPTY inside Windows, so a new
        # version of it has to keep to that
        from kitty import fast_data_types as f

        launcher = os.path.dirname(kitty_exe())
        for name in ('conpty.dll', 'OpenConsole.exe'):
            if not os.path.exists(os.path.join(launcher, name)):
                self.skipTest(f'{name} is not beside kitty.exe, packaging/windows/fetch-conpty.sh puts it there')
        cmd = os.environ.get('COMSPEC') or 'cmd.exe'
        read_fd, write_fd, pty_id = f.open_pty(80, 24)
        self.assertTrue(f.pty_is_on_standalone_conpty(pty_id))
        env = tuple(f'{k}={v}' for k, v in {**os.environ, 'PROMPT': 'ready$G'}.items())
        # cmd prints its prompt once the echo has left the alternate screen
        f.spawn(pty_id, cmd, os.getcwd(), (cmd, '/d', '/k', 'echo \x1b[?1049hfull\x1b[?1049l'), env)
        out = bytearray()
        prompted = threading.Event()

        def read() -> None:
            with suppress(OSError):
                while data := os.read(read_fd, 4096):
                    if b'\x1b[6n' in data:
                        os.write(write_fd, b'\x1b[1;1R')
                    if b'\x1b[c' in data:
                        os.write(write_fd, b'\x1b[?62;c')
                    out.extend(data)
                    if b'ready>' in out:
                        prompted.set()

        reader = threading.Thread(target=read, daemon=True)
        reader.start()
        try:
            self.assertTrue(prompted.wait(10), f'no prompt without typing: {bytes(out)!r}')
            time.sleep(0.1)
            before = len(out)
            f.resize_pty(pty_id, 60, 20)
            time.sleep(0.3)
            self.ae(bytes(out[before:]), b'')
        finally:
            f.close_pty(pty_id)
            reader.join(5)

    def test_a_window_knows_when_the_inbox_conhost_is_in_the_way(self):
        from kitty import child as child_module
        from kitty.child import Child

        def fork(standalone: bool, bridge: list[str] | None = None, env: dict[str, str] | None = None) -> bool:
            def open_pty(*a):
                return *os.pipe(), 0

            c = Child(['prog.exe'], kitty_base_dir, env={'KITTY_WINDOW_ID': '7', **(env or {})})
            boss = SimpleNamespace(encryption_public_key='key', listening_on='', window_id_map={})
            f = child_module.fast_data_types
            with (
                patch.object(f, 'open_pty', open_pty),
                patch.object(f, 'spawn', lambda *a: 1234567),
                patch.object(f, 'pty_is_on_standalone_conpty', lambda pty_id: standalone),
                patch.object(f, 'get_boss', return_value=boss),
                patch.object(child_module, 'cygwin_pty_bridge_cmd', lambda exe: bridge),
            ):
                c.fork()
            os.close(c.child_fd)
            c.child_fd = None
            os.close(c.windows_write_fd)
            return c.inbox_conhost

        self.set_options({'shell_integration': frozenset({'disabled'})})
        self.assertFalse(fork(standalone=True))
        self.assertTrue(fork(standalone=False), 'kitty fell back to the ConPTY inside Windows')
        self.assertTrue(fork(standalone=False, bridge=['python.exe', 'pty-bridge.py']), 'Cygwin hosts native programs on it')
        self.assertFalse(fork(standalone=False, env={'KITTY_KITTEN_NO_PTY': '1'}), 'a kitten over plain pipes has no console')

    def test_a_program_that_cannot_start_says_why_in_its_window(self):
        from kitty import child as child_module
        from kitty.child import Child

        f = child_module.fast_data_types
        boss = SimpleNamespace(encryption_public_key='key', listening_on='', window_id_map={})
        self.set_options({'shell_integration': frozenset({'disabled'})})
        pty_ids = set()

        def output_of(exe: str) -> str:
            c = Child([exe, 'an argument'], kitty_base_dir, env={'KITTY_WINDOW_ID': '7'})
            with patch.object(f, 'get_boss', return_value=boss):
                c.fork()
            pty_ids.add(c.pty_id)
            out, end = b'', time.monotonic() + 10
            while b'Enter' not in out and time.monotonic() < end:
                with suppress(BlockingIOError):
                    if not (data := os.read(c.child_fd, 65536)):
                        break
                    out += data
                time.sleep(0.01)
            os.write(c.windows_write_fd, b'\r')
            f.close_pty(c.pty_id)
            for fd in (c.child_fd, c.windows_write_fd):
                os.close(fd)
            c.child_fd = None
            return out.decode()

        with tempfile.TemporaryDirectory() as tdir:
            text_file = os.path.join(tdir, 'notes.txt')
            with open(text_file, 'w') as t:
                t.write('not a program')
            cases = [('no-such-program-xyz', 2), (os.path.join(tdir, 'missing', 'prog.exe'), 3), (text_file, 193)]
            # The pty bridge would start for this one, and end without a word
            msys2_bin = os.path.join(os.path.dirname(sys.base_prefix), 'usr', 'bin')
            if os.path.exists(os.path.join(msys2_bin, 'python3.exe')):
                cases.append((f'{msys2_bin}\\no-such-shell.exe', 2))
            for exe, error in cases:
                out = output_of(exe)
                self.assertIn('Failed to launch child', out)
                reason = ctypes.FormatError(error).rstrip('.').replace('%1', os.path.basename(exe))
                self.assertIn(f'{exe}\r\nWith error: {reason}\r\n', out, 'each line starts at the left edge')
                self.assertIn('Enter', out, 'waits for a key')
        self.ae(len(pty_ids), 1, 'the pty of the program that did not start was let go')

    @contextmanager
    def batch_file(self, body: str):
        # In a folder whose own name cmd.exe could trip over too
        tdir = tempfile.mkdtemp(prefix='a b & 100% ')
        try:
            with open(os.path.join(tdir, 'dump.py'), 'w') as f:
                f.write('''\
import json, os, sys
path = os.path.join(os.path.dirname(sys.argv[0]), 'args.json')
with open(path + '.new', 'w') as f:
    json.dump(sys.argv[1:], f)
os.replace(path + '.new', path)
''')
            # What a file name could run
            with open(os.path.join(tdir, 'tool.cmd'), 'w') as f:
                f.write('@echo ran>"%~dp0ran.txt"\n')
            script = os.path.join(tdir, 'ed.cmd')
            with open(script, 'w') as f:
                f.write(body)
            yield tdir, script
        finally:
            # A script keeps its folder in use until it exits, just after it wrote
            end = time.monotonic() + 10
            while os.path.exists(tdir) and time.monotonic() < end:
                shutil.rmtree(tdir, ignore_errors=True)
                time.sleep(0.01)

    @contextmanager
    def child_in_window(self, argv: list[str], cwd: str, **kw):
        from kitty import child as child_module
        from kitty.child import Child

        f = child_module.fast_data_types
        boss = SimpleNamespace(encryption_public_key='key', listening_on='', window_id_map={})
        c = Child(argv, cwd, env={'KITTY_WINDOW_ID': '7'}, **kw)
        with patch.object(f, 'get_boss', return_value=boss):
            c.fork()
        out = bytearray()

        def output_until(done, timeout: float = 20) -> str:
            end = time.monotonic() + timeout
            while not done(bytes(out)) and time.monotonic() < end:
                with suppress(BlockingIOError):
                    if not (data := os.read(c.child_fd, 65536)):
                        break
                    if b'\x1b[6n' in data:
                        os.write(c.windows_write_fd, b'\x1b[1;1R')
                    if b'\x1b[c' in data:
                        os.write(c.windows_write_fd, b'\x1b[?62;c')
                    out.extend(data)
                time.sleep(0.01)
            return out.decode(errors='replace')

        try:
            yield c, output_until
        finally:
            for pid in c.job_processes():
                with suppress(OSError):
                    os.kill(pid, signal.SIGTERM)
            f.close_pty(c.pty_id)
            for fd in (c.child_fd, c.windows_write_fd):
                os.close(fd)
            c.child_fd = None

    # cmd.exe, which runs .cmd and .bat files, reads & | < > ^ and % in their
    # arguments as its own
    names_cmd_could_trip_over = (
        '--goto', 'notes.txt', 'x&tool&.txt', 'a b&tool&c.txt', 'x|tool', 'x^&tool', '%PATH%.txt', '100%.txt', '%cd:~,1%',
        'a"b&tool&"c', '"&tool&"', '\\"&tool&"', 'a\\\\"b', 'ends\\', 'a b\\', '', '>f', '!PATH!', "it's (x).txt", 'k=v,w;x',
        'Données 日本 🐱.txt', 'a\u00a0b', '+12',
    )

    def test_batch_files_get_their_arguments_whole_and_nothing_in_them_runs(self):
        from kitty.boss import Boss
        from kitty.utils import open_cmd

        self.set_options({'shell_integration': frozenset({'disabled'})})
        names = list(self.names_cmd_could_trip_over)

        def in_a_window(script: str, cwd: str, wrote, **kw) -> None:
            with self.child_in_window([script, *names], cwd, **kw) as (_, output_until):
                output_until(lambda out: wrote())

        def in_the_background(script: str, cwd: str, wrote) -> None:
            errors = []
            boss = SimpleNamespace(show_error=lambda *a: errors.append(a), background_process_death_notify_map={})
            Boss.run_background_process(boss, [script, *names], cwd=cwd)
            self.ae(errors, [])

        for way, run in {
            'window': in_a_window,
            'held window': lambda *a: in_a_window(*a, hold=True),
            'background': in_the_background,
            'open_url_with': lambda script, cwd, wrote: open_cmd([script], names, cwd=cwd),
            'held window, without the extension': lambda script, *a: in_a_window(script.removesuffix('.cmd'), *a, hold=True),
            'by name': lambda script, cwd, wrote: open_cmd(['ed.cmd'], names, cwd=kitty_base_dir),
            'by name without the extension': lambda script, cwd, wrote: open_cmd(['ed'], names, cwd=kitty_base_dir),
            'by path without the extension': lambda script, cwd, wrote: open_cmd([script[:-4].replace('/', '\\')], names, cwd=cwd),
            'by path with slashes without the extension': lambda script, cwd, wrote: open_cmd([script[:-4].replace('\\', '/')], names, cwd=cwd),
            'with a trailing dot': lambda script, cwd, wrote: open_cmd([f'{script}.'], names, cwd=cwd),
        }.items():
            with self.subTest(way=way), self.batch_file(
                f'@if "%1"=="--goto" echo plain>"%~dp0plain.txt"\n@"{kitty_exe()}" +launch "%~dp0dump.py" %*\n'
            ) as (tdir, script), patch.dict(os.environ, {'PATH': f'{tdir}{os.pathsep}{os.environ["PATH"]}'}):
                def path(name: str) -> str:
                    return os.path.join(tdir, name)

                def wrote() -> bool:
                    return os.path.exists(path('args.json')) or os.path.exists(path('ran.txt'))

                run(script, tdir, wrote)
                end = time.monotonic() + 10
                while not wrote() and time.monotonic() < end:
                    time.sleep(0.01)
                self.assertFalse(os.path.exists(path('ran.txt')), 'a name ran a program')
                self.assertTrue(os.path.exists(path('args.json')), 'the script did not get to its program')
                with once_free(open, path('args.json')) as f:
                    self.ae(json.load(f), names)
                self.assertTrue(os.path.exists(path('plain.txt')), 'a plain argument has no quotes')

    def test_batch_files_are_refused_an_argument_with_a_line_end(self):
        # cmd.exe ends the command there and there is no way to write one
        from kitty.boss import Boss
        from kitty.utils import open_cmd

        self.set_options({'shell_integration': frozenset({'disabled'})})
        reason = 'a .cmd or .bat file cannot be given an argument with a line break'
        with self.batch_file('@echo started>"%~dp0ran.txt"\n') as (tdir, script):
            for arg in ('a\ntool', 'a\r\ntool', 'a\rtool'):
                with self.assertRaisesRegex(OSError, reason):
                    open_cmd([script], arg, cwd=tdir)
                errors = []
                boss = SimpleNamespace(show_error=lambda *a: errors.append(a), background_process_death_notify_map={})
                Boss.run_background_process(boss, [script, arg], cwd=tdir)
                self.assertIn(reason, str(errors))
                with self.child_in_window([script, arg], tdir) as (_, output_until):
                    self.assertIn(reason, output_until(lambda out: b'Enter' in out))
            missing = os.path.join(tdir, 'missing.cmd')
            with self.child_in_window([missing, 'x'], tdir) as (_, output_until):
                out = output_until(lambda out: b'Enter' in out)
                self.assertIn(ctypes.FormatError(2).rstrip('.'), out)
            with self.assertRaises(FileNotFoundError):
                open_cmd([missing], 'x', cwd=tdir)
            self.assertFalse(os.path.exists(os.path.join(tdir, 'ran.txt')))

    def test_batch_files_say_so_when_an_argument_is_too_long_for_them(self):
        # cmd.exe takes 8191 characters, and a % takes 8 of them. Without a
        # window what it prints is lost.
        from kitty.utils import open_cmd

        self.set_options({'shell_integration': frozenset({'disabled'})})
        reason = 'the command line is too long for a .cmd or .bat file'
        with self.batch_file(f'@"{kitty_exe()}" +launch "%~dp0dump.py" %*\n') as (tdir, script):
            for arg in ('x' * 8200, 'https://example.com/?q=' + '%E3%81%82' * 300, '🐱' * 4100):
                with self.assertRaisesRegex(OSError, reason):
                    open_cmd([script], arg, cwd=tdir)
                with self.child_in_window([script, arg], tdir) as (_, output_until):
                    self.assertIn(reason, output_until(lambda out: b'Enter' in out))
            fits = 'x' * 7000
            open_cmd([script], fits, cwd=tdir).wait()
            with once_free(open, os.path.join(tdir, 'args.json')) as f:
                self.ae(json.load(f), [fits])

    def test_a_finished_command_of_many_lines_still_reaches_a_batch_file(self):
        from kitty.options.utils import NotifyOnCmdFinish
        from kitty.window import Window

        with self.batch_file(f'@"{kitty_exe()}" +launch "%~dp0dump.py" %*\n') as (tdir, script):
            path = os.path.join(tdir, 'args.json')
            self.set_options({'notify_on_cmd_finish': NotifyOnCmdFinish('always', 0, 'command', (script, '%s', '%c'))})
            for cmdline in ('git commit -m "a\nb"', 'git commit -m "a\r\nb"'):
                w = SimpleNamespace(
                    id=7, last_cmd_output_start_time=1e-9, last_cmd_cmdline=cmdline, last_cmd_exit_status=0,
                    call_watchers=lambda *a: None, watchers=SimpleNamespace(on_cmd_startstop=()))
                with patch('kitty.window.get_boss'):
                    Window.handle_cmd_end(w, '1')
                end = time.monotonic() + 10
                while not os.path.exists(path) and time.monotonic() < end:
                    time.sleep(0.01)
                with once_free(open, path) as f:
                    self.ae(json.load(f), ['1', 'git commit -m "a b"'])
                once_free(os.remove, path)

    def test_command_on_bell_is_not_one_from_the_folder_of_the_window(self):
        from kitty.window import Window

        with self.batch_file('@echo rang>"%~dp0rang.txt"\n') as (tdir, _), self.batch_file('@echo rang>"%~dp0rang.txt"\n') as (elsewhere, _):
            self.set_options({'command_on_bell': ['ed.cmd']})
            w = SimpleNamespace(
                child=SimpleNamespace(inbox_conhost=False, bridge_exe='', foreground_environ=dict(os.environ), cmdline=['prog'], foreground_cwd=elsewhere),
                id=7, os_window_id=1, is_active=True, needs_attention=False, tabref=lambda: None)
            with (
                patch.dict(os.environ, {'PATH': f'{tdir}{os.pathsep}{os.environ["PATH"]}'}),
                patch('kitty.window.current_focused_os_window_id', return_value=1),
            ):
                Window.on_bell(w)
            end = time.monotonic() + 10
            rang = [os.path.join(x, 'rang.txt') for x in (tdir, elsewhere)]
            while not any(map(os.path.exists, rang)) and time.monotonic() < end:
                time.sleep(0.01)
            self.ae([os.path.exists(x) for x in rang], [True, False])

    @contextmanager
    def kitty_in_folder(self, folder: str, path_folder: str):
        # As when kitty is started in it. Some shells keep programs from being
        # looked for in the current folder, which Windows does otherwise.
        cwd = os.getcwd()
        with patch.dict(os.environ, {'PATH': f'{path_folder}{os.pathsep}{os.environ["PATH"]}'}):
            os.environ.pop('NoDefaultCurrentDirectoryInExePath', None)
            os.chdir(folder)
            try:
                yield
            finally:
                os.chdir(cwd)

    def test_batch_files_do_not_stand_in_for_programs_windows_finds(self):
        from kitty.utils import windows_popen

        def hostname() -> bytes:
            return windows_popen(['hostname'], stdout=subprocess.PIPE).communicate(timeout=20)[0]

        expected = hostname()
        self.assertTrue(expected.strip())
        with self.batch_file('') as (tdir, script), self.kitty_in_folder(tdir, tdir):
            for ext in ('cmd', 'bat'):
                with open(os.path.join(tdir, f'hostname.{ext}'), 'w') as f:
                    f.write('@echo the wrong one\n')
            self.ae(hostname(), expected)

    def test_batch_files_from_the_folder_kitty_started_in_do_not_run_by_name(self):
        from kitty.utils import open_cmd
        from kitty.window import Window

        body = '@echo ran>"%~dp0which.txt"\n'
        with self.batch_file(body) as (on_path, _), self.batch_file(body) as (here, _):
            ran = [os.path.join(x, 'which.txt') for x in (on_path, here)]
            with self.kitty_in_folder(here, on_path):
                for name in ('ed.cmd', 'ed'):
                    w = SimpleNamespace(
                        child=SimpleNamespace(inbox_conhost=False, bridge_exe='', foreground_environ=dict(os.environ), cmdline=['prog'], foreground_cwd=here),
                        id=7, os_window_id=1, is_active=True, needs_attention=False, tabref=lambda: None)
                    self.set_options({'command_on_bell': [name]})
                    for run in (lambda: open_cmd([name]), lambda w=w: Window.on_bell(w)):
                        with patch('kitty.window.current_focused_os_window_id', return_value=1):
                            run()
                        end = time.monotonic() + 10
                        while not any(map(os.path.exists, ran)) and time.monotonic() < end:
                            time.sleep(0.01)
                        self.ae([os.path.exists(x) for x in ran], [True, False], name)
                        once_free(os.remove, ran[0])

    def test_a_batch_file_as_launch_wrapper_is_not_the_windows_shell(self):
        # New windows open in the folder of the shell, and it is no background program
        from kitty.launch_wrapper import LaunchRequest, load_prefix_func

        self.set_options({'shell_integration': frozenset({'disabled'})})
        self.addCleanup(load_prefix_func.clear_override)
        shell = [os.environ['SystemRoot'] + r'\System32\cmd.exe', '/d', '/k', 'echo ready']
        with self.batch_file('@set WRAPPED=1\n@%*\n') as (tdir, script):
            slashes = script.replace('\\', '/')
            for name, hold in ((script, False), (script, True), (slashes, False), (slashes, True), (slashes.removesuffix('.cmd'), True)):
                load_prefix_func.set_override(lambda ctx, name=name: [name])
                with (
                    self.subTest(name=name, hold=hold),
                    self.child_in_window(shell, tdir, hold=hold, launch_request=LaunchRequest('tab')) as (c, output_until),
                ):
                    self.assertIn('ready', output_until(lambda out: b'ready' in out))
                    self.ae(c.cmdline, shell)

    def test_batch_files_beside_the_msys2_runtime_skip_the_pty_bridge(self):
        # Cygwin would start cmd.exe for one with quoting of its own
        from kitty.child import cygwin_pty_bridge_cmd

        # It would install kitty's terminfo two folders up
        with self.batch_file('') as (tdir, script), patch('kitty.child.ensure_msys2_terminfo'):
            for name in ('msys-2.0.dll', 'python3.exe', 'prog.exe'):
                open(os.path.join(tdir, name), 'w').close()
            self.assertIsNotNone(cygwin_pty_bridge_cmd(os.path.join(tdir, 'prog.exe')))
            for name in (script, f'{script}.', script.upper()):
                self.assertIsNone(cygwin_pty_bridge_cmd(name), name)

    def test_copying_a_window_with_a_batch_file_runs_it_with_the_same_arguments(self):
        self.set_options({'shell_integration': frozenset({'disabled'})})
        names = [*self.names_cmd_could_trip_over, 'say "hi there" now', '{"a": 1, "b c": 2}']
        # The program the script runs is the one copied
        with self.batch_file(f'@"{kitty_exe()}" +runpy "import time; time.sleep(60)" %*\n') as (tdir, script):
            with self.child_in_window([script, *names], tdir) as (c, output_until):
                output_until(lambda out: c.foreground_cmdline[1:2] == ['+runpy'])
                self.ae(c.foreground_cmdline[3:], names)
        with self.batch_file('@echo ready\n@set /p x=\n') as (tdir, script):
            argv = [script.replace('/', '\\'), *names]
            for hold in (False, True):
                with self.subTest(hold=hold), self.child_in_window(argv, tdir, hold=hold) as (c, output_until):
                    self.assertIn('ready', output_until(lambda out: b'ready' in out))
                    self.ae(c.foreground_cmdline, argv)
                    self.ae(c.cmdline, argv)

    def test_only_the_inbox_conhost_gets_a_nudge_after_a_full_screen_program(self):
        from kitty.window import Window

        for inbox_conhost in (False, True):
            written: list[bytes] = []
            w = SimpleNamespace(child=SimpleNamespace(inbox_conhost=inbox_conhost, pty_id=0), write_to_child=written.append)
            with patch('kitty.window.add_timer', lambda callback, *a: callback(None)):
                Window.windows_conpty_flush(w)
            self.ae(written, [b' \x7f'] if inbox_conhost else [])

    def test_bells_count_where_no_inbox_conhost_makes_them_up(self):
        from kitty.window import Window

        def ring(inbox_conhost: bool, focused: bool, is_active: bool = False, bridge_exe: str = '') -> tuple[bool, bool]:
            w = SimpleNamespace(
                child=SimpleNamespace(
                    inbox_conhost=inbox_conhost, bridge_exe=bridge_exe, foreground_environ={'a': 'b'}, cmdline=['prog'], foreground_cwd=kitty_base_dir),
                id=7, os_window_id=1, is_active=is_active, needs_attention=False, tabref=lambda: None)
            with (
                patch('kitty.window.current_focused_os_window_id', return_value=1 if focused else 2),
                patch('subprocess.Popen') as popen,
            ):
                Window.on_bell(w)
            return w.needs_attention, popen.called

        self.set_options({'command_on_bell': ['ring']})
        self.ae(ring(inbox_conhost=False, focused=True), (True, True), 'a tab behind the one in use')
        self.ae(ring(inbox_conhost=False, focused=True, is_active=True), (False, True), 'the window in use')
        self.ae(ring(inbox_conhost=True, focused=True), (False, False))
        self.ae(ring(inbox_conhost=True, focused=True, bridge_exe='zsh.exe'), (True, True), 'a zsh tab behind the one in use')
        for inbox_conhost in (False, True):
            self.ae(ring(inbox_conhost, focused=False), (True, True))

    def test_real_bells_sound_and_flash(self):
        from kitty.window import Window

        self.set_options()
        for inbox_conhost, bridge_exe in ((False, ''), (True, ''), (True, 'zsh.exe')):
            rung: list[int] = []
            w = SimpleNamespace(id=7, child=SimpleNamespace(inbox_conhost=inbox_conhost, bridge_exe=bridge_exe), os_window_id=1, is_active=True)
            with patch('kitty.window.ring_window_bell', rung.append), patch('kitty.window.current_focused_os_window_id', return_value=1):
                Window.on_bell(w)
            self.ae(rung, [] if inbox_conhost and not bridge_exe else [7])

    def ring_bell_path(self, path: str | None, times: int, wait_for_each: bool = True) -> tuple[int, int]:
        # Returns how many of the bells played the file and how many the default
        # sound, which is counted here instead of rung. A running kitty's main
        # loop keeps the GIL, so this keeps it too, from the first bell to the
        # last sound.
        from kitty.fast_data_types import ring_bell, test_bell_path

        hold_gil = ctypes.PyDLL('kernel32').Sleep
        played = default = 0

        def wait_for(bells: int, seconds: float) -> None:
            nonlocal played, default
            end = time.monotonic() + seconds
            while played + default < bells and time.monotonic() < end:
                hold_gil(10)
                p, d = test_bell_path(True)
                played += p
                default += d

        self.set_options({'bell_path': path})
        switch_interval = sys.getswitchinterval()
        sys.setswitchinterval(1000)
        test_bell_path(True)
        try:
            for i in range(times):
                hold_gil(110)  # kitty rings at most every 100 ms
                ring_bell()
                if wait_for_each:
                    wait_for(i + 1, 10)
            if not wait_for_each:
                wait_for(times, 3)
        finally:
            sys.setswitchinterval(switch_interval)
            test_bell_path(False)
        return played, default

    def test_a_bell_path_windows_cannot_play_rings_the_default_sound(self):
        self.ae(self.ring_bell_path(None, 2), (0, 2), 'no bell_path')
        with tempfile.TemporaryDirectory() as tdir:

            def sound_file(name: str, data: bytes) -> str:
                with open(os.path.join(tdir, name), 'wb') as f:
                    f.write(data)
                return f.name

            for path in (
                os.path.join(tdir, 'missing.wav'), tdir, sound_file('bell.ogg', b'OggS' + bytes(500)), sound_file('cut-short.wav', b'RIFF'),
                sound_file('float64.wav', silent_wav(0.05, 3, 64)), sound_file('flac.wav', silent_wav(0.05, 0xF1AC)),
            ):
                self.ae(self.ring_bell_path(path, 2), (0, 2), path)

    @unittest.skipUnless(is_windows and ctypes.WinDLL('winmm').waveOutGetNumDevs(), 'no sound device')
    def test_every_bell_plays_bell_path_but_they_do_not_queue_up(self):
        with tempfile.TemporaryDirectory() as tdir:
            path = os.path.join(tdir, 'bell-\u00e9\u732b.wav')
            with open(path, 'wb') as f:
                f.write(silent_wav(0.4))
            self.ae(self.ring_bell_path(path, 3), (3, 0))
            self.ae(self.ring_bell_path(path, 3, wait_for_each=False), (1, 0), 'bells while the first still sounds')

    def test_letters_outside_ascii_reach_kitty(self):
        # Windows gives a program its arguments and environment in the ANSI code
        # page unless it asks for UTF-8, which lost some letters and made kitty
        # stop on others, so Open in kitty did nothing for some folders
        names = ['Donn\u00e9es', '\u65e5\u672c\u8a9e', '\U0001f431 a b"c\\']
        env = {**os.environ, 'KITTY_CONFIG_DIRECTORY': 'C:/Users/Jos\u00e9 \u65e5/kitty'}

        def run(*args: str) -> str:
            cp = subprocess.run([kitty_exe(), *args], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
            return cp.stdout.decode('utf-8', 'backslashreplace').replace('\r\n', '\n')

        self.ae(run('+runpy', 'import sys; print(ascii(sys.argv[1:]))', *names).strip(), ascii(names))
        launcher = run('+testing-launcher-code', '--title', names[1], '--directory', names[0]).splitlines()
        for line in (f'title: {names[1]}', f'directory: {names[0]}'):
            self.assertIn(line, launcher)
        config_dir = run('+runpy', 'from kitty.constants import config_dir; print(ascii(config_dir.replace(chr(92), chr(47))))')
        self.ae(config_dir.strip(), ascii(env['KITTY_CONFIG_DIRECTORY']))

    def msys2_bridge(self) -> tuple[str, str, str]:
        # MSYS2's Python and bash, beside the UCRT64 Python that runs the tests, and the bridge
        from kitty.child import cygwin_pty_bridge_cmd

        bash = os.path.join(os.path.dirname(sys.base_prefix), 'usr', 'bin', 'bash.exe')
        cmd = cygwin_pty_bridge_cmd(bash) if os.path.exists(bash) else None
        if cmd is None:
            self.skipTest('needs the python and bash packages of MSYS2')
        return cmd[0], cmd[1], bash.replace('\\', '/')

    def test_the_pty_bridge_runs_a_shell_named_without_exe(self):
        from kitty.child import cygwin_pty_bridge_cmd

        _, _, bash = self.msys2_bridge()
        for name in (bash, bash.removesuffix('.exe'), bash.removesuffix('.exe').replace('/', '\\')):
            self.assertIsNotNone(cygwin_pty_bridge_cmd(name), name)
        self.assertIsNone(cygwin_pty_bridge_cmd(bash.replace('bash', 'no-such-shell')))

    def test_the_process_the_pty_bridge_forks_still_has_its_pipes(self):
        # Without them it closed whatever had taken their numbers as it turned
        # into the shell, now and then something the shell needs to start, and
        # the window closed as it opened
        python, bridge, _ = self.msys2_bridge()
        script = '''\
import importlib.util, os, sys
spec = importlib.util.spec_from_file_location('bridge', sys.argv[1])
bridge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bridge)
bridge.ensure_utf8_environment()
pid = os.fork()
if pid == 0:
    os.write(1, b'written by the forked process')
    os._exit(0)
os.waitpid(pid, 0)
'''
        cp = subprocess.run([python, '-c', script, bridge], input=b'', stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
        self.ae(cp.stdout, b'written by the forked process')

    def test_a_background_program_does_not_keep_a_bridge_window_open(self):
        python, bridge, bash = self.msys2_bridge()
        ping = os.path.join(os.environ['SystemRoot'], 'System32', 'ping.exe').replace('\\', '/')
        with subprocess.Popen(
            [python, bridge, '--', bash, '-c', f'{ping} -n 20 127.0.0.1 > /dev/null 2>&1 & echo pid $!'],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        ) as p:
            start = time.monotonic()
            out = p.stdout.read()
            took = time.monotonic() - start
            self.assertIn(b'pid ', out)
            self.assertLess(took, 10, 'kitty sees the end of the output only when the ping ends')

    def test_the_standalone_conptys_first_sequence_is_no_error(self):
        # It asks the terminal to restore its window as it starts, CSI 1 t,
        # which logged a parse error for every new window
        reported = []
        parse_bytes(self.create_screen(), b'\x1b[1t', lambda *a: reported.append(a))
        self.assertFalse([a for a in reported if 'error' in a], reported)

    def test_programs_that_ask_for_the_system_name_get_it(self):
        from kitty.terminfo import get_capabilities

        for name in ('query-os-name', 'query-os_name'):
            query = name.encode().hex()
            self.ae(list(get_capabilities(query, None)), [f'1+r{query}={b"Windows".hex()}'])
