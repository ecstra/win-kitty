/*
 * child.c
 * Copyright (C) 2018 Kovid Goyal <kovid at kovidgoyal.net>
 *
 * Distributed under terms of the GPL3 license.
 */

#include "data-types.h"
#include "safe-wrappers.h"
#include <errno.h>
#include <string.h>

#ifndef _WIN32
/* ======================================================================
 *  POSIX implementation (fork + pty slave)
 * ==================================================================== */
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>

#define EXTRA_ENV_BUFFER_SIZE 64

static char **
serialize_string_tuple(PyObject *src, Py_ssize_t extra) {
    const Py_ssize_t sz = PyTuple_GET_SIZE(src);
    size_t required_size = sizeof(char *) * (1 + sz + extra);
    required_size += extra * EXTRA_ENV_BUFFER_SIZE;
    void *block = calloc(required_size, 1);
    if (!block) {
        PyErr_NoMemory();
        return NULL;
    }
    char **ans = block;
    for (Py_ssize_t i = 0; i < sz; i++) {
        PyObject *x = PyTuple_GET_ITEM(src, i);
        if (!PyUnicode_Check(x)) {
            free(block);
            PyErr_SetString(PyExc_TypeError, "string tuple must have only strings");
            return NULL;
        }
        ans[i] = (char *)PyUnicode_AsUTF8(x);
        if (!ans[i]) {
            free(block);
            return NULL;
        }
    }
    return ans;
}

static void
write_to_stderr(const char *text) {
    size_t sz = strlen(text);
    size_t written = 0;
    while (written < sz) {
        ssize_t amt = write(2, text + written, sz - written);
        if (amt == 0) break;
        if (amt < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            break;
        }
        written += amt;
    }
}

#define exit_on_err(m)                    \
    {                                     \
        write_to_stderr(m);               \
        write_to_stderr(": ");            \
        write_to_stderr(strerror(errno)); \
        exit(EXIT_FAILURE);               \
    }

static void
wait_for_terminal_ready(int fd) {
    char data;
    while (1) {
        int ret = read(fd, &data, 1);
        if (ret == -1 && (errno == EINTR || errno == EAGAIN)) continue;
        break;
    }
}

static PyObject *
spawn(PyObject *self UNUSED, PyObject *args) {
    PyObject *argv_p, *env_p, *handled_signals_p, *pass_fds;
    int master, slave, stdin_read_fd, stdin_write_fd, ready_read_fd, ready_write_fd, forward_stdio;
    const char *kitten_exe;
    char *cwd, *exe;
    if (!PyArg_ParseTuple(
            args,
            "ssO!O!iiiiiiO!spO!",
            &exe,
            &cwd,
            &PyTuple_Type,
            &argv_p,
            &PyTuple_Type,
            &env_p,
            &master,
            &slave,
            &stdin_read_fd,
            &stdin_write_fd,
            &ready_read_fd,
            &ready_write_fd,
            &PyTuple_Type,
            &handled_signals_p,
            &kitten_exe,
            &forward_stdio,
            &PyTuple_Type,
            &pass_fds))
        return NULL;
    char name[2048] = {0};
#ifdef __APPLE__
    // ttyname_r() on macOS calls lstat() on every entry in /dev until it finds
    // the pty, so a single stuck entry can hang it. ptsname_r() gets the name
    // from the master with an ioctl() instead.
    // See https://github.com/kovidgoyal/kitty/issues/10741
    int ret = ptsname_r(master, name, sizeof(name) - 1);
#else
    int ret = ttyname_r(slave, name, sizeof(name) - 1);
#endif
    if (ret != 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
#ifdef __APPLE__
    // The name came from master, ensure it refers to the same pty as slave
    struct stat slave_st, name_st;
    if (fstat(slave, &slave_st) != 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
    if (stat(name, &name_st) != 0) {
        PyErr_SetFromErrnoWithFilename(PyExc_OSError, name);
        return NULL;
    }
    if (slave_st.st_rdev != name_st.st_rdev) {
        PyErr_Format(PyExc_ValueError, "The slave fd %d is not the pty of the master fd %d (%s)", slave, master, name);
        return NULL;
    }
#endif
    char **argv = serialize_string_tuple(argv_p, 0);
    if (!argv) return NULL;
    char **env = serialize_string_tuple(env_p, 1);
    if (!env) {
        free(argv);
        return NULL;
    }
    int handled_signals[16] = {0}, num_handled_signals = MIN((int)arraysz(handled_signals), PyTuple_GET_SIZE(handled_signals_p));
    for (Py_ssize_t i = 0; i < num_handled_signals; i++) handled_signals[i] = PyLong_AsLong(PyTuple_GET_ITEM(handled_signals_p, i));

    PyOS_BeforeFork();
    pid_t pid = fork();
    switch (pid) {
        case 0: {
            // child
            PyOS_AfterFork_Child();
            const struct sigaction act = {.sa_handler = SIG_DFL};

#define SA(which) \
    if (sigaction(which, &act, NULL) != 0) exit_on_err("sigaction() in child process failed");
            for (int si = 0; si < num_handled_signals; si++) { SA(handled_signals[si]); }
            // See _Py_RestoreSignals in signalmodule.c for a list of signals python nukes
#ifdef SIGPIPE
            SA(SIGPIPE)
#endif
#ifdef SIGXFSZ
            SA(SIGXFSZ);
#endif
#ifdef SIGXFZ
            SA(SIGXFZ);
#endif
#undef SA
            sigset_t signals;
            sigemptyset(&signals);
            if (sigprocmask(SIG_SETMASK, &signals, NULL) != 0) exit_on_err("sigprocmask() in child process failed");
            // Use only signal-safe functions (man 7 signal-safety)
            if (chdir(cwd) != 0) {
                if (access(".", X_OK) != 0) { // existing cwd does not exist or dont have permissions for it
                    if (chdir("/") != 0) {}   // ignore failure to chdir to /
                }
            };
            if (setsid() == -1) exit_on_err("setsid() in child process failed");

            // Establish the controlling terminal (see man 7 credentials)
            int tfd = safe_open(name, O_RDWR | O_CLOEXEC, 0);
            if (tfd == -1) exit_on_err("Failed to open controlling terminal");
            // On BSD open() does not establish the controlling terminal
            if (ioctl(tfd, TIOCSCTTY, 0) == -1) exit_on_err("Failed to set controlling terminal with TIOCSCTTY");
            safe_close(tfd, __FILE__, __LINE__);

            fd_set passed_fds;
            FD_ZERO(&passed_fds);
            bool has_preserved_fds = false;
            if (forward_stdio) {
                int fd = safe_dup(STDOUT_FILENO);
                if (fd < 0) exit_on_err("dup() failed for forwarded STDOUT");
                FD_SET(fd, &passed_fds);
                size_t s = PyTuple_GET_SIZE(env_p);
                env[s] = (char *)(env + (s + 2));
                snprintf(env[s], EXTRA_ENV_BUFFER_SIZE, "KITTY_STDIO_FORWARDED=%d", fd);
                fd = safe_dup(STDERR_FILENO);
                if (fd < 0) exit_on_err("dup() failed for forwarded STDERR");
                FD_SET(fd, &passed_fds);
                has_preserved_fds = true;
            }

            for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(pass_fds); i++) {
                PyObject *pfd = PyTuple_GET_ITEM(pass_fds, i);
                if (!PyLong_Check(pfd)) exit_on_err("pass_fds must contain only integers");
                int fd = PyLong_AsLong(pfd);
                if (fd > -1 && fd < FD_SETSIZE) {
                    FD_SET(fd, &passed_fds);
                    has_preserved_fds = true;
                }
            }
            // Redirect stdin/stdout/stderr to the pty
            if (safe_dup2(slave, STDOUT_FILENO) == -1) exit_on_err("dup2() failed for fd number 1");
            if (safe_dup2(slave, STDERR_FILENO) == -1) exit_on_err("dup2() failed for fd number 2");
            if (stdin_read_fd > -1) {
                if (safe_dup2(stdin_read_fd, STDIN_FILENO) == -1) exit_on_err("dup2() failed for fd number 0");
                safe_close(stdin_read_fd, __FILE__, __LINE__);
                safe_close(stdin_write_fd, __FILE__, __LINE__);
            } else {
                if (safe_dup2(slave, STDIN_FILENO) == -1) exit_on_err("dup2() failed for fd number 0");
            }
            safe_close(slave, __FILE__, __LINE__);
            safe_close(master, __FILE__, __LINE__);

            // Wait for READY_SIGNAL which indicates kitty has setup the screen object
            safe_close(ready_write_fd, __FILE__, __LINE__);
            wait_for_terminal_ready(ready_read_fd);
            safe_close(ready_read_fd, __FILE__, __LINE__);

            // Close any extra fds inherited from parent
            if (has_preserved_fds) {
                for (int c = 3; c < 256; c++) {
                    if (!FD_ISSET(c, &passed_fds)) safe_close(c, __FILE__, __LINE__);
                }
            } else
                for (int c = 3; c < 256; c++) { safe_close(c, __FILE__, __LINE__); }

            extern char **environ;
            environ = env;
            execvp(exe, argv);
            // Report the failure and exec kitten instead, so that we are not left
            // with a forked but not exec'ed process
            write_to_stderr("Failed to launch child: ");
            write_to_stderr(exe);
            write_to_stderr("\nWith error: ");
            write_to_stderr(strerror(errno));
            write_to_stderr("\n");
            execlp(kitten_exe, "kitten", "__hold_till_enter__", NULL);
            exit(EXIT_FAILURE);
            break;
        }
        case -1: {
            int saved_errno = errno;
            PyOS_AfterFork_Parent();
            errno = saved_errno;
            PyErr_SetFromErrno(PyExc_OSError);
            break;
        }
        default: PyOS_AfterFork_Parent(); break;
    }
#undef exit_on_err
    free(argv);
    free(env);
    if (PyErr_Occurred()) return NULL;
    return PyLong_FromLong(pid);
}

static PyMethodDef module_methods[] = {
    METHODB(spawn, METH_VARARGS), {NULL, NULL, 0, NULL} /* Sentinel */
};

bool
init_child(PyObject *module) {
    PyModule_AddIntMacro(module, CLD_KILLED);
    PyModule_AddIntMacro(module, CLD_STOPPED);
    PyModule_AddIntMacro(module, CLD_EXITED);
    PyModule_AddIntMacro(module, CLD_CONTINUED);
    if (PyModule_AddFunctions(module, module_methods) != 0) return false;
    return true;
}

#else  /* _WIN32 */
/* ======================================================================
 *  Windows implementation (ConPTY: CreatePseudoConsole + CreateProcess)
 *
 *  There is no fork()/openpty() on Windows. A "pty" here is a pseudoconsole
 *  plus two anonymous pipes; the parent-side pipe HANDLEs are bridged to CRT
 *  int fds via _open_osfhandle so the rest of kitty can hold them as fds.
 *  The Windows event loop (Stage 4) reads/writes those handles with overlapped
 *  I/O; reaping waits on the stored process HANDLE.
 * ==================================================================== */
#include <windows.h>
#include <io.h>
#include <fcntl.h>

typedef VOID* HPCON;
#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif
#ifndef PROC_THREAD_ATTRIBUTE_HANDLE_LIST
#define PROC_THREAD_ATTRIBUTE_HANDLE_LIST 0x00020002
#endif
#ifndef CREATE_NO_WINDOW
#define CREATE_NO_WINDOW 0x08000000
#endif
#ifndef CLD_EXITED
#define CLD_EXITED    1
#define CLD_KILLED    2
#define CLD_DUMPED    3
#define CLD_STOPPED   5
#define CLD_CONTINUED 6
#endif
typedef HRESULT (WINAPI *PFN_CreatePseudoConsole)(COORD, HANDLE, HANDLE, DWORD, HPCON*);
typedef HRESULT (WINAPI *PFN_ResizePseudoConsole)(HPCON, COORD);
typedef VOID    (WINAPI *PFN_ClosePseudoConsole)(HPCON);
static PFN_CreatePseudoConsole pCreatePseudoConsole;
static PFN_ResizePseudoConsole pResizePseudoConsole;
static PFN_ClosePseudoConsole  pClosePseudoConsole;

// Microsoft's standalone ConPTY, conpty.dll with the OpenConsole.exe it starts,
// passes the escapes it does not know through to kitty, kitty's graphics
// protocol among them, where the ConPTY inside Windows renders a screen of its
// own and drops them. It is used only when both files sit beside kitty.exe,
// since a conpty.dll with no OpenConsole.exe of its own version crashes the
// program it hosts.
static HMODULE
load_standalone_conpty(void) {
    wchar_t path[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(NULL, path, arraysz(path));
    if (!n || n >= arraysz(path)) return NULL;
    wchar_t *name = wcsrchr(path, L'\\');
    if (!name || (size_t)(name + 1 - path) + 16 > arraysz(path)) return NULL;
    wcscpy(name + 1, L"OpenConsole.exe");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return NULL;
    wcscpy(name + 1, L"conpty.dll");
    return LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
}

static bool conpty_is_standalone;

static void
load_builtin_conpty(void) {
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    pCreatePseudoConsole = (PFN_CreatePseudoConsole)(void*)GetProcAddress(k, "CreatePseudoConsole");
    pResizePseudoConsole = (PFN_ResizePseudoConsole)(void*)GetProcAddress(k, "ResizePseudoConsole");
    pClosePseudoConsole  = (PFN_ClosePseudoConsole)(void*)GetProcAddress(k, "ClosePseudoConsole");
    conpty_is_standalone = false;
}

static bool
load_conpty(void) {
    if (pCreatePseudoConsole) return true;
    HMODULE m = load_standalone_conpty();
    if (m) {
        pCreatePseudoConsole = (PFN_CreatePseudoConsole)(void*)GetProcAddress(m, "ConptyCreatePseudoConsole");
        pResizePseudoConsole = (PFN_ResizePseudoConsole)(void*)GetProcAddress(m, "ConptyResizePseudoConsole");
        pClosePseudoConsole  = (PFN_ClosePseudoConsole)(void*)GetProcAddress(m, "ConptyClosePseudoConsole");
        if (pCreatePseudoConsole && pResizePseudoConsole && pClosePseudoConsole) {
            conpty_is_standalone = true;
            return true;
        }
        FreeLibrary(m);
    }
    load_builtin_conpty();
    return pCreatePseudoConsole != NULL;
}

#define MAX_PTYS 128
typedef struct {
    bool   in_use;
    bool   resize_with_escape; /* pipe mode: on resize, write ESC[8;rows;colst to the child's stdin
                                  (consumed by the Cygwin pty bridge, see shell-integration/msys2/pty-bridge.py) */
    HPCON  hpc;          /* pseudoconsole, or NULL in pipe mode (kittens) */
    bool   standalone;   /* hpc is the standalone ConPTY's, kept here since a failure moves later ptys to the inbox one */
    HANDLE in_write;     /* parent writes child stdin here */
    HANDLE out_read;     /* parent reads child stdout here */
    HANDLE child_stdin;  /* pipe mode: child's stdin (inherited at spawn) */
    HANDLE child_stdout; /* pipe mode: child's stdout (inherited at spawn) */
    HANDLE process;      /* child process handle, for reaping */
    HANDLE wait_handle;  /* RegisterWaitForSingleObject registration on process */
    HANDLE job;          /* job object owning the child's whole process tree */
    int    read_fd;      /* CRT fd wrapping out_read */
    int    write_fd;     /* CRT fd wrapping in_write */
} PtyEntry;
static PtyEntry ptys[MAX_PTYS];

static wchar_t*
utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = calloc((size_t)n, sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

/* Join argv into a single command line, quoting args that need it (simplified
 * CommandLineToArgvW rules: wrap in quotes, double embedded quotes/backslashes
 * before a closing quote). */
static wchar_t*
build_command_line(PyObject *argv_p) {
    Py_ssize_t n = PyTuple_GET_SIZE(argv_p);
    size_t cap = 256, len = 0;
    wchar_t *buf = malloc(cap * sizeof(wchar_t));
    if (!buf) return NULL;
#define PUT(ch) do { if (len + 2 >= cap) { cap *= 2; wchar_t *nb = realloc(buf, cap * sizeof(wchar_t)); if (!nb) { free(buf); return NULL; } buf = nb; } buf[len++] = (ch); } while (0)
    for (Py_ssize_t i = 0; i < n; i++) {
        if (i) PUT(L' ');
        const char *a8 = PyUnicode_AsUTF8(PyTuple_GET_ITEM(argv_p, i));
        wchar_t *a = utf8_to_wide(a8 ? a8 : "");
        if (!a) { free(buf); return NULL; }
        bool need_quote = (a[0] == 0);
        for (wchar_t *p = a; *p; p++) if (*p == L' ' || *p == L'\t' || *p == L'"') { need_quote = true; break; }
        if (!need_quote) { for (wchar_t *p = a; *p; p++) PUT(*p); free(a); continue; }
        PUT(L'"');
        for (wchar_t *p = a; ; p++) {
            unsigned backslashes = 0;
            while (*p == L'\\') { backslashes++; p++; }
            if (*p == 0) { for (unsigned b = 0; b < backslashes * 2; b++) PUT(L'\\'); break; }
            if (*p == L'"') { for (unsigned b = 0; b < backslashes * 2 + 1; b++) PUT(L'\\'); PUT(L'"'); }
            else { for (unsigned b = 0; b < backslashes; b++) PUT(L'\\'); PUT(*p); }
        }
        PUT(L'"');
        free(a);
    }
    PUT(0);
#undef PUT
    return buf;
}

/* Build a CREATE_UNICODE_ENVIRONMENT block: "K=V\0K=V\0\0" */
static wchar_t*
build_env_block(PyObject *env_p) {
    Py_ssize_t n = PyTuple_GET_SIZE(env_p);
    size_t cap = 256, len = 0;
    wchar_t *buf = malloc(cap * sizeof(wchar_t));
    if (!buf) return NULL;
    for (Py_ssize_t i = 0; i < n; i++) {
        const char *e8 = PyUnicode_AsUTF8(PyTuple_GET_ITEM(env_p, i));
        wchar_t *e = utf8_to_wide(e8 ? e8 : "");
        if (!e) { free(buf); return NULL; }
        size_t l = wcslen(e) + 1;  /* include NUL */
        while (len + l + 1 >= cap) { cap *= 2; wchar_t *nb = realloc(buf, cap * sizeof(wchar_t)); if (!nb) { free(e); free(buf); return NULL; } buf = nb; }
        memcpy(buf + len, e, l * sizeof(wchar_t));
        len += l;
        free(e);
    }
    buf[len] = 0;  /* final terminating NUL after the last entry */
    return buf;
}

/* open_pty(cols, rows, use_pty=True, resize_with_escape=False) -> (read_fd, write_fd, pty_id)
 *
 * use_pty True gives a real pseudoconsole (for shells). use_pty False gives a
 * plain pipe pair with no console (for kittens): the child is a VT program, so
 * a pseudoconsole only gets in the way. Pipes send the child's escape codes to
 * kitty untouched (the synchronized-update sequence survives, so no flicker) and
 * give kitty EOF the moment the child exits, so its window closes.
 * resize_with_escape (pipe mode only) makes resizes write ESC[8;rows;colst to the
 * child's stdin, for children running behind the Cygwin pty bridge. */
static PyObject*
open_pty(PyObject *self UNUSED, PyObject *args) {
    int cols = 80, rows = 24, use_pty = 1, resize_with_escape = 0;
    if (!PyArg_ParseTuple(args, "ii|pp", &cols, &rows, &use_pty, &resize_with_escape)) return NULL;
    if (use_pty && !load_conpty()) { PyErr_SetString(PyExc_RuntimeError, "ConPTY unavailable (needs Windows 10 1809+)"); return NULL; }
    // Prepare the process, once, so ConPTY children attach to the pseudoconsole:
    //  1. Detach any inherited console (kitty is a GUI app; a console would be
    //     inherited by the child instead of the pty).
    //  2. Mark our standard handles non-inheritable. When kitty is launched with
    //     redirected stdio (files/pipes), those handles are inheritable and the
    //     ConPTY child picks them up as its stdio instead of the pty, so the
    //     child's real output bypasses us entirely. Clearing the inherit flag
    //     forces the child onto the pseudoconsole.
    static bool spawn_env_prepared = false;
    if (!spawn_env_prepared) {
        spawn_env_prepared = true;
        if (GetConsoleWindow()) FreeConsole();
        const DWORD std_ids[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
        for (int i = 0; i < 3; i++) {
            HANDLE h = GetStdHandle(std_ids[i]);
            if (h && h != INVALID_HANDLE_VALUE) SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
        }
    }
    int id = -1;
    for (int i = 0; i < MAX_PTYS; i++) if (!ptys[i].in_use) { id = i; break; }
    if (id < 0) { PyErr_SetString(PyExc_RuntimeError, "too many open ptys"); return NULL; }

    HANDLE in_read = NULL, in_write = NULL, out_read = NULL, out_write = NULL;
    HPCON hpc = NULL;
    HANDLE child_stdin = NULL, child_stdout = NULL;
    if (use_pty) {
        if (!CreatePipe(&in_read, &in_write, NULL, 0) || !CreatePipe(&out_read, &out_write, NULL, 0)) {
            PyErr_SetFromWindowsErr(0);
            if (in_read) CloseHandle(in_read); if (in_write) CloseHandle(in_write);
            if (out_read) CloseHandle(out_read); if (out_write) CloseHandle(out_write);
            return NULL;
        }
        COORD size = { (SHORT)cols, (SHORT)rows };
        // Without it the pseudoconsole clears the screen as the shell starts,
        // which wiped the scrollback restore_session_after_logout puts back.
        // With it, conhost asks kitty where the cursor is and starts there.
        const DWORD PSEUDOCONSOLE_INHERIT_CURSOR_FLAG = 0x1;
        HRESULT hr = pCreatePseudoConsole(size, in_read, out_write, PSEUDOCONSOLE_INHERIT_CURSOR_FLAG, &hpc);
        if (FAILED(hr) && conpty_is_standalone) {
            // The standalone ConPTY cannot start here, its OpenConsole.exe
            // blocked or too new for this Windows. With none of its pseudo
            // consoles open, the one inside Windows takes over for good, so
            // every console is resized and closed by the ConPTY that made it.
            bool standalone_in_use = false;
            for (int i = 0; i < MAX_PTYS; i++) if (ptys[i].in_use && ptys[i].hpc) standalone_in_use = true;
            if (!standalone_in_use) {
                load_builtin_conpty();
                hr = pCreatePseudoConsole(size, in_read, out_write, PSEUDOCONSOLE_INHERIT_CURSOR_FLAG, &hpc);
            }
        }
        CloseHandle(in_read); CloseHandle(out_write);  /* owned by the console now */
        if (FAILED(hr)) {
            CloseHandle(in_write); CloseHandle(out_read);
            PyErr_Format(PyExc_OSError, "CreatePseudoConsole failed: 0x%08lx", (unsigned long)hr);
            return NULL;
        }
    } else {
        /* Pipe mode: the child's ends must be inheritable, kitty's ends must not,
         * so the child does not keep kitty's read/write handles alive (that would
         * defeat the EOF-on-exit that closes the window). */
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
        if (!CreatePipe(&in_read, &in_write, &sa, 0) || !CreatePipe(&out_read, &out_write, &sa, 0)) {
            PyErr_SetFromWindowsErr(0);
            if (in_read) CloseHandle(in_read); if (in_write) CloseHandle(in_write);
            if (out_read) CloseHandle(out_read); if (out_write) CloseHandle(out_write);
            return NULL;
        }
        SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
        child_stdin = in_read; child_stdout = out_write;  /* spawn passes these as the child stdio */
    }
    int read_fd  = _open_osfhandle((intptr_t)out_read, _O_RDONLY | _O_BINARY);
    int write_fd = _open_osfhandle((intptr_t)in_write, _O_WRONLY | _O_BINARY);
    ptys[id].in_use = true; ptys[id].hpc = hpc; ptys[id].standalone = hpc && conpty_is_standalone;
    ptys[id].resize_with_escape = !use_pty && resize_with_escape;
    ptys[id].in_write = in_write; ptys[id].out_read = out_read; ptys[id].process = NULL;
    ptys[id].child_stdin = child_stdin; ptys[id].child_stdout = child_stdout;
    ptys[id].read_fd = read_fd; ptys[id].write_fd = write_fd;
    return Py_BuildValue("iii", read_fd, write_fd, id);
}

/* Fires on a thread-pool thread when a spawned child exits. Windows has no
 * SIGCHLD, so this stands in for it. It wakes the child monitor's io_loop, which
 * then reaps the child (see windows_pty_child_exited) and closes its window. */
static VOID CALLBACK
child_exit_callback(PVOID ctx UNUSED, BOOLEAN timed_out UNUSED) {
    extern void windows_wakeup_child_monitor(void);
    windows_wakeup_child_monitor();
}

/* Windows has no process group for a terminal to hang up, and TerminateProcess
 * ends one process rather than a tree. child-monitor's hangup() therefore only
 * ever reached kitty's direct child, which is enough for a ConPTY shell but not
 * for one started through the Cygwin pty bridge: there the tree is kitty ->
 * bridge python -> shell, and killing the bridge left the shell running. Worse,
 * TerminateProcess gives the bridge no chance to run its own SIGTERM handler,
 * so its "pass the hangup on to the shell" path never fired either.
 *
 * Every orphan holds a Cygwin pty and Cygwin has 128 of them, so closed windows
 * accumulated until pty.fork() in the bridge began failing with "out of pty
 * devices" and no msys shell would start at all.
 *
 * A job object with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE says on Windows what
 * SIGHUP to a process group says on Unix: when kitty lets go of the job, the
 * child and everything it started go too. Closing the handle is what kills, so
 * it holds even when kitty dies without running any cleanup of its own. */
static HANDLE
create_kill_on_close_job(void) {
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) return NULL;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    ZeroMemory(&li, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) {
        CloseHandle(job);
        return NULL;
    }
    return job;
}

/* spawn(pty_id, exe, cwd, argv_tuple or a finished command line, env_tuple) -> pid */
static PyObject*
spawn(PyObject *self UNUSED, PyObject *args) {
    int id; const char *exe, *cwd; PyObject *argv_p, *env_p;
    if (!PyArg_ParseTuple(args, "issOO!", &id, &exe, &cwd, &argv_p, &PyTuple_Type, &env_p)) return NULL;
    if (id < 0 || id >= MAX_PTYS || !ptys[id].in_use) { PyErr_SetString(PyExc_ValueError, "invalid pty id"); return NULL; }
    const char *line = NULL;
    if (PyUnicode_Check(argv_p)) { if (!(line = PyUnicode_AsUTF8(argv_p))) return NULL; }
    else if (!PyTuple_Check(argv_p)) { PyErr_SetString(PyExc_TypeError, "argv must be a tuple or a string"); return NULL; }

    wchar_t *cmdline = line ? utf8_to_wide(line) : build_command_line(argv_p);
    wchar_t *envblock = build_env_block(env_p);
    wchar_t *wcwd = utf8_to_wide(cwd);
    wchar_t *wexe = (exe && exe[0]) ? utf8_to_wide(exe) : NULL;
    if (!cmdline || !envblock) { free(cmdline); free(envblock); free(wcwd); free(wexe); return PyErr_NoMemory(); }

    const bool pipe_mode = ptys[id].hpc == NULL;
    STARTUPINFOEXW si; ZeroMemory(&si, sizeof si); si.StartupInfo.cb = sizeof si;
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, bytes);
    PROCESS_INFORMATION pi; ZeroMemory(&pi, sizeof pi);
    HANDLE inherit_list[2] = { ptys[id].child_stdin, ptys[id].child_stdout };
    BOOL ok = FALSE;
    if (si.lpAttributeList && InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) {
        if (pipe_mode) {
            // Kitten: hand the child exactly its two stdio pipe ends and nothing
            // else. STARTF_USESTDHANDLES wires them as stdin/stdout, the handle
            // list limits inheritance to just those, and CREATE_NO_WINDOW keeps
            // the console-subsystem launcher from popping a console window.
            if (UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit_list, sizeof inherit_list, NULL, NULL)) {
                si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
                si.StartupInfo.hStdInput = ptys[id].child_stdin;
                si.StartupInfo.hStdOutput = ptys[id].child_stdout;
                si.StartupInfo.hStdError = ptys[id].child_stdout;
                // CREATE_SUSPENDED so the child joins the job below before it
                // runs, and so cannot start anything outside it in the meantime.
                ok = CreateProcessW(wexe, cmdline, NULL, NULL, TRUE,
                                    EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | CREATE_SUSPENDED,
                                    envblock, wcwd, &si.StartupInfo, &pi);
            }
        } else if (UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, ptys[id].hpc, sizeof(HPCON), NULL, NULL)) {
            // Windows propagates the parent's standard handles to a child when
            // STARTF_USESTDHANDLES is not set, and this overrides the pseudoconsole:
            // if kitty's stdio is redirected (files/pipes) the child writes there
            // instead of the pty. Blank our std handles across the spawn so the
            // pseudoconsole is the only stdio the child can attach to, then restore.
            HANDLE saved[3] = { GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE) };
            SetStdHandle(STD_INPUT_HANDLE, NULL);
            SetStdHandle(STD_OUTPUT_HANDLE, NULL);
            SetStdHandle(STD_ERROR_HANDLE, NULL);
            ok = CreateProcessW(wexe, cmdline, NULL, NULL, FALSE,
                                EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                                envblock, wcwd, &si.StartupInfo, &pi);
            SetStdHandle(STD_INPUT_HANDLE, saved[0]);
            SetStdHandle(STD_OUTPUT_HANDLE, saved[1]);
            SetStdHandle(STD_ERROR_HANDLE, saved[2]);
        }
    }
    DWORD err = ok ? 0 : GetLastError();
    if (si.lpAttributeList) { DeleteProcThreadAttributeList(si.lpAttributeList); HeapFree(GetProcessHeap(), 0, si.lpAttributeList); }
    // The child now holds its stdio ends; drop ours so the pipe reports EOF when
    // the child exits (this is how kitty learns a kitten window should close).
    if (ptys[id].child_stdin) { CloseHandle(ptys[id].child_stdin); ptys[id].child_stdin = NULL; }
    if (ptys[id].child_stdout) { CloseHandle(ptys[id].child_stdout); ptys[id].child_stdout = NULL; }
    free(cmdline); free(envblock); free(wcwd); free(wexe);
    if (!ok) { PyErr_SetFromWindowsErr((int)err); return NULL; }

    /* Put the child in a job before letting it run, so anything it starts is in
     * the job too. Resume whatever happens here: a child left suspended never
     * runs at all, which is a worse failure than an un-jobbed one that leaks. */
    ptys[id].job = create_kill_on_close_job();
    if (ptys[id].job && !AssignProcessToJobObject(ptys[id].job, pi.hProcess)) {
        CloseHandle(ptys[id].job);
        ptys[id].job = NULL;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    ptys[id].process = pi.hProcess;   /* kept for reaping */
    /* ConPTY keeps the output pipe open after the child exits (no EOF), so kitty
     * cannot learn a shell exited by watching the pipe. Register a one-shot wait
     * on the process instead. The callback wakes the io_loop to reap it. */
    ptys[id].wait_handle = NULL;
    RegisterWaitForSingleObject(&ptys[id].wait_handle, pi.hProcess, child_exit_callback, NULL, INFINITE, WT_EXECUTEONLYONCE);
    return PyLong_FromUnsignedLong(GetProcessId(pi.hProcess));
}

/* The child-monitor writes to a child using its single "fd", which on Windows is
 * the pty's read side. Map it to the pty's write side (the ConPTY input pipe). */
int
windows_pty_write_fd_for(int read_fd) {
    for (int i = 0; i < MAX_PTYS; i++) if (ptys[i].in_use && ptys[i].read_fd == read_fd) return ptys[i].write_fd;
    return -1;
}

/* True if the child on the pty whose read side is read_fd has exited, filling in
 * *status with its exit code. Uses the stored process HANDLE (not OpenProcess by
 * pid) so a reused pid can never be mistaken for the still-live child. This is
 * the Windows stand-in for waitpid(), called by the io_loop to reap children.
 *
 * Only ConPTY ptys (hpc != NULL) are reaped this way. A pseudoconsole keeps its
 * output pipe open after the child exits, so there is no EOF to close a shell's
 * window. Pipe-mode kittens are left alone. Their pipe does EOF on exit, and that
 * path drains the child's final output (its result) before closing. Reaping them
 * here would race ahead of that drain and lose the result. */
bool
windows_pty_child_exited(int read_fd, long long *status) {
    for (int i = 0; i < MAX_PTYS; i++) {
        if (ptys[i].in_use && ptys[i].read_fd == read_fd) {
            if (!ptys[i].process || !ptys[i].hpc) return false;
            if (WaitForSingleObject(ptys[i].process, 0) != WAIT_OBJECT_0) return false;
            DWORD code = 0; GetExitCodeProcess(ptys[i].process, &code);
            // Shifted as waitpid reports it, which os.waitstatus_to_exitcode
            // undoes on Windows, keeping codes above 255 and crash codes whole
            if (status) *status = ((long long)code) << 8;
            return true;
        }
    }
    return false;
}

/* Release the pty whose read side is read_fd, when the child-monitor removes the
 * child. Without this the entry leaks: its stale read_fd later shadows a child
 * that reuses the fd number, so windows_pty_write_fd_for hands back a dead write
 * fd and that child receives no input. Also closes the write (input) fd, which
 * nothing else owns. The caller closes read_fd itself. */
void
windows_pty_close_for(int read_fd) {
    for (int i = 0; i < MAX_PTYS; i++) {
        if (ptys[i].in_use && ptys[i].read_fd == read_fd) {
            /* Cancel the exit wait (waiting for any in-flight callback) before the
             * process handle it watches is closed. */
            if (ptys[i].wait_handle) UnregisterWaitEx(ptys[i].wait_handle, INVALID_HANDLE_VALUE);
            if (pClosePseudoConsole && ptys[i].hpc) pClosePseudoConsole(ptys[i].hpc);
            /* Dropping the job kills the child and everything it started. This
             * is what stops a bridge-launched shell outliving its window and
             * holding a Cygwin pty for the rest of the session. */
            if (ptys[i].job) CloseHandle(ptys[i].job);
            if (ptys[i].process) CloseHandle(ptys[i].process);
            if (ptys[i].write_fd >= 0) _close(ptys[i].write_fd);
            memset(&ptys[i], 0, sizeof(PtyEntry));
            return;
        }
    }
}

/* Apply a resize to one pty entry: pseudoconsole resize in ConPTY mode, or the
 * ESC[8;rows;colst control write consumed by the Cygwin pty bridge in pipe mode. */
static void
apply_pty_resize(PtyEntry *e, int cols, int rows) {
    if (cols <= 0 || rows <= 0) return;
    if (e->hpc) {
        if (pResizePseudoConsole) {
            COORD size = { (SHORT)cols, (SHORT)rows };
            pResizePseudoConsole(e->hpc, size);
        }
    } else if (e->resize_with_escape && e->write_fd >= 0) {
        char buf[32];
        int n = snprintf(buf, sizeof buf, "\x1b[8;%d;%dt", rows, cols);
        if (n > 0) _write(e->write_fd, buf, (unsigned)n);
    }
    /* plain pipe-mode kittens have nothing to resize */
}

/* Resize the pty whose read side is read_fd. Used by the child-monitor's
 * TIOCSWINSZ path (there is no ioctl on Windows). */
int
windows_pty_resize_for(int read_fd, int cols, int rows) {
    for (int i = 0; i < MAX_PTYS; i++) {
        if (ptys[i].in_use && ptys[i].read_fd == read_fd) {
            apply_pty_resize(&ptys[i], cols, rows);
            return 0;
        }
    }
    return -1;
}

/* Whether the pty whose read side is read_fd is on the standalone ConPTY, which
 * passes a program's output on and never repaints a screen of its own. */
bool
windows_pty_is_on_standalone_conpty(int read_fd) {
    for (int i = 0; i < MAX_PTYS; i++) {
        if (ptys[i].in_use && ptys[i].read_fd == read_fd) return ptys[i].standalone;
    }
    return false;
}

/* pty_is_on_standalone_conpty(pty_id) */
static PyObject*
pty_is_on_standalone_conpty(PyObject *self UNUSED, PyObject *args) {
    int id;
    if (!PyArg_ParseTuple(args, "i", &id)) return NULL;
    return Py_NewRef(id >= 0 && id < MAX_PTYS && ptys[id].in_use && ptys[id].standalone ? Py_True : Py_False);
}

/* resize_pty(pty_id, cols, rows) */
static PyObject*
resize_pty(PyObject *self UNUSED, PyObject *args) {
    int id, cols, rows;
    if (!PyArg_ParseTuple(args, "iii", &id, &cols, &rows)) return NULL;
    if (id < 0 || id >= MAX_PTYS || !ptys[id].in_use) { PyErr_SetString(PyExc_ValueError, "invalid pty id"); return NULL; }
    apply_pty_resize(&ptys[id], cols, rows);
    Py_RETURN_NONE;
}

/* close_pty(pty_id) */
static PyObject*
close_pty(PyObject *self UNUSED, PyObject *args) {
    int id;
    if (!PyArg_ParseTuple(args, "i", &id)) return NULL;
    if (id < 0 || id >= MAX_PTYS || !ptys[id].in_use) Py_RETURN_NONE;
    if (ptys[id].wait_handle) UnregisterWaitEx(ptys[id].wait_handle, INVALID_HANDLE_VALUE);
    if (pClosePseudoConsole && ptys[id].hpc) pClosePseudoConsole(ptys[id].hpc);
    if (ptys[id].process) CloseHandle(ptys[id].process);
    /* read_fd/write_fd own out_read/in_write via _open_osfhandle; the fd owner
     * closes them with _close(). */
    memset(&ptys[id], 0, sizeof(PtyEntry));
    Py_RETURN_NONE;
}

/* job_processes(pty_id) -> ((pid, created), ...): every process in the window's
 * job, which holds everything the window started, as a cgroup per window does
 * on Linux, with each one's start time, since a pid says nothing of age on
 * Windows. A pid the job lists can be gone and handed out again by the time it
 * is opened, so each is checked to still be in the job. */
static PyObject*
job_processes(PyObject *self UNUSED, PyObject *args) {
    extern bool win_process_creation_time(DWORD pid, ULONGLONG *ans);
    int id;
    if (!PyArg_ParseTuple(args, "i", &id)) return NULL;
    if (id < 0 || id >= MAX_PTYS || !ptys[id].in_use || !ptys[id].job) return PyTuple_New(0);
    DWORD capacity = 64;
    JOBOBJECT_BASIC_PROCESS_ID_LIST *list = NULL;
    for (;;) {
        const size_t sz = offsetof(JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList) + capacity * sizeof(ULONG_PTR);
        JOBOBJECT_BASIC_PROCESS_ID_LIST *bigger = realloc(list, sz);
        if (!bigger) { free(list); return PyErr_NoMemory(); }
        list = bigger;
        if (QueryInformationJobObject(ptys[id].job, JobObjectBasicProcessIdList, list, (DWORD)sz, NULL)) break;
        if (GetLastError() != ERROR_MORE_DATA) { free(list); return PyErr_SetFromWindowsErr(0); }
        capacity = list->NumberOfAssignedProcesses + 16;
    }
    PyObject *ans = PyList_New(0);
    for (DWORD i = 0; ans && i < list->NumberOfProcessIdsInList; i++) {
        const DWORD pid = (DWORD)list->ProcessIdList[i];
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) continue;
        BOOL in_job = FALSE;
        IsProcessInJob(h, ptys[id].job, &in_job);
        // Windows gives a console program started without a console, as a
        // kitten window and the MSYS2 bridge are, a conhost of its own, which
        // joins the job and is no program the user ran
        wchar_t image[1024];
        DWORD image_len = sizeof(image) / sizeof(image[0]);
        if (in_job && QueryFullProcessImageNameW(h, 0, image, &image_len)) {
            const wchar_t *name = wcsrchr(image, L'\\');
            if (_wcsicmp(name ? name + 1 : image, L"conhost.exe") == 0) in_job = FALSE;
        }
        CloseHandle(h);
        ULONGLONG created;
        if (!in_job || !win_process_creation_time(pid, &created)) continue;
        PyObject *item = Py_BuildValue("kK", (unsigned long)pid, (unsigned long long)created);
        if (!item || PyList_Append(ans, item) != 0) Py_CLEAR(ans);
        Py_XDECREF(item);
    }
    free(list);
    if (!ans) return NULL;
    PyObject *t = PyList_AsTuple(ans);
    Py_DECREF(ans);
    return t;
}

static PyMethodDef module_methods[] = {
    METHODB(open_pty, METH_VARARGS),
    METHODB(spawn, METH_VARARGS),
    METHODB(resize_pty, METH_VARARGS),
    METHODB(pty_is_on_standalone_conpty, METH_VARARGS),
    METHODB(close_pty, METH_VARARGS),
    METHODB(job_processes, METH_VARARGS),
    {NULL, NULL, 0, NULL}        /* Sentinel */
};

bool
init_child(PyObject *module) {
    PyModule_AddIntMacro(module, CLD_KILLED);
    PyModule_AddIntMacro(module, CLD_STOPPED);
    PyModule_AddIntMacro(module, CLD_EXITED);
    PyModule_AddIntMacro(module, CLD_CONTINUED);
    if (PyModule_AddFunctions(module, module_methods) != 0) return false;
    return true;
}

#endif  /* _WIN32 */
