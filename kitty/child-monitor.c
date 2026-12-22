/*
 * child-monitor.c
 * Copyright (C) 2017 Kovid Goyal <kovid at kovidgoyal.net>
 *
 * Distributed under terms of the GPL3 license.
 */

#include "loop-utils.h"
#include "safe-wrappers.h"
#include "state.h"
#include "threading.h"
#include "screen.h"
#include "monotonic.h"
#include <termios.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <signal.h>
#include <stdatomic.h>
#include <limits.h>
extern PyTypeObject Screen_Type;

#if defined(__APPLE__) || defined(__OpenBSD__)
#define NO_SIGQUEUE 1
#endif

#ifdef DEBUG_EVENT_LOOP
#define EVDBG(...) timed_debug_print(__VA_ARGS__)
#else
#define EVDBG(...)
#endif

#define EXTRA_FDS 2
#ifndef MSG_NOSIGNAL
// Apple does not implement MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#define USE_RENDER_FRAMES (global_state.has_render_frames && OPT(sync_to_monitor))

typedef struct {
    char *data;
    size_t sz;
    id_type peer_id;
    bool is_remote_control_peer;
} Message;

typedef struct {
    PyObject_HEAD

        PyObject *dump_callback,
        *update_screen, *death_notify;
    unsigned int count;
    bool shutting_down;
    pthread_t io_thread, talk_thread;

    int talk_fd, listen_fd;
    // Peer credentials can only be checked for UNIX sockets, so remember
    // which of the listening sockets are UNIX sockets.
    bool verify_talk_peer_uid, verify_listen_peer_uid;
    int benchmark_wakeup_fd;
    Message *messages;
    size_t messages_capacity, messages_count;
    LoopData io_loop_data;
    void (*parse_func)(void *, ParseData *, bool);
} ChildMonitor;


typedef struct {
    Screen *screen;
    bool needs_removal, child_died, close_requested;
    int fd;
    unsigned long id;
    pid_t pid;
#ifdef _WIN32
    long long exit_status;  // a Windows exit code uses all 32 bits, and is shifted by 8 as waitpid's
#else
    int exit_status;
#endif
#ifdef _WIN32
    // Kitten side channel streams open to this window, and the console resize
    // held back while a kitten drawing over one owns the screen, see
    // resize_pty().
    unsigned side_channel_streams;
    struct {
        bool pending;
        unsigned short cols, rows;
    } held_resize;
#endif
} Child;

static const Child EMPTY_CHILD = {0};
#define screen_mutex(op, which) pthread_mutex_##op(&screen->which##_buf_lock);
#define children_mutex(op) pthread_mutex_##op(&children_lock);
#define talk_mutex(op) pthread_mutex_##op(&talk_lock);


static Child children[MAX_CHILDREN] = {{0}};
static Child scratch[MAX_CHILDREN] = {{0}};
static Child add_queue[MAX_CHILDREN] = {{0}}, remove_queue[MAX_CHILDREN] = {{0}}, remove_notify[MAX_CHILDREN] = {{0}};
// Pending input of each child, as the I/O thread last saw it. Parallel to children and
// only used by the I/O thread, so it needs no lock.
typedef struct {
    ParserInputWake pending;
    // The chunk the main loop was last woken for. Its next parse accepts that chunk, so
    // more reads of it must not wake it again.
    uint64_t woken_chunk;
    // Bytes were committed since pending was queried
    bool stale;
} ChildInputWake;
static ChildInputWake child_input_wake[MAX_CHILDREN] = {{{0}}};
static size_t add_queue_count = 0, remove_queue_count = 0;
static struct pollfd children_fds[MAX_CHILDREN + EXTRA_FDS] = {{0}};
static pthread_mutex_t children_lock, talk_lock;
static bool kill_signal_received = false, reload_config_signal_received = false;
static ChildMonitor *the_monitor = NULL;

typedef struct {
    pid_t pid;
#ifdef _WIN32
    long long status;  // a Windows exit code uses all 32 bits, and is shifted by 8 as waitpid's
#else
    int status;
#endif
} ReapedPID;

static pid_t monitored_pids[256] = {0};
static size_t monitored_pids_count = 0;
static ReapedPID reaped_pids[arraysz(monitored_pids)] = {{0}};
static size_t reaped_pids_count = 0;


// Main thread functions {{{

#define FREE_CHILD(x)     \
    Py_CLEAR((x).screen); \
    x = EMPTY_CHILD;

#define XREF_CHILD(x, OP) OP(x.screen);
#define INCREF_CHILD(x) XREF_CHILD(x, Py_INCREF)
#define DECREF_CHILD(x) XREF_CHILD(x, Py_DECREF)

// The max time to wait for events from the window system
// before ticking over the main loop. Negative values mean wait forever.
static monotonic_t maximum_wait = -1;

static void
set_maximum_wait(monotonic_t val) {
    if (val >= 0 && (val < maximum_wait || maximum_wait < 0)) maximum_wait = val;
}

#define KITTY_HANDLED_SIGNALS SIGINT, SIGHUP, SIGTERM, SIGCHLD, SIGUSR1, SIGUSR2, 0

static void
mask_variadic_signals(int sentinel, ...) {
    sigset_t signals;
    sigemptyset(&signals);
    va_list valist;
    va_start(valist, sentinel);
    while (true) {
        int sig = va_arg(valist, int);
        if (sig == sentinel) break;
        sigaddset(&signals, sig);
    }
    va_end(valist);
#ifdef HAS_SIGNAL_FD
    sigprocmask(SIG_BLOCK, &signals, NULL);
#else
    struct sigaction act = {.sa_handler = SIG_IGN, .sa_flags = SA_RESTART, .sa_mask = signals};
    va_start(valist, sentinel);
    while (true) {
        int sig = va_arg(valist, int);
        if (sig == sentinel) break;
        sigaction(sig, &act, NULL);
    }
    va_end(valist);
#endif
}

static PyObject *
mask_kitty_signals_process_wide(PyObject *self UNUSED, PyObject *a UNUSED) {
    mask_variadic_signals(0, KITTY_HANDLED_SIGNALS);
    Py_RETURN_NONE;
}

static PyObject *
new_childmonitor_object(PyTypeObject *type, PyObject *args, PyObject UNUSED *kwds) {
    ChildMonitor *self;
    PyObject *dump_callback, *death_notify;
    int talk_fd = -1, listen_fd = -1;
    int ret;

    if (the_monitor) {
        PyErr_SetString(PyExc_RuntimeError, "Can have only a single ChildMonitor instance");
        return NULL;
    }
    if (!PyArg_ParseTuple(args, "OO|ii", &death_notify, &dump_callback, &talk_fd, &listen_fd)) return NULL;
    if ((ret = pthread_mutex_init(&children_lock, NULL)) != 0) {
        PyErr_Format(PyExc_RuntimeError, "Failed to create children_lock mutex: %s", strerror(ret));
        return NULL;
    }
    if ((ret = pthread_mutex_init(&talk_lock, NULL)) != 0) {
        PyErr_Format(PyExc_RuntimeError, "Failed to create talk_lock mutex: %s", strerror(ret));
        return NULL;
    }
    self = (ChildMonitor *)type->tp_alloc(type, 0);
    if (!init_loop_data(&self->io_loop_data, KITTY_HANDLED_SIGNALS)) return PyErr_SetFromErrno(PyExc_OSError);
    self->talk_fd = talk_fd;
    self->listen_fd = listen_fd;
    // Only processes running as the same user as us are allowed to talk to us
    // over UNIX sockets. In particular, the single instance socket is an
    // abstract UNIX socket on Linux, which any process on the system can
    // connect to.
    self->verify_talk_peer_uid = talk_fd > -1 && peer_credentials_are_available(talk_fd);
    self->verify_listen_peer_uid = listen_fd > -1 && peer_credentials_are_available(listen_fd);
    self->benchmark_wakeup_fd = -1;
    if (self == NULL) return PyErr_NoMemory();
    self->death_notify = death_notify;
    Py_INCREF(death_notify);
    if (dump_callback != Py_None) {
        self->dump_callback = dump_callback;
        Py_INCREF(dump_callback);
        self->parse_func = parse_worker_dump;
    } else self->parse_func = parse_worker;
    self->count = 0;
    children_fds[0].fd = self->io_loop_data.wakeup_read_fd;
    children_fds[1].fd = self->io_loop_data.signal_read_fd;
    children_fds[0].events = POLLIN;
    children_fds[1].events = POLLIN;
    children_fds[2].events = POLLIN;
    the_monitor = self;

    return (PyObject *)self;
}

static void
dealloc(ChildMonitor *self) {
    if (self->messages) {
        for (size_t i = 0; i < self->messages_count; i++) free(self->messages[i].data);
        free(self->messages);
        self->messages = NULL;
        self->messages_count = 0;
        self->messages_capacity = 0;
    }
    pthread_mutex_destroy(&children_lock);
    pthread_mutex_destroy(&talk_lock);
    Py_CLEAR(self->dump_callback);
    Py_CLEAR(self->death_notify);
    while (remove_queue_count) {
        remove_queue_count--;
        FREE_CHILD(remove_queue[remove_queue_count]);
    }
    while (add_queue_count) {
        add_queue_count--;
        FREE_CHILD(add_queue[add_queue_count]);
    }
    free_loop_data(&self->io_loop_data);
    Py_TYPE(self)->tp_free((PyObject *)self);
}

static PyObject *
handled_signals(ChildMonitor *self, PyObject *args UNUSED) {
    PyObject *ans = PyTuple_New(self->io_loop_data.num_handled_signals);
    if (ans) {
        for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(ans); i++) { PyTuple_SET_ITEM(ans, i, PyLong_FromLong((long)self->io_loop_data.handled_signals[i])); }
    }
    return ans;
}

static void
wakeup_io_loop(ChildMonitor *self, bool in_signal_handler) {
    wakeup_loop(&self->io_loop_data, in_signal_handler, "io_loop");
}

#ifdef _WIN32
#include <sddl.h>    // the graphics pipe's permissions
#include <aclapi.h>  // and their check
/* Called from child.c's process-exit thread-pool callback (the Windows stand-in
 * for SIGCHLD). Wake the io_loop so it reaps exited children. */
void
windows_wakeup_child_monitor(void) {
    if (the_monitor) wakeup_io_loop(the_monitor, false);
}

/* A background process kitty monitors, its handle and the thread pool wait
 * that wakes the io loop when it exits, at the same index as its pid in
 * monitored_pids. Python cannot do the waiting, since kitty's main loop holds
 * the Python lock while it waits for events, so a Python thread waiting on the
 * process ran only once something else woke kitty, and an idle kitty never
 * reported the exit. */
typedef struct { HANDLE process, wait; } MonitoredProcess;
static MonitoredProcess monitored_processes[arraysz(monitored_pids)];

static VOID CALLBACK
monitored_process_exited(PVOID ctx UNUSED, BOOLEAN timed_out UNUSED) { windows_wakeup_child_monitor(); }

static void
watch_monitored_process(size_t j, pid_t pid) {
    MonitoredProcess *m = monitored_processes + j;
    m->wait = NULL;
    m->process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (m->process && !RegisterWaitForSingleObject(&m->wait, m->process, monitored_process_exited, NULL, INFINITE, WT_EXECUTEONLYONCE))
        m->wait = NULL;
}

// Called with children_lock held
static void
forget_monitored_pid(size_t j) {
    MonitoredProcess *m = monitored_processes + j;
    if (m->wait) UnregisterWaitEx(m->wait, NULL);
    if (m->process) CloseHandle(m->process);
    size_t count = monitored_pids_count;
    remove_i_from_array(monitored_processes, j, count);
    remove_i_from_array(monitored_pids, j, monitored_pids_count);
}

/* Windows has no SIGUSR1, so a config-reload request (e.g. from the themes
 * kitten after it writes the chosen theme) is delivered via a per-process named
 * event. A dedicated thread waits on it and sets the same flag the SIGUSR1
 * handler would on POSIX, then wakes the io_loop. The event name embeds kitty's
 * pid so the kitten, which knows it via KITTY_PID, can open and signal it. */
static HANDLE reload_event = NULL;

static DWORD WINAPI
reload_event_waiter(LPVOID param) {
    HANDLE ev = (HANDLE)param;
    while (WaitForSingleObject(ev, INFINITE) == WAIT_OBJECT_0) {
        reload_config_signal_received = true;
        windows_wakeup_child_monitor();
    }
    return 0;
}

static void
start_windows_reload_listener(void) {
    if (reload_event) return;
    wchar_t name[64];
    _snwprintf(name, sizeof(name) / sizeof(name[0]), L"Local\\kitty-reload-%lu", (unsigned long)GetCurrentProcessId());
    reload_event = CreateEventW(NULL, FALSE, FALSE, name); /* auto-reset, initially non-signaled */
    if (reload_event) {
        HANDLE t = CreateThread(NULL, 0, reload_event_waiter, reload_event, 0, NULL);
        if (t) CloseHandle(t);
    }
}

/* Graphics-protocol side channel. Windows ConPTY (conhost) re-renders the child's
 * output into a text grid and drops escape sequences it does not understand, so
 * the kitty graphics protocol APC (\x1b_G...) written by a kitten never survives
 * the trip to kitty. Instead a kitten sends the transmit command straight to kitty
 * over this named pipe; we inject it into the target window's parser below, on the
 * io_loop thread, exactly like bytes read from a child. The image is then placed
 * with unicode placeholders, which are plain text and pass through conhost intact.
 * The pipe name embeds kitty's pid (the kitten knows it via KITTY_PID); the first
 * 8 bytes of each message are the target window id (little-endian), the rest is the
 * raw graphics command. */
#define GFX_QUEUE_SZ 64
typedef struct {
    id_type window_id;
    uint8_t *data;
    size_t sz;
    int stream_delta; // +1 or -1 as a stream opens or closes, with no data
} GfxInjection;
static GfxInjection gfx_queue[GFX_QUEUE_SZ];
static unsigned gfx_queue_count = 0;
static pthread_mutex_t gfx_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static bool gfx_listener_started = false;

/* Enqueue one chunk for injection, blocking (with backpressure on the pipe
 * connection) while the queue is full. Dropping is not an option: the payload
 * is a VT byte stream and a lost chunk would corrupt the window's parser state. */
static void
gfx_enqueue_chunk(id_type window_id, uint8_t *payload, size_t sz, int stream_delta) {
    for (;;) {
        pthread_mutex_lock(&gfx_queue_lock);
        if (gfx_queue_count < GFX_QUEUE_SZ) {
            gfx_queue[gfx_queue_count++] = (GfxInjection){.window_id = window_id, .data = payload, .sz = sz, .stream_delta = stream_delta};
            pthread_mutex_unlock(&gfx_queue_lock);
            windows_wakeup_child_monitor();
            return;
        }
        pthread_mutex_unlock(&gfx_queue_lock);
        windows_wakeup_child_monitor();
        Sleep(1);
    }
}

/* One thread per client connection, so a long-lived streaming client (a kitten
 * TUI routing its output around conhost) does not block one-shot clients (icat
 * image transmits, edit-in-kitty DCS). The first 8 bytes are the target window
 * id; every subsequent chunk is injected into that window's parser as it
 * arrives, so both one-shot messages and continuous streams work: the parser
 * is incremental and does not care how the bytes are split. */
static DWORD WINAPI
gfx_connection_handler(LPVOID param) {
    HANDLE pipe = (HANDLE)param;
    uint8_t hdr[8];
    size_t hread = 0;
    DWORD got = 0;
    while (hread < 8) {
        if (!ReadFile(pipe, hdr + hread, (DWORD)(8 - hread), &got, NULL) || got == 0) goto done;
        hread += got;
    }
    id_type window_id = 0;
    for (unsigned i = 0; i < 8; i++) window_id |= ((id_type)hdr[i]) << (8u * i);
    // The open and close marks travel through the same queue as the data, so
    // the io loop sees them in order with what the stream drew.
    gfx_enqueue_chunk(window_id, NULL, 0, 1);
    for (;;) {
        uint8_t *buf = malloc(1u << 16);
        if (!buf) break;
        if (!ReadFile(pipe, buf, 1u << 16, &got, NULL) || got == 0) {
            free(buf);
            break;
        }
        gfx_enqueue_chunk(window_id, buf, got, 0);
    }
    gfx_enqueue_chunk(window_id, NULL, 0, -1);
done:
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
    return 0;
}

// Token information of one class, which the caller frees
static void*
own_token_info(TOKEN_INFORMATION_CLASS which) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return NULL;
    DWORD sz = 0;
    GetTokenInformation(token, which, NULL, 0, &sz);
    void *ans = sz ? malloc(sz) : NULL;
    if (ans && !GetTokenInformation(token, which, ans, sz, &sz)) { free(ans); ans = NULL; }
    CloseHandle(token);
    return ans;
}

// Whether the pipe a new instance joined is kitty's own, its owner being the
// one kitty's own objects get
static bool
pipe_is_ours(HANDLE pipe, PSID owner_of_ours) {
    PSID owner = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    const bool ans = GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL, NULL, &sd) == ERROR_SUCCESS &&
                     owner && EqualSid(owner, owner_of_ours);
    if (sd) LocalFree(sd);
    return ans;
}

// One instance of the graphics pipe, or NULL once it cannot be kitty's own
static HANDLE
new_gfx_pipe_instance(const char *name, SECURITY_ATTRIBUTES *sa, PSID owner, bool first) {
    // Named pipes take clients over SMB too, so another machine signed in as
    // the user or an administrator could write into any kitty window. The
    // pipe is for programs on this machine only.
    HANDLE pipe = CreateNamedPipeA(
        name, PIPE_ACCESS_INBOUND | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES, 0, 1u << 16, 0, sa);
    if (pipe == INVALID_HANDLE_VALUE) {
        if (first) log_error("Not starting the graphics pipe, as %s already exists, made by another program", name);
        else log_error("Stopping the graphics pipe, as another instance of %s could not be made, Windows error %lu", name, GetLastError());
        return NULL;
    }
    if (!pipe_is_ours(pipe, owner)) {
        log_error("Stopping the graphics pipe, as %s now belongs to another program", name);
        CloseHandle(pipe);
        return NULL;
    }
    return pipe;
}

static DWORD WINAPI
graphics_pipe_waiter(LPVOID param) {
    (void)param;
    char name[64];
    snprintf(name, sizeof(name), "\\\\.\\pipe\\kitty-gfx-%lu", (unsigned long)GetCurrentProcessId());
    // The name can be predicted from kitty's pid, so another user on the
    // machine could create the pipe first and have kitty's instances join it,
    // under that user's permissions, then write into kitty's windows. So the
    // first instance must be the first of its name, every instance must be on
    // kitty's own pipe, and only kitty's own kind of process may use it. That
    // is the owner kitty's objects get, the user for an ordinary kitty and
    // Administrators for an elevated one, as Windows' own default grants, and
    // SYSTEM, behind a no write up label at kitty's integrity level, so an
    // elevated kitty takes no writes from the user's unelevated programs.
    TOKEN_OWNER *owner = own_token_info(TokenOwner);
    TOKEN_MANDATORY_LABEL *level = own_token_info(TokenIntegrityLevel);
    char *owner_sid = NULL, *level_sid = NULL, sddl[384];
    SECURITY_ATTRIBUTES sa = {.nLength = sizeof(sa)};
    if (!owner || !level || !ConvertSidToStringSidA(owner->Owner, &owner_sid) || !ConvertSidToStringSidA(level->Label.Sid, &level_sid) ||
        snprintf(sddl, sizeof(sddl), "D:P(A;;GA;;;%s)(A;;GA;;;SY)S:(ML;;NW;;;%s)", owner_sid, level_sid) >= (int)sizeof(sddl) ||
        !ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL)) {
        log_error("Not starting the graphics pipe, as its permissions could not be set up");
        goto end;
    }
    HANDLE pipe = new_gfx_pipe_instance(name, &sa, owner->Owner, true);
    while (pipe) {
        if (!ConnectNamedPipe(pipe, NULL)) {
            const DWORD err = GetLastError();
            if (err == ERROR_NO_DATA) {
                // The client left before it was taken, so this instance waits for the next one
                DisconnectNamedPipe(pipe);
                continue;
            }
            if (err != ERROR_PIPE_CONNECTED) {
                log_error("Stopping the graphics pipe, as waiting for a client failed with Windows error %lu", err);
                CloseHandle(pipe);
                break;
            }
        }
        // The next instance exists before this one can close, so the pipe's
        // name is never free for another program to take while kitty runs
        HANDLE next = new_gfx_pipe_instance(name, &sa, owner->Owner, false);
        HANDLE t = CreateThread(NULL, 0, gfx_connection_handler, pipe, 0, NULL);
        if (t) CloseHandle(t);
        else {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
        }
        pipe = next;
    }
end:
    if (sa.lpSecurityDescriptor) LocalFree(sa.lpSecurityDescriptor);
    if (owner_sid) LocalFree(owner_sid);
    if (level_sid) LocalFree(level_sid);
    free(owner); free(level);
    return 0;
}

static void
start_windows_graphics_listener(void) {
    if (gfx_listener_started) return;
    gfx_listener_started = true;
    HANDLE t = CreateThread(NULL, 0, graphics_pipe_waiter, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
#endif

static void *io_loop(void *data);
static void *talk_loop(void *data);
static void send_response_to_peer(id_type peer_id, const char *msg, size_t msg_sz, bool is_async_response);
static void wakeup_talk_loop(bool);
static bool add_peer_to_injection_queue(int peer_fd, int pipe_fd);
static int start_talk_thread(ChildMonitor *);
static bool talk_thread_started = false;

static bool
simple_read_from_pipe(int fd, void *data, size_t sz) {
    // read a small amount of data to a pipe handling only EINTR
    while (true) {
        ssize_t ret = read(fd, data, sz);
        if (ret == -1 && errno == EINTR) continue;
        return ret == (ssize_t)sz;
    }
}


static PyObject *
inject_peer(PyObject *s, PyObject *a) {
#define inject_peer_doc "inject_peer(fd) -> Start communication with a peer over the specified file descriptor"
    ChildMonitor *self = (ChildMonitor *)s;
    if (!PyLong_Check(a)) {
        PyErr_SetString(PyExc_TypeError, "peer fd must be an int");
        return NULL;
    }
    long fd = PyLong_AsLong(a);
    if (fd < 0) {
        PyErr_Format(PyExc_ValueError, "Invalid peer fd: %ld", fd);
        return NULL;
    }
    if ((errno = start_talk_thread(self)) != 0) return PyErr_SetFromErrno(PyExc_OSError);
    int fds[2] = {0};
    if (!self_pipe(fds, false)) {
        safe_close(fd, __FILE__, __LINE__);
        return PyErr_SetFromErrno(PyExc_OSError);
    }
    if (!add_peer_to_injection_queue(fd, fds[1])) {
        safe_close(fd, __FILE__, __LINE__);
        safe_close(fds[0], __FILE__, __LINE__);
        safe_close(fds[1], __FILE__, __LINE__);
        PyErr_SetString(PyExc_RuntimeError, "Too many peers waiting to be injected");
        return NULL;
    }
    wakeup_talk_loop(false);
    id_type peer_id = 0;
    bool ok = simple_read_from_pipe(fds[0], &peer_id, sizeof(peer_id));
    safe_close(fds[0], __FILE__, __LINE__);
    if (!ok) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to read peer id from self pipe");
        return NULL;
    }
    return PyLong_FromUnsignedLongLong(peer_id);
}

static PyObject *
start(PyObject *s, PyObject *a UNUSED) {
#define start_doc "start() -> Start the I/O thread"
    ChildMonitor *self = (ChildMonitor *)s;
    int ret;
    if (self->talk_fd > -1 || self->listen_fd > -1) {
        if ((errno = start_talk_thread(self)) != 0) return PyErr_SetFromErrno(PyExc_OSError);
    }
    ret = pthread_create(&self->io_thread, NULL, io_loop, self);
    if (ret != 0) return PyErr_Format(PyExc_OSError, "Failed to start I/O thread with error: %s", strerror(ret));
#ifdef _WIN32
    start_windows_reload_listener();
    start_windows_graphics_listener();
#endif

    Py_RETURN_NONE;
}

static PyObject *
wakeup(ChildMonitor *self, PyObject *args UNUSED) {
#define wakeup_doc "wakeup() -> wakeup the ChildMonitor I/O thread, forcing it to exit from poll() if it is waiting there."
    wakeup_io_loop(self, false);
    Py_RETURN_NONE;
}

static PyObject *
add_child(ChildMonitor *self, PyObject *args) {
#define add_child_doc "add_child(id, pid, fd, screen) -> Add a child."
    children_mutex(lock);
    if (self->count + add_queue_count >= MAX_CHILDREN) {
        PyErr_SetString(PyExc_ValueError, "Too many children");
        children_mutex(unlock);
        return NULL;
    }
    add_queue[add_queue_count] = EMPTY_CHILD;
#define A(attr) &add_queue[add_queue_count].attr
    if (!PyArg_ParseTuple(args, "kiiO", A(id), A(pid), A(fd), A(screen))) {
        children_mutex(unlock);
        return NULL;
    }
#undef A
    INCREF_CHILD(add_queue[add_queue_count]);
    add_queue_count++;
    children_mutex(unlock);
    wakeup_io_loop(self, false);
    Py_RETURN_NONE;
}

static const unsigned write_buf_limit = 100 * 1024 * 1024;

static bool
ensure_write_buf_space(Screen *screen, size_t sz, size_t limit) {
    if (screen->write_buf_sz - screen->write_buf_used >= sz) return true;
    const size_t pending = screen->write_buf_used - screen->write_buf_start;
    if (pending + sz > limit) return false;
    if (screen->write_buf_start) {
        memmove(screen->write_buf, screen->write_buf + screen->write_buf_start, pending);
        screen->write_buf_start = 0;
        screen->write_buf_used = pending;
    }
    if (screen->write_buf_sz - pending < sz) {
        screen->write_buf_sz = pending + sz;
        screen->write_buf = PyMem_RawRealloc(screen->write_buf, screen->write_buf_sz);
        if (screen->write_buf == NULL) { fatal("Out of memory."); }
    }
    return true;
}

#ifdef _WIN32
// Windows' console drops OSC from what a program reads and passes APC on. A
// kitten that asked for it, see dispatch_apc(), gets each whole OSC kitty
// writes to it here, from start on, as APC, which its loop unwraps.
static void
wrap_osc_replies(Screen *screen, size_t start, size_t limit) {
    if (!screen->wrap_osc_replies) return;
    const size_t n = screen->write_buf_used - start;
    size_t codes = 0;
    for (size_t i = 0; i + 1 < n; i++) if (screen->write_buf[start + i] == 0x1b && screen->write_buf[start + i + 1] == ']') codes++;
    if (!codes) return;
    static const char opener[] = "\x1b_kitty-osc;";
    uint8_t *src = malloc(n), *out = malloc(n + codes * sizeof(opener) + 1);
    if (!src || !out) { free(src); free(out); return; }
    memcpy(src, screen->write_buf + start, n);
    size_t o = 0, i = 0;
    while (i < n) {
        if (src[i] == 0x1b && i + 1 < n && src[i + 1] == ']') {
            size_t j = i + 2, end = 0;
            for (; j < n; j++) {
                if (src[j] == 0x07) { end = j + 1; break; }
                if (src[j] == 0x1b && j + 1 < n && src[j + 1] == '\\') { end = j + 2; break; }
            }
            if (end) {
                memcpy(out + o, opener, sizeof(opener) - 1); o += sizeof(opener) - 1;
                memcpy(out + o, src + i + 2, j - i - 2); o += j - i - 2;
                out[o++] = 0x1b; out[o++] = '\\';
                i = end;
                continue;
            }
        }
        out[o++] = src[i++];
    }
    screen->write_buf_used = start;
    if (ensure_write_buf_space(screen, o, limit)) {
        memcpy(screen->write_buf + screen->write_buf_used, out, o);
        screen->write_buf_used += o;
    } else {
        // No room for the longer form, so the replies go as they came
        memcpy(screen->write_buf + screen->write_buf_used, src, n);
        screen->write_buf_used += n;
    }
    free(src); free(out);
}
#define wrap_osc_replies_from(screen, start, limit) wrap_osc_replies(screen, start, limit)
#else
#define wrap_osc_replies_from(screen, start, limit)
#endif

#define schedule_write_to_child_generic(id, num, va_start, get_next_arg, va_end, found, too_much_data) \
    ChildMonitor *self = the_monitor;                                                                  \
    const char *data;                                                                                  \
    size_t szval, sz = 0;                                                                              \
    va_start(ap, num);                                                                                 \
    for (unsigned int i = 0; i < num; i++) {                                                           \
        get_next_arg(ap);                                                                              \
        sz += szval;                                                                                   \
    }                                                                                                  \
    va_end(ap);                                                                                        \
    children_mutex(lock);                                                                              \
    for (size_t i = 0; i < self->count; i++) {                                                         \
        if (children[i].id == id) {                                                                    \
            Screen *screen = children[i].screen;                                                       \
            screen_mutex(lock, write);                                                                 \
            if (!ensure_write_buf_space(screen, sz, write_buf_limit)) {                                \
                too_much_data = true;                                                                  \
                screen_mutex(unlock, write);                                                           \
                break;                                                                                 \
            }                                                                                          \
            found = true;                                                                              \
            const size_t written_from = screen->write_buf_used;                                        \
            va_start(ap, num);                                                                         \
            for (unsigned int i = 0; i < num; i++) {                                                   \
                get_next_arg(ap);                                                                      \
                memcpy(screen->write_buf + screen->write_buf_used, data, szval);                       \
                screen->write_buf_used += szval;                                                       \
            }                                                                                          \
            va_end(ap);                                                                                \
            wrap_osc_replies_from(screen, written_from, write_buf_limit);                              \
            if (screen->write_buf_sz > BUFSIZ && screen->write_buf_used < BUFSIZ) {                    \
                screen->write_buf_sz = BUFSIZ;                                                         \
                screen->write_buf = PyMem_RawRealloc(screen->write_buf, screen->write_buf_sz);         \
                if (screen->write_buf == NULL) { fatal("Out of memory."); }                            \
            }                                                                                          \
            if (screen->write_buf_used) wakeup_io_loop(self, false);                                   \
            screen_mutex(unlock, write);                                                               \
            break;                                                                                     \
        }                                                                                              \
    }                                                                                                  \
    children_mutex(unlock);

void
schedule_write_to_child_if_possible(id_type id, const char *data, size_t sz, bool *found, bool *too_much_data, size_t keep_space) {
    children_mutex(lock);
    ChildMonitor *self = the_monitor;
    *found = false;
    *too_much_data = false;
    size_t limit = write_buf_limit > keep_space ? write_buf_limit - keep_space : 0;
    for (size_t i = 0; i < self->count; i++) {
        if (children[i].id == id) {
            Screen *screen = children[i].screen;
            screen_mutex(lock, write);
            if (!ensure_write_buf_space(screen, sz, limit)) {
                *too_much_data = true;
                screen_mutex(unlock, write);
                break;
            }
            *found = true;
            const size_t written_from = screen->write_buf_used;
            memcpy(screen->write_buf + screen->write_buf_used, data, sz);
            screen->write_buf_used += sz;
            wrap_osc_replies_from(screen, written_from, limit);
            if (screen->write_buf_sz > BUFSIZ && screen->write_buf_used < BUFSIZ) {
                screen->write_buf_sz = BUFSIZ;
                screen->write_buf = PyMem_RawRealloc(screen->write_buf, screen->write_buf_sz);
                if (screen->write_buf == NULL) { fatal("Out of memory."); }
            }
            if (screen->write_buf_used) wakeup_io_loop(self, false);
            screen_mutex(unlock, write);
            break;
        }
    }
    children_mutex(unlock);
}

bool
schedule_write_to_child(id_type id, unsigned num, ...) {
    va_list ap;
    bool too_much_data = false, found = false;
#define get_next_arg(ap)             \
    data = va_arg(ap, const char *); \
    szval = va_arg(ap, size_t);
    schedule_write_to_child_generic(id, num, va_start, get_next_arg, va_end, found, too_much_data);
#undef get_next_arg
    if (too_much_data) log_error("Too much data being written to child with id: %llu dropping it", id);
    return found;
}

bool
schedule_write_to_child_python(id_type id, const char *prefix, PyObject *ap, const char *suffix) {
    if (!PyTuple_Check(ap)) return false;
    bool has_prefix = prefix && prefix[0], has_suffix = suffix && suffix[0];
    const size_t extra = (has_prefix ? 1 : 0) + (has_suffix ? 1 : 0);
    size_t num = PyTuple_GET_SIZE(ap) + extra;
    Py_ssize_t pidx;
#define py_start(ap, num) pidx = 0;
#define py_end(ap) pidx = 0;
#define get_next_arg(ap)                                                                                     \
    {                                                                                                        \
        size_t pidxf = pidx++;                                                                               \
        if (pidxf == 0 && has_prefix) {                                                                      \
            data = prefix;                                                                                   \
            szval = strlen(prefix);                                                                          \
        } else {                                                                                             \
            if (has_prefix) pidxf--;                                                                         \
            if (has_suffix && pidxf >= (size_t)PyTuple_GET_SIZE(ap)) {                                       \
                data = suffix;                                                                               \
                szval = strlen(suffix);                                                                      \
            } else {                                                                                         \
                PyObject *t = PyTuple_GET_ITEM(ap, pidxf);                                                   \
                if (PyBytes_Check(t)) {                                                                      \
                    data = PyBytes_AS_STRING(t);                                                             \
                    szval = PyBytes_GET_SIZE(t);                                                             \
                } else {                                                                                     \
                    Py_ssize_t usz;                                                                          \
                    data = PyUnicode_AsUTF8AndSize(t, &usz);                                                 \
                    szval = usz;                                                                             \
                    if (!data) fatal("Failed to convert object to bytes in schedule_write_to_child_python"); \
                }                                                                                            \
            }                                                                                                \
        }                                                                                                    \
    }
    bool found = false, too_much_data = false;
    schedule_write_to_child_generic(id, num, py_start, get_next_arg, py_end, found, too_much_data);
    if (too_much_data) log_error("Too much data being written to child with id: %llu dropping it", id);
    return found;
#undef py_start
#undef py_end
#undef get_next_arg
}

static PyObject *
needs_write(ChildMonitor UNUSED *self, PyObject *args) {
#define needs_write_doc "needs_write(id, data) -> Queue data to be written to child."
    unsigned long id;
    Py_buffer buf;
    if (!PyArg_ParseTuple(args, "ky*", &id, &buf)) return NULL;
    if (schedule_write_to_child(id, 1, buf.buf, (size_t)buf.len)) { Py_RETURN_TRUE; }
    Py_RETURN_FALSE;
}

static PyObject *
shutdown_monitor(ChildMonitor *self, PyObject *a UNUSED) {
#define shutdown_monitor_doc "shutdown_monitor() -> Shutdown the monitor loop."
    self->shutting_down = true;
    wakeup_talk_loop(false);
    wakeup_io_loop(self, false);
    int ret = pthread_join(self->io_thread, NULL);
    if (ret != 0) return PyErr_Format(PyExc_OSError, "Failed to join() I/O thread with error: %s", strerror(ret));
    if (talk_thread_started) {
        ret = pthread_join(self->talk_thread, NULL);
        if (ret != 0) return PyErr_Format(PyExc_OSError, "Failed to join() talk thread with error: %s", strerror(ret));
    }
    talk_thread_started = false;
    Py_RETURN_NONE;
}

static PyObject *
set_wakeup_fd(ChildMonitor *self, PyObject *args) {
#define set_wakeup_fd_doc "set_wakeup_fd(fd) -> Set a fd to write to instead of waking the main loop (for benchmarking)."
    int fd;
    if (!PyArg_ParseTuple(args, "i", &fd)) return NULL;
    self->benchmark_wakeup_fd = fd;
    Py_RETURN_NONE;
}

static bool parse_input(ChildMonitor *self);

static PyObject *
parse_input_once(ChildMonitor *self, PyObject *a UNUSED) {
#define parse_input_once_doc "parse_input_once() -> Call parse_input once. Returns True if any input was consumed."
    if (parse_input(self)) { Py_RETURN_TRUE; }
    Py_RETURN_FALSE;
}

static bool
do_parse(ChildMonitor *self, Screen *screen, monotonic_t now, bool flush) {
    ParseData pd = {.dump_callback = self->dump_callback, .now = now};
    const bool had_url_highlight = screen->url_ranges.count > 0;
    const MouseShape pointer_shape_before = screen_pointer_shape(screen);
    self->parse_func(screen, &pd, flush);
    // Apply pointer shape changes once per parse and only if the shape
    // actually changed, so that a program doing a pop followed by a push of
    // the same shape does not touch the OS pointer, which would restart
    // animated pointers. This also handles switching to/from the alternate
    // screen, which has its own pointer shape stack.
    if (screen_pointer_shape(screen) != pointer_shape_before) update_pointer_shape_for_kitty_window(screen->window_id);
    if (had_url_highlight && !screen->url_ranges.count) link_hover_cleared_by_output(screen);
    if (pd.input_read) {
        if (pd.write_space_created) wakeup_io_loop(self, false);
        if (screen->paused_rendering.expires_at) set_maximum_wait(MAX(0, screen->paused_rendering.expires_at - now));
    }
    // Bytes held until input_delay has passed. The I/O thread wakes the main loop when they are ready.
    screen->input_held = !pd.input_read && pd.has_pending_input;
    screen->input_parsed = pd.input_read;
    return pd.input_read;
}

static void
mark_os_windows_with_held_input(void) {
    // Painting an OS window whose only new output is held draws the old frame, and the
    // turn that parses the held bytes paints again because it ignores repaint_delay.
    // A window that parsed new output this turn is painted anyway.
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        OSWindow *w = global_state.os_windows + i;
        bool held = false, parsed = false;
        for (size_t t = 0; t < w->num_tabs; t++) {
            Tab *tab = w->tabs + t;
            for (size_t c = 0; c < tab->num_windows; c++) {
                Screen *screen = tab->windows[c].render_data.screen;
                if (!screen) continue;
                held |= screen->input_held;
                parsed |= screen->input_parsed;
            }
        }
        w->input_held = held && !parsed;
    }
}

static bool
parse_input(ChildMonitor *self) {
    // Parse all available input that was read in the I/O thread.
    size_t count = 0, remove_count = 0;
    bool input_read = false, reload_config_called = false, input_held = false;
    monotonic_t now = monotonic();
    children_mutex(lock);
    while (remove_queue_count) {
        remove_queue_count--;
        remove_notify[remove_count] = remove_queue[remove_queue_count];
        INCREF_CHILD(remove_notify[remove_count]);
        remove_count++;
        FREE_CHILD(remove_queue[remove_queue_count]);
    }

    if (UNLIKELY(kill_signal_received || reload_config_signal_received)) {
        if (kill_signal_received) {
            global_state.quit_request = IMPERATIVE_CLOSE_REQUESTED;
            global_state.quit_cause = QUIT_CAUSE_SIGNAL;
            global_state.has_pending_closes = true;
            if (self->benchmark_wakeup_fd < 0) request_tick_callback();
            kill_signal_received = false;
        } else if (reload_config_signal_received) {
            reload_config_signal_received = false;
            reload_config_called = true;
        }
    }
    // Parse on signal turns too. The I/O thread does not wake the main loop again
    // for input it already woke it for, so skipping it here would stall it.
    count = self->count;
    for (size_t i = 0; i < count; i++) {
        scratch[i] = children[i];
        INCREF_CHILD(scratch[i]);
    }
    children_mutex(unlock);

    Message *msgs = NULL;
    size_t msgs_count = 0;
    talk_mutex(lock);
    if (UNLIKELY(self->messages_count)) {
        msgs = malloc(sizeof(Message) * self->messages_count);
        if (msgs) {
            memcpy(msgs, self->messages, sizeof(Message) * self->messages_count);
            msgs_count = self->messages_count;
        }
        memset(self->messages, 0, sizeof(Message) * self->messages_capacity);
        self->messages_count = 0;
    }
    talk_mutex(unlock);

    if (msgs_count) {
        for (size_t i = 0; i < msgs_count; i++) {
            Message *msg = msgs + i;
            PyObject *resp = NULL;
            if (msg->data) {
                // The length must be passed as Py_ssize_t: PY_SSIZE_T_CLEAN is
                // set, so y# reads eight bytes here. Passing an int is harmless
                // on the SysV ABI, where this argument still lands in a register
                // and the write to its low half zeroes the top. Win64 passes only
                // four arguments in registers, so this one is the first on the
                // stack, and four bytes of stale stack were being read as the top
                // half of the length. The result was a nonsense size and a
                // MemoryError instead of a remote control command.
                resp = PyObject_CallMethod(
                    global_state.boss,
                    "peer_message_received",
                    "y#KO",
                    msg->data,
                    (Py_ssize_t)msg->sz,
                    msg->peer_id,
                    msg->is_remote_control_peer ? Py_True : Py_False);
                free(msg->data);
                if (!resp) PyErr_Print();
            }
            if (resp) {
                if (PyBytes_Check(resp)) send_response_to_peer(msg->peer_id, PyBytes_AS_STRING(resp), PyBytes_GET_SIZE(resp), false);
                else if (resp == Py_None) send_response_to_peer(msg->peer_id, NULL, 0, false);
                else if (resp == Py_True) send_response_to_peer(msg->peer_id, NULL, 0, true);
                Py_CLEAR(resp);
            } else send_response_to_peer(msg->peer_id, NULL, 0, false);
        }
        free(msgs);
        msgs = NULL;
    }

    while (remove_count) {
        // must be done while no locks are held, since the locks are non-recursive and
        // the python function could call into other functions in this module
        remove_count--;
        if (remove_notify[remove_count].screen && do_parse(self, remove_notify[remove_count].screen, now, true)) input_read = true;
        PyObject *t = PyObject_CallFunction(
            self->death_notify,
#ifdef _WIN32
            "kOLO",
#else
            "kOiO",
#endif
            remove_notify[remove_count].id,
            remove_notify[remove_count].child_died ? Py_True : Py_False,
            remove_notify[remove_count].exit_status,
            remove_notify[remove_count].close_requested ? Py_True : Py_False);
        if (t == NULL) PyErr_Print();
        else Py_DECREF(t);
        FREE_CHILD(remove_notify[remove_count]);
    }

    for (size_t i = 0; i < count; i++) {
        if (!scratch[i].needs_removal) {
            if (do_parse(self, scratch[i].screen, now, false)) input_read = true;
            else if (scratch[i].screen->input_held) input_held = true;
        } else scratch[i].screen->input_held = scratch[i].screen->input_parsed = false;
        DECREF_CHILD(scratch[i]);
    }
    if (input_held) mark_os_windows_with_held_input();
    else
        for (size_t i = 0; i < global_state.num_os_windows; i++) global_state.os_windows[i].input_held = false;
    if (reload_config_called) { call_boss(load_config_file, NULL); }
    return input_read;
}

static bool
mark_child_for_close(ChildMonitor *self, id_type window_id) {
    bool found = false;
    children_mutex(lock);
    for (size_t i = 0; i < self->count; i++) {
        if (children[i].id == window_id) {
            children[i].needs_removal = true;
            children[i].close_requested = true;
            found = true;
            break;
        }
    }
    if (!found) {
        for (size_t i = 0; i < add_queue_count; i++) {
            if (add_queue[i].id == window_id) {
                add_queue[i].needs_removal = true;
                add_queue[i].close_requested = true;
                found = true;
                break;
            }
        }
    }
    children_mutex(unlock);
    wakeup_io_loop(self, false);
    return found;
}


static PyObject *
mark_for_close(ChildMonitor *self, PyObject *args) {
#define mark_for_close_doc "Mark a child to be removed from the child monitor"
    id_type window_id;
    if (!PyArg_ParseTuple(args, "K", &window_id)) return NULL;
    if (mark_child_for_close(self, window_id)) { Py_RETURN_TRUE; }
    Py_RETURN_FALSE;
}

static bool
pty_resize(int fd, struct winsize *dim) {
#ifdef _WIN32
    // No ioctl on Windows: resize the pseudoconsole directly.
    extern int windows_pty_resize_for(int read_fd, int cols, int rows);
    windows_pty_resize_for(fd, dim->ws_col, dim->ws_row);
    return true;
#else
    while (true) {
        if (ioctl(fd, TIOCSWINSZ, dim) == -1) {
            if (errno == EINTR) continue;
            if (errno != EBADF && errno != ENOTTY) {
                log_error("Failed to resize tty associated with fd: %d with error: %s", fd, strerror(errno));
                return false;
            }
        }
        break;
    }
    return true;
#endif
}

static PyObject *
resize_pty(ChildMonitor *self, PyObject *args) {
#define resize_pty_doc "Resize the pty associated with the specified child"
    unsigned long window_id;
    struct winsize dim;
    int fd = -1;
    if (!PyArg_ParseTuple(args, "kHHHH", &window_id, &dim.ws_row, &dim.ws_col, &dim.ws_xpixel, &dim.ws_ypixel)) return NULL;
    children_mutex(lock);
#define FIND(queue, count)                   \
    {                                        \
        for (size_t i = 0; i < count; i++) { \
            if (queue[i].id == window_id) {  \
                fd = queue[i].fd;            \
                break;                       \
            }                                \
        }                                    \
    }
    FIND(children, self->count);
#ifdef _WIN32
    // A kitten drawing over the side channel owns the screen. Resizing the
    // console now would have conhost repaint its own copy, which never held the
    // kitten's UI, right over it. Such a kitten reads its size from the in-band
    // notification, which it asked for, so hold the console back until its
    // stream closes. A stream with no in-band notification, such as the ssh
    // kitten's while ssh draws through the console, holds nothing back, and
    // neither does the standalone ConPTY, which repaints nothing on a resize.
    extern bool windows_pty_is_on_standalone_conpty(int read_fd);
    for (size_t i = 0; fd != -1 && i < self->count; i++) {
        if (children[i].id != window_id) continue;
        if (children[i].side_channel_streams && children[i].screen->modes.mINBAND_RESIZE_NOTIFICATION && !windows_pty_is_on_standalone_conpty(fd)) {
            children[i].held_resize.pending = true;
            children[i].held_resize.cols = dim.ws_col;
            children[i].held_resize.rows = dim.ws_row;
            fd = -2;
        } else {
            // This size reaches the console now, so a size held back earlier,
            // such as by a kitten that turned its notification off on exit just
            // before its stream closed, must not be applied over it later.
            children[i].held_resize.pending = false;
        }
    }
#endif
    if (fd == -1) FIND(add_queue, add_queue_count);
    if (fd >= 0) {
        if (!pty_resize(fd, &dim)) PyErr_SetFromErrno(PyExc_OSError);
    } else if (fd == -1) log_error("Failed to send resize signal to child with id: %lu (children count: %u) (add queue: %zu)", window_id, self->count, add_queue_count);
    children_mutex(unlock);
    if (PyErr_Occurred()) return NULL;
    Py_RETURN_NONE;
}

bool
set_iutf8(int UNUSED fd, bool UNUSED on) {
#ifdef IUTF8
    struct termios attrs;
    if (tcgetattr(fd, &attrs) != 0) return false;
    if (on) attrs.c_iflag |= IUTF8;
    else attrs.c_iflag &= ~IUTF8;
    if (tcsetattr(fd, TCSANOW, &attrs) != 0) return false;
#endif
    return true;
}

static PyObject *
pyset_iutf8(ChildMonitor *self, PyObject *args) {
    id_type window_id;
    int on;
    PyObject *found = Py_False;
    if (!PyArg_ParseTuple(args, "Kp", &window_id, &on)) return NULL;
    children_mutex(lock);
    for (size_t i = 0; i < self->count; i++) {
        if (children[i].id == window_id) {
            found = Py_True;
            if (!set_iutf8(children_fds[EXTRA_FDS + i].fd, on & 1)) PyErr_SetFromErrno(PyExc_OSError);
            break;
        }
    }
    children_mutex(unlock);
    if (PyErr_Occurred()) return NULL;
    Py_INCREF(found);
    return found;
}

#undef FREE_CHILD
#undef INCREF_CHILD
#undef DECREF_CHILD

static bool
cursor_needs_render(Window *w) {
    return memcmp(&w->render_data.screen->last_rendered.cursor, &w->render_data.screen->cursor_render_info, sizeof(CursorRenderInfo)) != 0;
}

static bool
collect_cursor_info(CursorRenderInfo *ans, Window *w, monotonic_t now, OSWindow *os_window) {
    WindowRenderData *rd = &w->render_data;
    const Cursor *cursor;
    if (screen_is_overlay_active(rd->screen)) {
        // Do not force the cursor to be visible here for the sake of some programs that prefer it hidden
        cursor = &(rd->screen->overlay_line.original_line.cursor);
        ans->x = rd->screen->overlay_line.cursor_x;
        ans->y = rd->screen->overlay_line.ynum;
    } else {
        cursor = rd->screen->paused_rendering.expires_at ? &rd->screen->paused_rendering.cursor : rd->screen->cursor;
        ans->x = cursor->x;
        ans->y = cursor->y;
    }
    ans->is_visible = false;
    ans->multicursor_count = 0;
    ans->cursor_opacity = 1;
    ans->text_blink_opacity = 1;
    // Use the scroll position of the rendered frame so the cursor matches the frozen text while rendering is paused
    if (!rendered_scrolled_by(rd->screen)) {
        ans->multicursor_count = screen_multi_cursor_count(rd->screen);
        ans->is_visible = screen_is_cursor_visible(rd->screen);
#ifdef _WIN32
        // conhost hands kitty a PSReadLine repaint in two pieces about 10 ms
        // apart, the cursor hide alone, then the text and the cursor show. A
        // frame drawn between them had no cursor, so it flashed on every key.
        // The standalone ConPTY sends such pieces too, about 2 ms apart, which
        // a frame still falls between now and then.
        // A hide shorter than this keeps the cursor where it was last shown,
        // and a real hide takes effect once it has lasted this long. It counts
        // from the hide itself, so one made while the window was not drawn
        // never shows, and a switch to the other buffer, as a program entering
        // the alternate screen makes, never carries the cursor across.
        const monotonic_t brief_hide = ms_to_monotonic_t(50ll);
        if (ans->is_visible) {
            w->shown_cursor.x = ans->x;
            w->shown_cursor.y = ans->y;
            w->shown_cursor.linebuf = rd->screen->linebuf;
            w->shown_cursor.valid = true;
        } else if (w->shown_cursor.valid && w->shown_cursor.linebuf == rd->screen->linebuf && !screen_is_overlay_active(rd->screen)) {
            const monotonic_t hidden_for = now - rd->screen->cursor_hidden_at;
            if (hidden_for >= 0 && hidden_for < brief_hide) {
                ans->is_visible = true;
                ans->x = w->shown_cursor.x;
                ans->y = w->shown_cursor.y;
                set_maximum_wait(brief_hide - hidden_for);
            }
        }
#endif
    }
    if (!ans->is_visible && ans->multicursor_count == 0 && !rd->screen->sgr_blink_was_used) return cursor_needs_render(w);
    monotonic_t time_since_start_blink = now - os_window->cursor_blink_zero_time;
    const bool allow_blinking = OPT(cursor_blink_interval) > 0;
    const bool blink_has_ceased = OPT(cursor_stop_blinking_after) != 0 && time_since_start_blink > OPT(cursor_stop_blinking_after);
    const bool cursor_blinking = !cursor->non_blinking && os_window->is_focused;
    float blink_opacity = 1.f;
    if (allow_blinking && !blink_has_ceased && (cursor_blinking || rd->screen->sgr_blink_was_used)) {
        if (animation_is_valid(OPT(animation.cursor))) {
            monotonic_t duration = OPT(cursor_blink_interval) * 2;
            monotonic_t time_into_cycle = time_since_start_blink % duration;
            double frac_into_cycle = (double)time_into_cycle / (double)duration;
            blink_opacity = (float)apply_easing_curve(OPT(animation.cursor), frac_into_cycle, duration);
            set_maximum_wait(ANIMATION_SAMPLE_WAIT);
        } else {
            monotonic_t n = time_since_start_blink / OPT(cursor_blink_interval);
            blink_opacity = 1 - n % 2;
            set_maximum_wait((n + 1) * OPT(cursor_blink_interval) - time_since_start_blink);
        }
    }
    ans->text_blink_opacity = blink_opacity;
    ans->cursor_opacity = cursor_blinking ? blink_opacity : 1.0f;
    ans->shape = cursor->shape ? cursor->shape : OPT(cursor_shape);
    ans->is_focused = os_window->is_focused;
    return cursor_needs_render(w);
}

static void
change_menubar_title(PyObject *title UNUSED) {
#ifdef __APPLE__
    static PyObject *current_title = NULL;
    if (title != current_title) {
        current_title = title;
        if (title && OPT(macos_show_window_title_in) & MENUBAR) update_menu_bar_title(title);
    }
#endif
}

static void
sync_ime_position_with_cursor(OSWindow *os_window, Window *w) {
    // Key presses update the IME position but cursor motion caused by child
    // output, such as the echo of text committed by the IME, does not. Without
    // this the next composition starts with a stale anchor and its candidate
    // window flashes at the old position before jumping to the cursor.
    Screen *screen = w->render_data.screen;
    OverlayLine *ol = &screen->overlay_line;
    if (screen_is_overlay_active(screen)) {
        // During a composition the IME is anchored to the pre-edit text, see
        // render_overlay_line(), so resync with the cursor once it ends.
        ol->last_ime_cursor.valid = false;
        return;
    }
    const index_type x = screen->cursor->x, y = screen->cursor->y;
    if (ol->last_ime_cursor.valid && ol->last_ime_cursor.x == x && ol->last_ime_cursor.y == y) return;
    ol->last_ime_cursor.x = x;
    ol->last_ime_cursor.y = y;
    ol->last_ime_cursor.valid = true;
    // Redundant updates are dropped by the platform backends
    update_ime_state_in_os_window(os_window, w, 0);
}

static bool
prepare_to_render_os_window(
    OSWindow *os_window,
    monotonic_t now,
    unsigned int *active_window_id,
    color_type *active_window_bg,
    unsigned int *num_visible_windows,
    bool *all_windows_have_same_bg,
    bool scan_for_animated_images) {
#define TD os_window->tab_bar_render_data
    bool needs_render = os_window->needs_render;
    os_window->needs_render = false;
    bool was_previously_rendered_with_layers = os_window->needs_layers;
    os_window->needs_layers =
        (!global_state.supports_framebuffer_srgb || effective_os_window_alpha(os_window) < 1.f || os_window->live_resize.in_progress ||
         (background_image_for_os_window(os_window) != NULL) || os_window->shader_anim.has_active_shaders);
    if (TD.screen && os_window->num_tabs && !os_window->has_too_few_tabs) {
        if (!os_window->tab_bar_data_updated) {
            call_boss(update_tab_bar_data, "K", os_window->id);
            os_window->tab_bar_data_updated = true;
        }
        // we never render a cursor in the tab bar
        CursorRenderInfo *cri = &TD.screen->cursor_render_info;
        zero_at_ptr(cri);
        cri->x = TD.screen->cursor->x;
        cri->y = TD.screen->cursor->y;
        if (send_cell_data_to_gpu(TD.vao_idx, TD.screen, os_window)) needs_render = true;
        os_window->needs_layers = os_window->needs_layers || screen_needs_rendering_in_layers(os_window, NULL, TD.screen);
    }
    if (OPT(mouse_hide.hide_wait) > 0 && !is_mouse_hidden(os_window)) {
        if (now - os_window->last_mouse_activity_at >= OPT(mouse_hide.hide_wait)) hide_mouse(os_window);
        else set_maximum_wait(OPT(mouse_hide.hide_wait) - now + os_window->last_mouse_activity_at);
    }
    Tab *tab = os_window->tabs + os_window->active_tab;
    *active_window_bg = OPT(background);
    *all_windows_have_same_bg = true;
    *num_visible_windows = 0;
    color_type first_window_bg = 0;
    os_window->needs_layers = os_window->needs_layers || (OPT(cursor_trail) && tab->cursor_trail.needs_render);
    for (unsigned int i = 0; i < tab->num_windows; i++) {
        Window *w = tab->windows + i;
#define WD w->render_data
        if (w->visible && WD.screen) {
            screen_check_pause_rendering(WD.screen, now);
            *num_visible_windows += 1;
            color_type window_bg =
                colorprofile_to_color(
                    WD.screen->color_profile, WD.screen->color_profile->overridden.default_bg, WD.screen->color_profile->configured.default_bg)
                    .rgb;
            if (*num_visible_windows == 1) first_window_bg = window_bg;
            if (first_window_bg != window_bg) *all_windows_have_same_bg = false;
            if (w->last_drag_scroll_at > 0) {
                if (now - w->last_drag_scroll_at >= ms_to_monotonic_t(20ll)) {
                    if (drag_scroll(w, os_window)) {
                        w->last_drag_scroll_at = now;
                        set_maximum_wait(ms_to_monotonic_t(20ll));
                        needs_render = true;
                    } else w->last_drag_scroll_at = 0;
                } else set_maximum_wait(now - w->last_drag_scroll_at);
            }
            bool is_active_window = i == tab->active_window;
            if (is_active_window) {
                *active_window_id = w->id;
                if (collect_cursor_info(&WD.screen->cursor_render_info, w, now, os_window)) needs_render = true;
                WD.screen->cursor_render_info.is_focused = os_window->is_focused;
                if (global_state.ime_used && os_window->is_focused) sync_ime_position_with_cursor(os_window, w);
                set_os_window_title_from_window(w, os_window);
                *active_window_bg = window_bg;
                {
                    // Fire events for shell integration command and alternate screen changes
                    // in the active window that happened since the last check. This is just
                    // a few integer comparisons per frame. The check time includes the
                    // change times seen, as input can be parsed after now was captured.
                    const Screen *scr = WD.screen;
                    const monotonic_t since = os_window->screen_state_checked_at;
                    monotonic_t latest = now;
#define CHECK(field, event)                                                         \
    if (scr->field > since) {                                                       \
        os_window->shader_anim_event_registry |= (1u << SHADER_ANIM_EVENT_##event); \
        latest = MAX(latest, scr->field);                                           \
    }
                    CHECK(command_state.started_at, COMMAND_START);
                    CHECK(command_state.finished_at, COMMAND_FINISH);
                    CHECK(alternate_screen.entered_at, ALTERNATE_SCREEN_ENTER);
                    CHECK(alternate_screen.exited_at, ALTERNATE_SCREEN_EXIT);
#undef CHECK
                    os_window->screen_state_checked_at = MAX(since, latest);
                }
                if (OPT(cursor_trail)) {
                    if (os_window->last_active_tab != os_window->active_tab && os_window->last_active_tab < os_window->num_tabs) {
                        tab->cursor_trail = os_window->tabs[os_window->last_active_tab].cursor_trail;
                        tab->cursor_trail.needs_render = true;
                        tab->cursor_trail.updated_at = now;
                        os_window->cursor_blink_zero_time = now;
                    }
                    bool was_rendering = tab->cursor_trail.needs_render;
                    if (update_cursor_trail(&tab->cursor_trail, w, now, os_window)) {
                        needs_render = true;
                        // A max wait of zero causes key input processing to be
                        // slow so handle the case of OPT(repaint_delay) == 0, see https://github.com/kovidgoyal/kitty/pull/8066
                        set_maximum_wait(MAX(OPT(repaint_delay), ms_to_monotonic_t(1ll)));
                    } else if (OPT(cursor_trail) > now - WD.screen->cursor->position_changed_by_client_at) {
                        // If update_cursor_trail failed due to time threshold, the trail animation
                        // should be evaluated again shortly. Schedule next update when enough time
                        // has passed since the cursor was last moved.
                        set_maximum_wait(OPT(cursor_trail) - now + WD.screen->cursor->position_changed_by_client_at);
                    }
                    if (tab->cursor_trail.target_updated) os_window->shader_anim_event_registry |= (1u << SHADER_ANIM_EVENT_CURSOR_TRAIL_MOVE);
                    if (was_rendering && !tab->cursor_trail.needs_render) os_window->shader_anim_event_registry |= (1u << SHADER_ANIM_EVENT_CURSOR_TRAIL_STOP);
                }
            } else {
                if (WD.screen->cursor_render_info.render_even_when_unfocused) {
                    if (collect_cursor_info(&WD.screen->cursor_render_info, w, now, os_window)) needs_render = true;
                    WD.screen->cursor_render_info.is_focused = false;
                } else {
                    if (WD.screen->sgr_blink_was_used) {
                        if (collect_cursor_info(&WD.screen->cursor_render_info, w, now, os_window)) needs_render = true;
                        WD.screen->cursor_render_info.is_focused = false;
                    } else {
                        WD.screen->cursor_render_info.text_blink_opacity = 1;
                    }
                    WD.screen->cursor_render_info.cursor_opacity = 0;
                }
            }
            if (scan_for_animated_images) {
                monotonic_t min_gap;
                if (scan_active_animations(WD.screen->grman, now, &min_gap, true)) needs_render = true;
                if (min_gap < MONOTONIC_T_MAX) {
                    global_state.check_for_active_animated_images = true;
                    set_maximum_wait(min_gap);
                }
            }
            if (send_cell_data_to_gpu(WD.vao_idx, WD.screen, os_window)) needs_render = true;
            // Must be after send_cell_data_to_gpu() as that updates the graphics layers, which
            // determine whether there are images that need rendering in layers. Otherwise, a newly
            // placed image is not drawn until something else causes a re-render, see #10875
            os_window->needs_layers = os_window->needs_layers || screen_needs_rendering_in_layers(os_window, w, WD.screen);
            if (WD.screen->start_visual_bell_at | WD.screen->start_drag_overlay_at) needs_render = true;
            if (OPT(progress_bar) != PROGRESS_BAR_HIDDEN && WD.screen->progress_state == PROGRESS_STATE_INDETERMINATE) needs_render = true;
            // Prepare window title bar screen data for GPU
            WindowRenderData *trd = &w->window_title_render_data;
            if (trd->screen && trd->geometry.bottom > trd->geometry.top && trd->geometry.right > trd->geometry.left) {
                trd->screen->cursor_render_info.is_visible = false;
                if (send_cell_data_to_gpu(trd->vao_idx, trd->screen, os_window)) needs_render = true;
            }
        }
    }
    if (OPT(cursor_stop_blinking_after) > 0) {
        monotonic_t time_since_last_activity = now - os_window->cursor_blink_zero_time;
        bool blink_has_ceased = time_since_last_activity > OPT(cursor_stop_blinking_after);
        if (blink_has_ceased && !os_window->user_is_idle) {
            os_window->user_is_idle = true;
            os_window->shader_anim_event_registry |= (1u << SHADER_ANIM_EVENT_USER_IDLE);
        } else if (!blink_has_ceased && OPT(cursor_blink_interval) <= 0 && os_window->shader_anim.has_active_shaders) {
            // cursor blinking is disabled so collect_cursor_info won't schedule a wakeup for
            // this deadline; do it here so user-idle fires on time
            set_maximum_wait(OPT(cursor_stop_blinking_after) - time_since_last_activity);
        }
    }
    {
        ShaderAnimEventMask events = os_window->shader_anim_event_registry;
        if (os_window->active_tab != os_window->last_active_tab)
            events |= (1u << SHADER_ANIM_EVENT_TAB_CHANGE) | (1u << SHADER_ANIM_EVENT_WINDOW_FOCUS_IN) | (1u << SHADER_ANIM_EVENT_WINDOW_FOCUS_OUT);
        if (*active_window_id && *active_window_id != os_window->last_active_window_id)
            events |= (1u << SHADER_ANIM_EVENT_WINDOW_FOCUS_IN) | (1u << SHADER_ANIM_EVENT_WINDOW_FOCUS_OUT);
        const ShaderAnimState before = os_window->shader_anim;
        monotonic_t min_step = update_custom_shader_animations(events, now, os_window);
        os_window->shader_anim_event_registry = 0;
        if (os_window->shader_anim.has_active_shaders) os_window->needs_layers = true;
        if (custom_shader_needs_render(&before, &os_window->shader_anim, events, now)) needs_render = true;
        // Wake up for the next animation frame and for the moment a duration
        // bounded animation expires. Static groups (animation_step 0) have
        // min_step == MONOTONIC_T_MAX and so schedule no periodic wakeup.
        if (min_step < MONOTONIC_T_MAX) set_maximum_wait(min_step);
        if (os_window->shader_anim.next_end_at < MONOTONIC_T_MAX) set_maximum_wait(os_window->shader_anim.next_end_at - now);
    }
    return needs_render || was_previously_rendered_with_layers != os_window->needs_layers;
}

static void
thumbnail_callback(OSWindow *os_window) {
#define tc global_state.thumbnail_callback
    Region region = {.right = os_window->viewport_width, .bottom = os_window->viewport_height};
    if (tc.window) {
        Window *w = window_for_window_id(tc.window);
        if (!w) return;
        region.left = w->render_data.geometry.left;
        region.top = w->render_data.geometry.top;
        region.right = w->render_data.geometry.right;
        region.bottom = w->render_data.geometry.bottom;
    } else {
        if (!tc.include_tab_bar) {
            Region central = {0}, tab_bar = {0};
            os_window_regions(os_window, &central, &tab_bar);
            if (tab_bar.bottom > tab_bar.top) region = central;
        }
    }
    unsigned vw = region.right - region.left, vh = region.bottom - region.top;
    unsigned thumb_w, thumb_h;
    if (tc.no_scaling) {
        thumb_w = vw;
        thumb_h = vh;
    } else {
        thumb_w = (unsigned)(vw * tc.scale);
        thumb_h = (unsigned)(vh * tc.scale);
        if (thumb_w > tc.max_width) {
            thumb_w = tc.max_width;
            double scale = 300. / vw;
            thumb_h = (unsigned)(vh * scale + 0.5f);
        }
    }
    RAII_PyObject(pixels, PyBytes_FromStringAndSize(NULL, (Py_ssize_t)4 * thumb_w * thumb_h));
    if (pixels && global_state.boss) {
        take_screenshot_of_rectangular_region(os_window, region, (unsigned char *)PyBytes_AS_STRING(pixels), &thumb_w, &thumb_h, tc.no_scaling);
        _PyBytes_Resize(&pixels, (Py_ssize_t)4 * thumb_w * thumb_h);
        PyObject *r = PyObject_CallMethod(global_state.boss, tc.callback, "KKOII", os_window->id, tc.window, pixels, thumb_w, thumb_h);
        if (!r) PyErr_Print();
        else Py_DECREF(r);
    }
#undef tc
}

static void
render_prepared_os_window(
    OSWindow *os_window,
    unsigned int active_window_id,
    color_type active_window_bg,
    unsigned int num_visible_windows,
    bool all_windows_have_same_bg,
    monotonic_t now) {
    Tab *tab = os_window->tabs + os_window->active_tab;
    setup_os_window_for_rendering(os_window, tab, NULL, true, now);
    BorderRects *br = &tab->border_rects;
    draw_borders(br->vao_idx, br->num_border_rects, br->rect_buf, br->is_dirty, active_window_bg, num_visible_windows, all_windows_have_same_bg, os_window);
    br->is_dirty = false;
    if (TD.screen && os_window->num_tabs && !os_window->has_too_few_tabs) draw_cells(&TD, os_window, true, true, false, NULL, NULL, now);
    unsigned int num_of_visible_windows = 0;
    Window *active_window = NULL;
    for (unsigned int i = 0; i < tab->num_windows; i++) {
        if (tab->windows[i].visible) num_of_visible_windows++;
    }
    for (unsigned int i = 0; i < tab->num_windows; i++) {
        Window *w = tab->windows + i;
        if (w->visible && WD.screen) {
            bool is_active_window = i == tab->active_window;
            if (is_active_window) active_window = w;
            draw_cells(&WD, os_window, is_active_window, false, num_of_visible_windows == 1, w, NULL, now);
            if (WD.screen->start_visual_bell_at | WD.screen->start_drag_overlay_at) set_maximum_wait(ANIMATION_SAMPLE_WAIT);
            if (OPT(progress_bar) != PROGRESS_BAR_HIDDEN && WD.screen->progress_state == PROGRESS_STATE_INDETERMINATE) set_maximum_wait(ANIMATION_SAMPLE_WAIT);
            WindowRenderData *trd = &w->window_title_render_data;
            if (trd->screen && trd->geometry.right > trd->geometry.left && trd->geometry.bottom > trd->geometry.top)
                draw_cells(trd, os_window, i == tab->active_window, true, false, NULL, w, now);
        }
    }
    draw_rounded_borders(br, active_window_bg, num_visible_windows, all_windows_have_same_bg, os_window);
    setup_os_window_for_rendering(os_window, tab, active_window, false, now);
    if (global_state.thumbnail_callback.os_window == os_window->id) {
        thumbnail_callback(os_window);
        global_state.thumbnail_callback.os_window = 0;
    }
    swap_window_buffers(os_window);
    os_window->last_active_tab = os_window->active_tab;
    os_window->last_num_tabs = os_window->num_tabs;
    os_window->last_active_window_id = active_window_id;
    os_window->focused_at_last_render = os_window->is_focused;
    if (os_window->redraw_count) os_window->redraw_count--;
    if (USE_RENDER_FRAMES) request_frame_render(os_window);
#undef WD
#undef TD
}

static bool
no_render_frame_received_recently(OSWindow *w, monotonic_t now, monotonic_t max_wait) {
    bool ans = now - w->last_render_frame_received_at > max_wait;
    if (ans && global_state.debug_rendering) {
        if (global_state.is_wayland) {
            log_error("No render frame received in %.2f seconds", monotonic_t_to_s_double(max_wait));
        } else {
            log_error("No render frame received in %.2f seconds, re-requesting", monotonic_t_to_s_double(max_wait));
        }
    }
    return ans;
}

bool
render_os_window(OSWindow *w, monotonic_t now, bool scan_for_animated_images) {
    if (!w->num_tabs) return false;
    if (!should_os_window_be_rendered(w) && global_state.thumbnail_callback.os_window != w->id) {
        update_os_window_title(w);
        if (w->is_focused) change_menubar_title(w->window_title);
        return false;
    }
    if (!w->keep_rendering_till_swap && USE_RENDER_FRAMES && w->render_state != RENDER_FRAME_READY) {
        if (w->render_state == RENDER_FRAME_NOT_REQUESTED || no_render_frame_received_recently(w, now, ms_to_monotonic_t(250ll))) request_frame_render(w);
        if (w->id != global_state.thumbnail_callback.os_window) {
            // dont respect render frames soon after a resize on Wayland as they cause flicker because
            // we want to fill the newly resized buffer ASAP, not at compositors convenience
            if (!global_state.is_wayland || (monotonic() - w->viewport_resized_at) > s_double_to_monotonic_t(1)) { return false; }
        }
    }
    w->render_calls++;
    make_os_window_context_current(w);
    bool needs_render = w->redraw_count > 0 || w->live_resize.in_progress || global_state.thumbnail_callback.os_window == w->id;
    if (w->viewport_size_dirty) {
        set_gpu_viewport(w->viewport_width, w->viewport_height);
        w->viewport_size_dirty = false;
        needs_render = true;
    }
    unsigned int active_window_id = 0, num_visible_windows = 0;
    bool all_windows_have_same_bg;
    color_type active_window_bg = 0;
    if (!w->fonts_data) {
        log_error("No fonts data found for window id: %llu", w->id);
        return false;
    }
    if (prepare_to_render_os_window(w, now, &active_window_id, &active_window_bg, &num_visible_windows, &all_windows_have_same_bg, scan_for_animated_images))
        needs_render = true;
    if (w->last_active_window_id != active_window_id || w->last_active_tab != w->active_tab || w->focused_at_last_render != w->is_focused) needs_render = true;
    if (w->render_calls < 3 && background_image_for_os_window(w) != NULL) needs_render = true;
    if (needs_render) render_prepared_os_window(w, active_window_id, active_window_bg, num_visible_windows, all_windows_have_same_bg, now);
    if (w->is_focused) change_menubar_title(w->window_title);
    return needs_render;
}

static void
render(monotonic_t now, bool input_read) {
    EVDBG("input_read: %d, check_for_active_animated_images: %d\n", input_read, global_state.check_for_active_animated_images);
    static monotonic_t last_render_at = MONOTONIC_T_MIN;
    monotonic_t time_since_last_render = last_render_at == MONOTONIC_T_MIN ? OPT(repaint_delay) : now - last_render_at;
    if (!input_read && time_since_last_render < OPT(repaint_delay) && !global_state.thumbnail_callback.os_window) {
        set_maximum_wait(OPT(repaint_delay) - time_since_last_render);
        return;
    }

    const bool scan_for_animated_images = global_state.check_for_active_animated_images;
    global_state.check_for_active_animated_images = false;
    call_boss(cache_process_data, "O", Py_True);
    bool waiting_for_frame = false;

    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        OSWindow *w = global_state.os_windows + i;
#ifdef __APPLE__
        // rendering is done in cocoa_os_window_resized()
        if (w->live_resize.in_progress) continue;
#endif
        // Held bytes are not on this window yet. Painting it draws the old frame, and the
        // turn that parses them paints again because it ignores repaint_delay.
        if (w->input_held && w->id != global_state.thumbnail_callback.os_window) {
            if (scan_for_animated_images) global_state.check_for_active_animated_images = true;
            continue;
        }
        // A window waiting for a render frame cannot paint now, so it must not delay the
        // paint when the frame arrives, otherwise the next output paints it mid-burst
        if (!w->keep_rendering_till_swap && USE_RENDER_FRAMES && w->render_state != RENDER_FRAME_READY && should_os_window_be_rendered(w))
            waiting_for_frame = true;
        if (!render_os_window(w, now, scan_for_animated_images)) {
            // since we didn't scan the window for animations, force a rescan on next wakeup/render frame
            if (scan_for_animated_images) global_state.check_for_active_animated_images = true;
        }
        if (w->keep_rendering_till_swap) {
            debug_rendering("Re-rendering window %llu on the %u attempt since swap did not happen\n", w->id, w->keep_rendering_till_swap);
            set_maximum_wait(OPT(repaint_delay));
            w->needs_render = true;
            w->keep_rendering_till_swap--;
        }
    }
    if (!waiting_for_frame) last_render_at = now;
    call_boss(cache_process_data, "O", Py_False);
#undef TD
}


typedef struct {
    int fd;
    uint8_t *buf;
    size_t sz;
} ThreadWriteData;

static ThreadWriteData *
alloc_twd(size_t sz) {
    ThreadWriteData *data = calloc(1, sizeof(ThreadWriteData));
    if (data != NULL) {
        data->sz = sz;
        data->buf = malloc(sz);
        if (data->buf == NULL) {
            free(data);
            data = NULL;
        }
    }
    return data;
}

static void
free_twd(ThreadWriteData *x) {
    if (x != NULL) free(x->buf);
    free(x);
}

static PyObject *
sig_queue(PyObject *self UNUSED, PyObject *args) {
    int pid, signal, value;
    if (!PyArg_ParseTuple(args, "iii", &pid, &signal, &value)) return NULL;
#ifdef NO_SIGQUEUE
    if (kill(pid, signal) != 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
#else
    union sigval v;
    v.sival_int = value;
    if (sigqueue(pid, signal, v) != 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
#endif
    Py_RETURN_NONE;
}

static PyObject *
monitor_pid(PyObject *self UNUSED, PyObject *args) {
    int pid;
    bool ok = true;
    if (!PyArg_ParseTuple(args, "i", &pid)) return NULL;
    children_mutex(lock);
    if (monitored_pids_count >= arraysz(monitored_pids)) {
        PyErr_SetString(PyExc_RuntimeError, "Too many monitored pids");
        ok = false;
    } else {
#ifdef _WIN32
        watch_monitored_process(monitored_pids_count, pid);
#endif
        monitored_pids[monitored_pids_count++] = pid;
    }
    children_mutex(unlock);
    if (!ok) return NULL;
    Py_RETURN_NONE;
}

static void
report_reaped_pids(void) {
    static ReapedPID pids[64];
    size_t i = 0;
    children_mutex(lock);
    if (reaped_pids_count) {
        for (; i < reaped_pids_count && i < arraysz(pids); i++) { pids[i] = reaped_pids[i]; }
        reaped_pids_count = 0;
    }
    children_mutex(unlock);
#ifdef _WIN32
    for (size_t n = 0; n < i; n++) { call_boss(on_monitored_pid_death, "lL", (long)pids[n].pid, pids[n].status); }
#else
    for (size_t n = 0; n < i; n++) { call_boss(on_monitored_pid_death, "li", (long)pids[n].pid, pids[n].status); }
#endif
}

static void *
thread_write(void *x) {
    ThreadWriteData *data = (ThreadWriteData *)x;
    set_thread_name("KittyWriteStdin");
    int flags = fcntl(data->fd, F_GETFL, 0);
    if (flags == -1) {
        free_twd(data);
        return 0;
    }
    flags &= ~O_NONBLOCK;
    fcntl(data->fd, F_SETFL, flags);
    size_t pos = 0;
    while (pos < data->sz) {
        errno = 0;
        ssize_t nbytes = write(data->fd, data->buf + pos, data->sz - pos);
        if (nbytes < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            break;
        }
        if (nbytes == 0) break;
        pos += nbytes;
    }
    if (pos < data->sz) { log_error("Failed to write all data to STDIN of child process with error: %s", strerror(errno)); }
    safe_close(data->fd, __FILE__, __LINE__);
    free_twd(data);
    return 0;
}

PyObject *
cm_thread_write(PyObject UNUSED *self, PyObject *args) {
    static pthread_t thread;
    int fd;
    Py_ssize_t sz;
    const char *buf;
    if (!PyArg_ParseTuple(args, "is#", &fd, &buf, &sz)) return NULL;
    ThreadWriteData *data = alloc_twd(sz);
    if (data == NULL) return PyErr_NoMemory();
    data->fd = fd;
    memcpy(data->buf, buf, data->sz);
    int ret = pthread_create(&thread, NULL, thread_write, data);
    if (ret != 0) {
        safe_close(fd, __FILE__, __LINE__);
        free_twd(data);
        return PyErr_Format(PyExc_OSError, "Failed to start write thread with error: %s", strerror(ret));
    }
    pthread_detach(thread);
    Py_RETURN_NONE;
}

static void
python_timer_callback(id_type timer_id, void *data) {
    PyObject *callback = (PyObject *)data;
    unsigned long long id = timer_id;
    PyObject *ret = PyObject_CallFunction(callback, "K", id);
    if (ret == NULL) PyErr_Print();
    else Py_DECREF(ret);
    // Timers are dispatched outside the main loop tick, so ensure any state
    // changed by the callback is processed and rendered
    request_tick_callback();
}

static void
python_timer_cleanup(id_type timer_id UNUSED, void *data) {
    if (data) Py_DECREF((PyObject *)data);
}

static PyObject *
add_python_timer(PyObject *self UNUSED, PyObject *args) {
    PyObject *callback;
    double interval;
    int repeats = 1;
    if (!PyArg_ParseTuple(args, "Od|p", &callback, &interval, &repeats)) return NULL;
    // The timer owns a reference to callback, released by python_timer_cleanup
    Py_INCREF(callback);
    unsigned long long timer_id =
        add_main_loop_timer(s_double_to_monotonic_t(interval), repeats ? true : false, python_timer_callback, callback, python_timer_cleanup);
    // On failure the cleanup function is never called, so release the reference here
    if (!timer_id) Py_DECREF(callback);
    return Py_BuildValue("K", timer_id);
}

static PyObject *
remove_python_timer(PyObject *self UNUSED, PyObject *args) {
    unsigned long long timer_id;
    if (!PyArg_ParseTuple(args, "K", &timer_id)) return NULL;
    remove_main_loop_timer(timer_id);
    Py_RETURN_NONE;
}


static void
process_pending_resizes(monotonic_t now) {
    global_state.has_pending_resizes = false;
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        OSWindow *w = global_state.os_windows + i;
        if (w->live_resize.in_progress) {
            bool update_viewport = false;
            if (w->live_resize.from_os_notification) {
                if (w->live_resize.os_says_resize_complete) update_viewport = true;
                else {
                    // prevent a "hang" if the OS never sends a resize complete event
                    // also reflow the screen when the user pauses resizing so the user can see what the resized
                    // screen will look like.
                    if ((now - w->live_resize.last_resize_event_at) > OPT(resize_debounce_time).on_pause) update_viewport = true;
                    else {
                        global_state.has_pending_resizes = true;
                        set_maximum_wait(s_double_to_monotonic_t(0.05));
                    }
                }
            } else {
                monotonic_t debounce_time = OPT(resize_debounce_time).on_end;
                // if more than one resize event has occurred, wait at least 0.2 secs
                // before repainting, to avoid rapid transitions between the cells banner
                // and the normal screen
                if (now - w->live_resize.last_resize_event_at >= debounce_time) update_viewport = true;
                else {
                    global_state.has_pending_resizes = true;
                    set_maximum_wait(debounce_time - now + w->live_resize.last_resize_event_at);
                }
            }
            if (update_viewport) {
                update_os_window_viewport(w, true);
                change_live_resize_state(w, false);
                zero_at_ptr(&w->live_resize);
                // because the window size should be hidden even if update_os_window_viewport does nothing
                // On Wayland some compositors require two redraws after a
                // resize to actually render correctly (Run kitty -1 --wait-for-os-window-close in sway to reproduce)
                w->redraw_count = global_state.is_wayland ? 2 : 1;
            }
        }
    }
}

static void
close_os_window(ChildMonitor *self, OSWindow *os_window) {
    int w = os_window->window_width, h = os_window->window_height;
    if (os_window->before_fullscreen.is_set && is_os_window_fullscreen(os_window)) {
        w = os_window->before_fullscreen.w;
        h = os_window->before_fullscreen.h;
    }
    int x = 0, y = 0;
    if (os_window->handle && !global_state.is_wayland) glfwGetWindowPos(os_window->handle, &x, &y);
    bool is_layer_shell = os_window->is_layer_shell;
    bool was_maximized = false;
    if (os_window->handle && !is_layer_shell) {
        if (os_window->before_fullscreen.is_set && is_os_window_fullscreen(os_window)) {
            was_maximized = os_window->before_fullscreen.was_maximized;
        } else {
            was_maximized = glfwGetWindowAttrib(os_window->handle, GLFW_MAXIMIZED) != 0;
        }
    }
    destroy_os_window(os_window);
    call_boss(on_os_window_closed, "KiiiiOO", os_window->id, x, y, w, h, was_maximized ? Py_True : Py_False, is_layer_shell ? Py_True : Py_False);
    for (size_t t = 0; t < os_window->num_tabs; t++) {
        Tab *tab = os_window->tabs + t;
        for (size_t w = 0; w < tab->num_windows; w++) mark_child_for_close(self, tab->windows[w].id);
    }
    remove_os_window(os_window->id);
}

static bool
process_pending_closes(ChildMonitor *self) {
    if (global_state.quit_request == CONFIRMABLE_CLOSE_REQUESTED) { call_boss(quit, ""); }
    if (global_state.quit_request == IMPERATIVE_CLOSE_REQUESTED) {
        for (size_t w = 0; w < global_state.num_os_windows; w++) global_state.os_windows[w].close_request = IMPERATIVE_CLOSE_REQUESTED;
    }
    bool has_open_windows = false;
    for (size_t w = global_state.num_os_windows; w > 0; w--) {
        OSWindow *os_window = global_state.os_windows + w - 1;
        switch (os_window->close_request) {
            case NO_CLOSE_REQUESTED: has_open_windows = true; break;
            case CONFIRMABLE_CLOSE_REQUESTED:
                os_window->close_request = CLOSE_BEING_CONFIRMED;
                call_boss(confirm_os_window_close, "K", os_window->id);
                if (os_window->close_request == IMPERATIVE_CLOSE_REQUESTED) {
                    close_os_window(self, os_window);
                } else has_open_windows = true;
                break;
            case CLOSE_BEING_CONFIRMED: has_open_windows = true; break;
            case IMPERATIVE_CLOSE_REQUESTED: close_os_window(self, os_window); break;
        }
    }
    global_state.has_pending_closes = false;
#ifdef __APPLE__
    if (!OPT(macos_quit_when_last_window_closed)) {
        if (!has_open_windows && global_state.quit_request != IMPERATIVE_CLOSE_REQUESTED) has_open_windows = true;
    }
#endif
    return !has_open_windows;
}

#ifdef __APPLE__
// If we create new OS windows during wait_events(), using global menu actions
// via the mouse causes a crash because of the way autorelease pools work in
// glfw/cocoa. So we use a flag instead.
static bool cocoa_pending_actions[NUM_COCOA_PENDING_ACTIONS] = {0};
static bool has_cocoa_pending_actions = false;
typedef struct cocoa_list {
    char **items;
    size_t count, capacity;
} cocoa_list;
typedef struct {
    char *wd;
    cocoa_list open_urls, untracked_notifications;
} CocoaPendingActionsData;
static CocoaPendingActionsData cocoa_pending_actions_data = {0};

static void
cocoa_append_to_pending_list(cocoa_list *array, const char *item) {
    ensure_space_for(array, items, char *, array->count + 1, capacity, 8, false);
    array->items[array->count++] = strdup(item);
}

static void
cocoa_free_pending_list(cocoa_list *array) {
    for (size_t i = 0; i < array->count; i++) free(array->items[i]);
    free(array->items);
    zero_at_ptr(array);
}

static void
cocoa_free_actions_data(void) {
    if (cocoa_pending_actions_data.wd) {
        free(cocoa_pending_actions_data.wd);
        cocoa_pending_actions_data.wd = NULL;
    }
    cocoa_free_pending_list(&cocoa_pending_actions_data.open_urls);
    cocoa_free_pending_list(&cocoa_pending_actions_data.untracked_notifications);
}

void
set_cocoa_pending_action(CocoaPendingAction action, const char *data) {
    if (data) {
        switch (action) {
            case LAUNCH_URLS: cocoa_append_to_pending_list(&cocoa_pending_actions_data.open_urls, data); break;
            case COCOA_NOTIFICATION_UNTRACKED: cocoa_append_to_pending_list(&cocoa_pending_actions_data.untracked_notifications, data); break;
            default:
                if (cocoa_pending_actions_data.wd) free(cocoa_pending_actions_data.wd);
                cocoa_pending_actions_data.wd = strdup(data);
                break;
        }
    }
    cocoa_pending_actions[action] = true;
    has_cocoa_pending_actions = true;
    // The main loop may be blocking on the event queue, if e.g. unfocused.
    // Unjam it so the pending action is processed right now.
    wakeup_main_loop();
}

static void
process_cocoa_pending_actions(void) {
    if (cocoa_pending_actions[PREFERENCES_WINDOW]) { call_boss(edit_config_file, NULL); }
    if (cocoa_pending_actions[NEW_OS_WINDOW]) { call_boss(new_os_window, NULL); }
    if (cocoa_pending_actions[CLOSE_OS_WINDOW]) { call_boss(close_os_window, NULL); }
    if (cocoa_pending_actions[CLOSE_TAB]) { call_boss(close_tab, NULL); }
    if (cocoa_pending_actions[NEW_TAB]) { call_boss(new_tab, NULL); }
    if (cocoa_pending_actions[NEXT_TAB]) { call_boss(next_tab, NULL); }
    if (cocoa_pending_actions[PREVIOUS_TAB]) { call_boss(previous_tab, NULL); }
    if (cocoa_pending_actions[DETACH_TAB]) { call_boss(detach_tab, NULL); }
    if (cocoa_pending_actions[NEW_WINDOW]) { call_boss(new_window, NULL); }
    if (cocoa_pending_actions[CLOSE_WINDOW]) { call_boss(close_window, NULL); }
    if (cocoa_pending_actions[RESET_TERMINAL]) { call_boss(clear_terminal, "sO", "reset", Py_True); }
    if (cocoa_pending_actions[CLEAR_TERMINAL_AND_SCROLLBACK]) { call_boss(clear_terminal, "sO", "to_cursor", Py_True); }
    if (cocoa_pending_actions[CLEAR_SCROLLBACK]) { call_boss(clear_terminal, "sO", "scrollback", Py_True); }
    if (cocoa_pending_actions[CLEAR_SCREEN]) { call_boss(clear_terminal, "sO", "to_cursor_scroll", Py_True); }
    if (cocoa_pending_actions[CLEAR_LAST_COMMAND]) { call_boss(clear_terminal, "sO", "last_command", Py_True); }
    if (cocoa_pending_actions[RELOAD_CONFIG]) { call_boss(load_config_file, NULL); }
    if (cocoa_pending_actions[TOGGLE_MACOS_SECURE_KEYBOARD_ENTRY]) { call_boss(toggle_macos_secure_keyboard_entry, NULL); }
    if (cocoa_pending_actions[MACOS_CYCLE_THROUGH_OS_WINDOWS]) { call_boss(macos_cycle_through_os_windows, NULL); }
    if (cocoa_pending_actions[MACOS_CYCLE_THROUGH_OS_WINDOWS_BACKWARDS]) { call_boss(macos_cycle_through_os_windows_backwards, NULL); }
    if (cocoa_pending_actions[SEARCH_SCROLLBACK]) { call_boss(search_scrollback_in_active, NULL); }
    if (cocoa_pending_actions[TOGGLE_FULLSCREEN]) { call_boss(toggle_fullscreen, NULL); }
    if (cocoa_pending_actions[OPEN_KITTY_WEBSITE]) { call_boss(open_kitty_website, NULL); }
    if (cocoa_pending_actions[HIDE]) { call_boss(hide_macos_app, NULL); }
    if (cocoa_pending_actions[HIDE_OTHERS]) { call_boss(hide_macos_other_apps, NULL); }
    if (cocoa_pending_actions[MINIMIZE]) { call_boss(minimize_macos_window, NULL); }
    if (cocoa_pending_actions[QUIT]) { call_boss(quit, NULL); }
    if (cocoa_pending_actions[PASTE_FROM_CLIPBOARD]) { call_boss(paste_from_clipboard, NULL); }
    if (cocoa_pending_actions[COPY_OR_NOOP]) { call_boss(copy_or_noop, NULL); }
    if (cocoa_pending_actions_data.wd) {
        if (cocoa_pending_actions[NEW_OS_WINDOW_WITH_WD]) { call_boss(new_os_window_with_wd, "sO", cocoa_pending_actions_data.wd, Py_True); }
        if (cocoa_pending_actions[NEW_TAB_WITH_WD]) { call_boss(new_tab_with_wd, "sO", cocoa_pending_actions_data.wd, Py_True); }
        if (cocoa_pending_actions[USER_MENU_ACTION]) { call_boss(user_menu_action, "s", cocoa_pending_actions_data.wd); }
        free(cocoa_pending_actions_data.wd);
        cocoa_pending_actions_data.wd = NULL;
    }
    for (unsigned cpa = 0; cpa < cocoa_pending_actions_data.open_urls.count; cpa++) {
        if (cocoa_pending_actions_data.open_urls.items[cpa]) {
            call_boss(launch_urls, "s", cocoa_pending_actions_data.open_urls.items[cpa]);
            free(cocoa_pending_actions_data.open_urls.items[cpa]);
            cocoa_pending_actions_data.open_urls.items[cpa] = NULL;
        }
    }
    cocoa_pending_actions_data.open_urls.count = 0;

    for (unsigned cpa = 0; cpa < cocoa_pending_actions_data.untracked_notifications.count; cpa++) {
        if (cocoa_pending_actions_data.untracked_notifications.items[cpa]) {
            cocoa_report_live_notifications(cocoa_pending_actions_data.untracked_notifications.items[cpa]);
            free(cocoa_pending_actions_data.untracked_notifications.items[cpa]);
            cocoa_pending_actions_data.untracked_notifications.items[cpa] = NULL;
        }
    }
    cocoa_pending_actions_data.untracked_notifications.count = 0;


    memset(cocoa_pending_actions, 0, sizeof(cocoa_pending_actions));
    has_cocoa_pending_actions = false;
}
#endif

static void process_global_state(void *data);

static void
do_state_check(id_type timer_id UNUSED, void *data) {
    EVDBG("State check timer fired");
    process_global_state(data);
}

static id_type state_check_timer = 0;

static void
process_global_state(void *data) {
    EVDBG("Processing global state");
    ChildMonitor *self = data;
    maximum_wait = -1;
    bool state_check_timer_enabled = false;
    bool input_read = false;

    monotonic_t now = monotonic();
    if (global_state.has_pending_resizes) {
        process_pending_resizes(now);
        input_read = true;
    }
    if (parse_input(self)) input_read = true;
    // After parsing, so every pointer shape sequence read this tick collapses
    // into a single change, and before rendering, so it lands on this frame.
    apply_pending_mouse_pointer_shape();
    render(now, input_read);
#ifdef __APPLE__
    if (has_cocoa_pending_actions) {
        process_cocoa_pending_actions();
        maximum_wait = 0; // ensure loop ticks again so that the actions side effects are performed immediately
    }
#endif
    report_reaped_pids();
    bool should_quit = false;
    if (global_state.has_pending_closes) should_quit = process_pending_closes(self);
    if (should_quit) {
        stop_main_loop();
    } else {
        if (maximum_wait >= 0) {
            if (maximum_wait == 0) request_tick_callback();
            else state_check_timer_enabled = true;
        }
    }
    update_main_loop_timer(state_check_timer, MAX(0, maximum_wait), state_check_timer_enabled);
}

static PyObject *
main_loop(ChildMonitor *self, PyObject *a UNUSED) {
#define main_loop_doc "The main thread loop"
    state_check_timer = add_main_loop_timer(1000, true, do_state_check, self, NULL);
    run_main_loop(process_global_state, self);
#ifdef __APPLE__
    cocoa_free_actions_data();
#endif
    if (PyErr_Occurred()) return NULL;
    Py_RETURN_NONE;
}

// }}}

// I/O thread functions {{{

static void
add_children(ChildMonitor *self) {
    for (; add_queue_count > 0 && self->count < MAX_CHILDREN;) {
        add_queue_count--;
        children[self->count] = add_queue[add_queue_count];
        child_input_wake[self->count] = (ChildInputWake){0};
        add_queue[add_queue_count] = EMPTY_CHILD;
        children_fds[EXTRA_FDS + self->count].fd = children[self->count].fd;
        children_fds[EXTRA_FDS + self->count].events = POLLIN;
        self->count++;
    }
}


static void
hangup(pid_t pid) {
    errno = 0;
    pid_t pgid = getpgid(pid);
    if (errno == ESRCH) return;
    if (errno != 0) {
        perror("Failed to get process group id for child");
        return;
    }
    if (killpg(pgid, SIGHUP) != 0) {
        if (errno != ESRCH) perror("Failed to kill child");
    }
}


static void
cleanup_child(ssize_t i) {
#ifdef _WIN32
    // Release the pty entry before its read fd is closed and the number reused,
    // otherwise a later child that reuses the fd gets its input misrouted.
    extern void windows_pty_close_for(int read_fd);
    windows_pty_close_for(children[i].fd);
#endif
    safe_close(children[i].fd, __FILE__, __LINE__);
    hangup(children[i].pid);
}


static size_t
remove_children(ChildMonitor *self) {
    // Returns the number of removed children whose close the main thread did not request
    size_t unrequested = 0;
    if (self->count > 0) {
        size_t count = 0;
        for (ssize_t i = self->count - 1; i >= 0; i--) {
            if (children[i].needs_removal) {
                count++;
                if (!children[i].close_requested) unrequested++;
                cleanup_child(i);
                remove_queue[remove_queue_count] = children[i];
                remove_queue_count++;
                children[i] = EMPTY_CHILD;
                children_fds[EXTRA_FDS + i].fd = -1;
                size_t num_to_right = self->count - 1 - i;
                if (num_to_right > 0) {
                    memmove(children + i, children + i + 1, num_to_right * sizeof(Child));
                    memmove(children_fds + EXTRA_FDS + i, children_fds + EXTRA_FDS + i + 1, num_to_right * sizeof(struct pollfd));
                    memmove(child_input_wake + i, child_input_wake + i + 1, num_to_right * sizeof(ChildInputWake));
                }
            }
        }
        self->count -= count;
    }
    return unrequested;
}


#ifdef __APPLE__
// The macOS pty driver hands out data in chunks of at most 1024 bytes, so with
// a single read per poll() a child producing bulk output costs us a poll() and
// a wakeup of the I/O thread per kilobyte. Instead, when a read returns a full
// chunk, which means the child might have more data for us, keep reading until it runs
// out or PTY_GATHER_MAX bytes have been read. Each read is handed to the parser
// as soon as it completes, so the parser thread runs in parallel with the
// gathering and interactive latency is unchanged. The cap keeps a single busy
// child from monopolising the I/O thread, and must be small enough that the
// main loop is still woken often enough to keep the parser fed.
#define PTY_READ_CHUNK 1024u
#define PTY_GATHER_MAX (64u * 1024u)
#define pty_has_more_data(total, len) ((total) < PTY_GATHER_MAX && (size_t)(len) >= PTY_READ_CHUNK)
#else
// Other platforms return more data in a single read() so this is unlikely to help and may harm instead.
#define pty_has_more_data(total, len) (false)
#endif

static bool
read_bytes(int fd, Screen *screen) {
    size_t total = 0;
    bool child_alive = true, read_more = true;

    while (read_more) {
        size_t available_buffer_space;
        uint8_t *buf = vt_parser_create_write_buffer(screen->vt_parser, &available_buffer_space);
        if (!available_buffer_space) break;
        ssize_t len;
        while ((len = read(fd, buf, available_buffer_space)) < 0) {
            if (errno == EINTR) continue;
            // poll() told us data was ready, so wait for it, but only before anything has been read
            if (errno == EAGAIN && !total) continue;
            if (errno != EAGAIN && errno != EIO) perror("Call to read() from child fd failed");
            if (errno != EAGAIN) child_alive = false;
            break;
        }
        if (len > 0) {
            total += len;
            // a short read means the child has no more data queued for us
            read_more = pty_has_more_data(total, len);
        } else {
            if (len == 0) child_alive = false; // EOF
            len = 0;                           // the write buffer must be committed even when nothing was read
            read_more = false;
        }
        vt_parser_commit_write(screen->vt_parser, len);
    }
    return child_alive;
}


typedef struct {
    bool kill_signal, child_died, reload_config;
} SignalSet;

static bool
handle_signal(const siginfo_t *siginfo, void *data) {
    SignalSet *ss = data;
    switch (siginfo->si_signo) {
        case SIGINT:
        case SIGTERM:
        case SIGHUP: ss->kill_signal = true; break;
        case SIGCHLD: ss->child_died = true; break;
        case SIGUSR1: ss->reload_config = true; break;
        case SIGUSR2: log_error("Received SIGUSR2: %d\n", siginfo->si_value.sival_int); break;
        default: break;
    }
    return true;
}

static void
mark_child_for_removal(ChildMonitor *self, pid_t pid, int exit_status) {
    children_mutex(lock);
    for (size_t i = 0; i < self->count; i++) {
        if (children[i].pid == pid) {
            children[i].needs_removal = true;
            children[i].exit_status = exit_status;
            children[i].child_died = true;
            break;
        }
    }
    children_mutex(unlock);
}

static void
mark_monitored_pids(pid_t pid, int status) {
    children_mutex(lock);
    for (ssize_t i = monitored_pids_count - 1; i >= 0; i--) {
        if (pid == monitored_pids[i]) {
            if (reaped_pids_count < arraysz(reaped_pids)) {
                reaped_pids[reaped_pids_count].status = status;
                reaped_pids[reaped_pids_count++].pid = pid;
            }
#ifdef _WIN32
            forget_monitored_pid((size_t)i);
#else
            remove_i_from_array(monitored_pids, (size_t)i, monitored_pids_count);
#endif
        }
    }
    children_mutex(unlock);
}

static void
reap_children(ChildMonitor *self, bool enable_close_on_child_death) {
    int status;
    pid_t pid;
    (void)self;
    while (true) {
        pid = waitpid(-1, &status, WNOHANG);
        if (pid == -1) {
            if (errno != EINTR) break;
        } else if (pid > 0) {
            if (enable_close_on_child_death) mark_child_for_removal(self, pid, status);
            mark_monitored_pids(pid, status);
        } else break;
    }
}

#ifdef _WIN32
/* Windows has no SIGCHLD and no waitpid(-1), so nothing triggers reap_children
 * above. The io_loop calls this each pass instead. It checks every live child's
 * process handle and marks the exited ones for removal, reaching the same end
 * state as the pty EOF path on Unix. One non-blocking wait per child, and child.c
 * wakes the loop the moment a child exits.
 *
 * A ConPTY never reports EOF, so this is the only signal that a shell has exited.
 * That means the window always closes on shell exit, regardless of
 * close_on_child_death (Windows cannot tell whether a backgrounded process still
 * holds the console, which is the case that option exists to preserve). */
static void
windows_reap_children(ChildMonitor *self) {
    extern bool windows_pty_child_exited(int read_fd, long long *status);
    children_mutex(lock);
    for (size_t i = 0; i < self->count; i++) {
        long long status = 0;
        if (children[i].pid <= 0 || children[i].needs_removal) continue;
        if (!windows_pty_child_exited(children[i].fd, &status)) continue;
        children[i].needs_removal = true;
        children[i].exit_status = status;
        children[i].child_died = true;
        // mirror mark_monitored_pids inline (we already hold children_lock)
        for (ssize_t j = (ssize_t)monitored_pids_count - 1; j >= 0; j--) {
            if (children[i].pid == monitored_pids[j]) {
                if (reaped_pids_count < arraysz(reaped_pids)) {
                    reaped_pids[reaped_pids_count].status = status;
                    reaped_pids[reaped_pids_count++].pid = children[i].pid;
                }
                forget_monitored_pid((size_t)j);
            }
        }
    }
    // The other monitored processes, kitty's background ones, have no pty to
    // watch and waitpid cannot wait on any child here, so each is checked by
    // the handle monitor_pid opened, whose wait wakes this loop when it exits
    bool reaped_any = false;
    for (ssize_t j = (ssize_t)monitored_pids_count - 1; j >= 0; j--) {
        HANDLE h = monitored_processes[j].process;
        DWORD code = 0;
        bool exited = false;
        if (h) {
            if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) { GetExitCodeProcess(h, &code); exited = true; }
        } else {
            // It had exited and gone before monitor_pid could open it
            HANDLE again = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)monitored_pids[j]);
            exited = !again && GetLastError() == ERROR_INVALID_PARAMETER;
            if (again) CloseHandle(again);
        }
        if (!exited) continue;
        if (reaped_pids_count < arraysz(reaped_pids)) {
            // Shifted as waitpid reports it, which os.waitstatus_to_exitcode undoes on Windows
            reaped_pids[reaped_pids_count].status = ((long long)code) << 8;
            reaped_pids[reaped_pids_count++].pid = monitored_pids[j];
        }
        forget_monitored_pid((size_t)j);
        reaped_any = true;
    }
    children_mutex(unlock);
    // The main loop reports reaped processes to Python
    if (reaped_any) wakeup_main_loop();
}
#endif

#ifdef KITTY_PRINT_BYTES_SENT_TO_CHILD
static void
print_text(const unsigned char *text, ssize_t sz) {
    for (ssize_t i = 0; i < sz; i++) {
        unsigned char ch = text[i];
        if (32 <= ch && ch < 127) {
            if (ch == '\\') fprintf(stderr, "%c", ch);
            fprintf(stderr, "%c", ch);
        } else fprintf(stderr, "\\x%02x", ch);
    }
}
#endif


static void
write_to_child(int fd, Screen *screen) {
    ssize_t ret = 0;
#ifdef _WIN32
    // On Windows the child's "fd" is the pty read side; writes must go to the
    // ConPTY input pipe instead.
    extern int windows_pty_write_fd_for(int read_fd);
    int wfd = windows_pty_write_fd_for(fd);
    if (wfd >= 0) fd = wfd;
#endif
    screen_mutex(lock, write);
    while (screen->write_buf_start < screen->write_buf_used) {
        ret = write(fd, screen->write_buf + screen->write_buf_start, screen->write_buf_used - screen->write_buf_start);
#ifdef KITTY_PRINT_BYTES_SENT_TO_CHILD
        fprintf(stderr, "Wrote: %zd bytes: ", ret);
#endif
        if (ret > 0) {
#ifdef KITTY_PRINT_BYTES_SENT_TO_CHILD
            print_text(screen->write_buf + screen->write_buf_start, ret);
#endif
            screen->write_buf_start += ret;
        } else if (ret == 0) {
            // could mean anything, ignore
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno == EWOULDBLOCK || errno == EAGAIN) break;
            perror("Call to write() to child fd failed, discarding data.");
            screen->write_buf_start = screen->write_buf_used;
        }
#ifdef KITTY_PRINT_BYTES_SENT_TO_CHILD
        fprintf(stderr, "\n");
#endif
    }
    const size_t pending = screen->write_buf_used - screen->write_buf_start;
    if (!pending) screen->write_buf_start = screen->write_buf_used = 0;
    else if (screen->write_buf_start > pending) {
        // compact lazily to keep large pastes linear
        memmove(screen->write_buf, screen->write_buf + screen->write_buf_start, pending);
        screen->write_buf_start = 0;
        screen->write_buf_used = pending;
    }
    screen_mutex(unlock, write);
}

#ifdef _WIN32
/* Drain graphics commands the pipe waiter queued and feed each into its target
 * window's parser. Runs on the io_loop thread, so filling the parser write buffer
 * here is serialized with read_bytes() the same way. */
static void
drain_graphics_injections(ChildMonitor *self, bool *data_received) {
    GfxInjection local[GFX_QUEUE_SZ];
    unsigned count;
    pthread_mutex_lock(&gfx_queue_lock);
    count = gfx_queue_count;
    for (unsigned i = 0; i < count; i++) local[i] = gfx_queue[i];
    gfx_queue_count = 0;
    pthread_mutex_unlock(&gfx_queue_lock);
    for (unsigned i = 0; i < count; i++) {
        Screen *screen = NULL;
        size_t child_idx = 0;
        for (size_t c = 0; c < self->count; c++) {
            if (children[c].id == local[i].window_id) {
                screen = children[c].screen;
                child_idx = c;
                break;
            }
        }
        if (screen && local[i].stream_delta) {
            children_mutex(lock);
            Child *child = children + child_idx;
            if (local[i].stream_delta > 0) child->side_channel_streams++;
            else if (child->side_channel_streams) child->side_channel_streams--;
            // A kitten that ended without turning the wrapping off, as one that
            // crashed, leaves the shell after it the plain replies
            if (!child->side_channel_streams) screen->wrap_osc_replies = false;
            if (!child->side_channel_streams && child->held_resize.pending) {
                // The kitten let go of the screen, so the console catches up
                // on the last size it was held back from.
                extern int windows_pty_resize_for(int read_fd, int cols, int rows);
                windows_pty_resize_for(child->fd, child->held_resize.cols, child->held_resize.rows);
                child->held_resize.pending = false;
            }
            children_mutex(unlock);
        } else if (screen) {
            size_t off = 0;
            while (off < local[i].sz) {
                size_t space = 0;
                uint8_t *buf = vt_parser_create_write_buffer(screen->vt_parser, &space);
                if (!space) break;
                size_t n = local[i].sz - off;
                if (n > space) n = space;
                memcpy(buf, local[i].data + off, n);
                vt_parser_commit_write(screen->vt_parser, n);
                off += n;
            }
            // The wake logic only rechecks a child flagged as having new bytes.
            child_input_wake[child_idx].stale = true;
            *data_received = true;
        }
        free(local[i].data);
    }
}
#endif

static bool
input_needs_wake(const ChildInputWake *c) {
    return c->pending.chunk && c->pending.chunk != c->woken_chunk && (c->pending.small_pending || c->pending.large_ready);
}

static ParserInputWake
pending_input_wake_info(ChildMonitor *self, monotonic_t now) {
    ParserInputWake info = {0};
    for (size_t i = 0; i < self->count; i++) {
        ChildInputWake *c = child_input_wake + i;
        // Only this thread commits bytes, so a child with nothing pending at its last
        // query and no reads since still has nothing pending.
        if (c->stale || c->pending.chunk) {
            c->pending = vt_parser_input_wake(children[i].screen->vt_parser, now);
            c->stale = false;
        }
        if (input_needs_wake(c)) {
            if (c->pending.small_pending) info.small_pending = true;
            if (c->pending.large_ready) info.large_ready = true;
        }
        monotonic_t held_until = c->pending.large_held_until;
        if (held_until && (!info.large_held_until || held_until < info.large_held_until)) info.large_held_until = held_until;
    }
    return info;
}

static void
remember_woken_input(ChildMonitor *self) {
    // Uses the state the wake was decided on, so a chunk that arrives after the
    // main thread has parsed is not marked as woken. Must run before the main loop
    // is woken, so that a small chunk which grows in the meantime is still accepted.
    for (size_t i = 0; i < self->count; i++) {
        ChildInputWake *c = child_input_wake + i;
        if (!input_needs_wake(c)) continue;
        if (c->pending.small_pending) vt_parser_accept_input(children[i].screen->vt_parser, c->pending.chunk);
        c->woken_chunk = c->pending.chunk;
    }
}

static void *
io_loop(void *data) {
    // The I/O thread loop
    size_t i;
    int ret;
    bool has_more, child_data_received, has_pending_wakeups = false, last_wakeup_was_early = false;
    // A signal or a removed child that needs the main loop. Latched until WAKEUP, since
    // signalfd is drained on receipt and a removed child is no longer polled.
    bool wake_latched = false;
    monotonic_t last_main_loop_wakeup_at = -1, now = -1, pending_wake_at = 0;
    Screen *screen;
    ChildMonitor *self = (ChildMonitor *)data;
    set_thread_name("KittyChildMon");
#define WAKEUP                                                                               \
    {                                                                                        \
        remember_woken_input(self);                                                          \
        if (self->benchmark_wakeup_fd >= 0) {                                                \
            static const char _wakeup_byte = 1;                                              \
            ssize_t _wakeup_ret UNUSED = write(self->benchmark_wakeup_fd, &_wakeup_byte, 1); \
        } else wakeup_main_loop();                                                           \
        last_main_loop_wakeup_at = now;                                                      \
        last_wakeup_was_early = false;                                                       \
        wake_latched = false;                                                                \
    }

    while (LIKELY(!self->shutting_down)) {
#ifdef _WIN32
        // Detect exited children (no SIGCHLD here) so remove_children below closes
        // their window. child.c wakes this loop when a process exits.
        windows_reap_children(self);
#endif
        children_mutex(lock);
        // A child that exited is no longer polled, so its held output has no deadline here.
        // The main thread flush-parses the remove queue. It does not need a wake for a
        // child it closed itself, the SIGCHLD from the hangup wakes it.
        if (remove_children(self)) {
            wake_latched = true;
            has_pending_wakeups = true;
            pending_wake_at = 0;
        }
        add_children(self);
        children_mutex(unlock);
        child_data_received = false;
        for (i = 0; i < self->count + EXTRA_FDS; i++) children_fds[i].revents = 0;
        for (i = 0; i < self->count; i++) {
            screen = children[i].screen;
            /* printf("i:%lu id:%lu fd: %d read_buf_sz: %lu write_buf_used: %lu\n", i, children[i].id, children[i].fd, screen->read_buf_sz,
             * screen->write_buf_used); */
            children_fds[EXTRA_FDS + i].events = vt_parser_has_space_for_input(screen->vt_parser) ? POLLIN : 0;
            screen_mutex(lock, write);
            children_fds[EXTRA_FDS + i].events |= (screen->write_buf_used ? POLLOUT : 0);
            screen_mutex(unlock, write);
        }
        if (has_pending_wakeups) {
            now = monotonic();
            monotonic_t time_delta = pending_wake_at - now;
            if (time_delta > 0) ret = poll(children_fds, self->count + EXTRA_FDS, monotonic_t_to_ms_ceil(time_delta));
            else ret = 0;
        } else {
            ret = poll(children_fds, self->count + EXTRA_FDS, -1);
        }
        if (ret > 0) {
            if (children_fds[0].revents & POLLIN) drain_fd(children_fds[0].fd); // wakeup
            if (children_fds[1].revents & POLLIN) {
                SignalSet ss = {0};
                wake_latched = true;
                read_signals(children_fds[1].fd, handle_signal, &ss);
                if (ss.kill_signal || ss.reload_config) {
                    children_mutex(lock);
                    if (ss.kill_signal) kill_signal_received = true;
                    if (ss.reload_config) reload_config_signal_received = true;
                    children_mutex(unlock);
                }
                if (ss.child_died) reap_children(self, OPT(close_on_child_death));
            }
            for (i = 0; i < self->count; i++) {
                if (children_fds[EXTRA_FDS + i].revents & (POLLIN | POLLHUP)) {
                    child_data_received = true;
                    child_input_wake[i].stale = true;
                    has_more = read_bytes(children_fds[EXTRA_FDS + i].fd, children[i].screen);
                    if (!has_more) {
                        // child is dead. The next iteration queues it and wakes the main thread.
                        children_mutex(lock);
                        children[i].needs_removal = true;
                        children_mutex(unlock);
                    }
                }
                if (children_fds[EXTRA_FDS + i].revents & POLLOUT) { write_to_child(children[i].fd, children[i].screen); }
                if (children_fds[EXTRA_FDS + i].revents & POLLNVAL) {
                    // fd was closed
                    children_mutex(lock);
                    children[i].needs_removal = true;
                    children_mutex(unlock);
                    log_error("The child %lu had its fd unexpectedly closed", children[i].id);
                }
            }
#ifdef DEBUG_POLL_EVENTS
            for (i = 0; i < self->count + EXTRA_FDS; i++) {
#define P(w) \
    if (children_fds[i].revents & w) printf("i:%lu %s\n", i, #w);
                P(POLLIN);
                P(POLLPRI);
                P(POLLOUT);
                P(POLLERR);
                P(POLLHUP);
                P(POLLNVAL);
#undef P
            }
#endif
        } else if (ret < 0) {
            if (errno != EAGAIN && errno != EINTR) { perror("Call to poll() failed"); }
        }
#ifdef _WIN32
        drain_graphics_injections(self, &child_data_received);
#endif
        // we only wakeup the main loop after input_delay as wakeup is an expensive operation
        // on some platforms, such as cocoa. Small pending input, typically the echo of typed
        // characters, wakes immediately, but at most once per input_delay so that continuous
        // streams of small writes are still coalesced.
        if (child_data_received || wake_latched || has_pending_wakeups) {
            now = monotonic();
            ParserInputWake pending = pending_input_wake_info(self, now);
            // rate_open is the gap since the previous wakeup. A large chunk the
            // parser will accept now (large_ready) wakes inside that gap, once per chunk.
            // A large chunk still inside input_delay waits until new_input_at + input_delay,
            // stored in wait_until, rather than until the next rate-limit slot.
            bool rate_open = now - last_main_loop_wakeup_at > OPT(input_delay);
            bool wake_now = pending.large_ready;
            bool early_small = false;
            bool need_rate_slot = false;
            // The main thread does not arm a timer for a held chunk, this deadline is the only one
            monotonic_t wait_until = pending.large_held_until;
            if (pending.small_pending) {
                if (rate_open) wake_now = true;
                else if (!last_wakeup_was_early) {
                    wake_now = true;
                    // This wake is the one early small wake unless a large chunk
                    // was ready anyway. Marking that would swallow the next echo.
                    early_small = !pending.large_ready;
                } else need_rate_slot = true;
            }
            // A latched wake uses the same rate limit as a small write that already woke early.
            if (wake_latched) {
                if (rate_open) wake_now = true;
                else need_rate_slot = true;
            }
            if (wake_now) {
                WAKEUP;
                if (early_small) last_wakeup_was_early = true;
            } else if (need_rate_slot) {
                monotonic_t rate_at = last_main_loop_wakeup_at + OPT(input_delay);
                if (!wait_until || rate_at < wait_until) wait_until = rate_at;
            }
            has_pending_wakeups = wait_until != 0;
            pending_wake_at = wait_until;
        }
    }
#undef WAKEUP
    children_mutex(lock);
    for (i = 0; i < self->count; i++) children[i].needs_removal = true;
    remove_children(self);
    children_mutex(unlock);
    return 0;
}
// }}}

// {{{ Talk thread functions

typedef struct {
    id_type id;
    size_t num_of_unresponded_messages_sent_to_main_thread, fd_array_idx;
    bool finished_reading, waiting_for_async_response;
    int fd;
    struct {
        char *data;
        size_t capacity, used, command_end;
        bool finished;
    } read;
    struct {
        char *data;
        size_t capacity, used;
        bool failed;
    } write;
    bool is_remote_control_peer;
} Peer;
static id_type peer_id_counter = 0;

typedef struct {
    size_t num_peers, peers_capacity;
    Peer *peers;
    LoopData loop_data;
} TalkData;
static TalkData talk_data = {0};

static int
start_talk_thread(ChildMonitor *self) {
    if (talk_thread_started) return 0;
    if (!init_loop_data(&talk_data.loop_data, 0)) return errno;
    int ret = pthread_create(&self->talk_thread, NULL, talk_loop, self);
    talk_thread_started = ret == 0;
    return ret;
}

typedef struct pollfd PollFD;
#define PEER_LIMIT 256
#define nuke_socket(s)                     \
    {                                      \
        shutdown(s, SHUT_RDWR);            \
        safe_close(s, __FILE__, __LINE__); \
    }

static id_type
add_peer(int peer, bool is_remote_control_peer) {
    id_type ans = 0;
    if (talk_data.num_peers < PEER_LIMIT) {
        ensure_space_for(&talk_data, peers, Peer, talk_data.num_peers + 8, peers_capacity, 8, false);
        Peer *p = talk_data.peers + talk_data.num_peers++;
        memset(p, 0, sizeof(Peer));
        p->fd = peer;
        // MSG_DONTWAIT still blocks on macOS
        int flags = fcntl(peer, F_GETFL);
        if (flags != -1) fcntl(peer, F_SETFL, flags | O_NONBLOCK);
        p->id = ++peer_id_counter;
        if (!p->id) p->id = ++peer_id_counter;
        ans = p->id;
        p->is_remote_control_peer = is_remote_control_peer;
    } else {
        log_error("Too many peers want to talk, ignoring one.");
        nuke_socket(peer);
    }
    return ans;
}

static atomic_int injected_accept_failures = 0; // testing only
static bool accept_error_logged = false;

static PyObject *
fail_next_accepts(PyObject *s UNUSED, PyObject *a) {
#define fail_next_accepts_doc "fail_next_accepts(n) -> make the next n talk thread accepts fail for testing"
    long n = PyLong_AsLong(a);
    if (n == -1 && PyErr_Occurred()) return NULL;
    if (n > INT_MAX) n = INT_MAX;
    const int prev = n >= 0 ? atomic_exchange(&injected_accept_failures, (int)n) : atomic_load(&injected_accept_failures);
    return PyLong_FromLong(prev);
}

static bool
accept_peer(int listen_fd, bool shutting_down, bool is_remote_control_peer, bool verify_peer_uid) {
    int peer = -1, err = 0;
    int injected = atomic_load_explicit(&injected_accept_failures, memory_order_relaxed);
    while (UNLIKELY(injected > 0) && !atomic_compare_exchange_weak(&injected_accept_failures, &injected, injected - 1));
    if (UNLIKELY(injected > 0)) err = EMFILE;
    if (!err) {
        peer = accept(listen_fd, NULL, NULL);
        if (peer == -1) err = errno;
    }
    if (UNLIKELY(peer == -1)) {
        if (err == EINTR) return true;
        if (shutting_down || err == EBADF || err == EINVAL || err == ENOTSOCK) return false;
        if (!accept_error_logged) log_error("accept() on talk socket failed with error: %s", strerror(err));
        accept_error_logged = true;
        if (err != ECONNABORTED && err != EAGAIN && err != EWOULDBLOCK) {
            // the pending connection was not consumed, avoid spinning on a readable listener
            struct timespec ts = {.tv_nsec = 50 * 1000000};
            nanosleep(&ts, NULL);
        }
        return true;
    }
    accept_error_logged = false;
    if (verify_peer_uid) {
        uid_t peer_uid;
        gid_t peer_gid;
        if (!get_peer_credentials(peer, &peer_uid, &peer_gid)) {
            log_error("Denying access to peer because failed to get uid and gid for peer: %d with error: %s", peer, strerror(errno));
            shutdown(peer, SHUT_RDWR);
            safe_close(peer, __FILE__, __LINE__);
            return true;
        }
        if (peer_uid != geteuid()) {
            log_error("Denying access to peer because its uid (%d) does not match our uid (%d)", peer_uid, geteuid());
            shutdown(peer, SHUT_RDWR);
            safe_close(peer, __FILE__, __LINE__);
            return true;
        }
    }
    talk_mutex(lock);
    add_peer(peer, is_remote_control_peer);
    talk_mutex(unlock);
    return true;
}

static void
free_peer(Peer *peer) {
    free(peer->read.data);
    peer->read.data = NULL;
    free(peer->write.data);
    peer->write.data = NULL;
    if (peer->fd > -1) {
        nuke_socket(peer->fd);
        peer->fd = -1;
    }
}

#define KITTY_CMD_PREFIX "\x1bP@kitty-cmd{"

static void
queue_peer_message(ChildMonitor *self, Peer *peer) {
    talk_mutex(lock);
    ensure_space_for(self, messages, Message, self->messages_count + 16, messages_capacity, 16, true);
    Message *m = self->messages + self->messages_count++;
    memset(m, 0, sizeof(Message));
    if (peer->read.used) {
        m->data = malloc(peer->read.used);
        if (m->data) {
            memcpy(m->data, peer->read.data, peer->read.used);
            m->sz = peer->read.used;
        }
    }
    m->peer_id = peer->id;
    m->is_remote_control_peer = peer->is_remote_control_peer;
    peer->num_of_unresponded_messages_sent_to_main_thread++;
    talk_mutex(unlock);
    wakeup_main_loop();
}

static void
notify_on_peer_removal(ChildMonitor *self, const Peer *p) {
    ensure_space_for(self, messages, Message, self->messages_count + 16, messages_capacity, 16, true);
    Message *m = self->messages + self->messages_count++;
    memset(m, 0, sizeof(Message));
    m->data = strdup("peer_death");
    if (m->data) m->sz = strlen("peer_death");
    m->peer_id = p->id;
    m->is_remote_control_peer = p->id;
}

static bool
has_complete_peer_command(Peer *peer) {
    peer->read.command_end = 0;
    if (peer->read.used > sizeof(KITTY_CMD_PREFIX) && memcmp(peer->read.data, KITTY_CMD_PREFIX, sizeof(KITTY_CMD_PREFIX) - 1) == 0) {
        for (size_t i = sizeof(KITTY_CMD_PREFIX) - 1; i < peer->read.used - 1; i++) {
            if (peer->read.data[i] == 0x1b && peer->read.data[i + 1] == '\\') {
                peer->read.command_end = i + 2;
                break;
            }
        }
    }
    return peer->read.command_end ? true : false;
}


static void
dispatch_peer_command(ChildMonitor *self, Peer *peer) {
    if (peer->read.command_end) {
        size_t used = peer->read.used;
        peer->read.used = peer->read.command_end;
        queue_peer_message(self, peer);
        peer->read.used = used;
        if (peer->read.used > peer->read.command_end) {
            peer->read.used -= peer->read.command_end;
            memmove(peer->read.data, peer->read.data + peer->read.command_end, peer->read.used);
        } else peer->read.used = 0;
        peer->read.command_end = 0;
    }
}

static void
read_from_peer(ChildMonitor *self, Peer *peer) {
#define failed(msg)                                     \
    {                                                   \
        log_error("Reading from peer failed: %s", msg); \
        shutdown(peer->fd, SHUT_RD);                    \
        peer->read.finished = true;                     \
        return;                                         \
    }
    if (peer->read.used >= peer->read.capacity) {
        if (peer->read.capacity >= 64 * 1024) failed("Ignoring too large message from peer");
        peer->read.capacity = MAX(8192u, peer->read.capacity * 2);
        peer->read.data = realloc(peer->read.data, peer->read.capacity);
        if (!peer->read.data) failed("Out of memory");
    }
    ssize_t n = recv(peer->fd, peer->read.data + peer->read.used, peer->read.capacity - peer->read.used, 0);
    if (n == 0) {
        peer->read.finished = true;
        shutdown(peer->fd, SHUT_RD);
        while (has_complete_peer_command(peer)) dispatch_peer_command(self, peer);
        queue_peer_message(self, peer);
        free(peer->read.data);
        peer->read.data = NULL;
        peer->read.used = 0;
        peer->read.capacity = 0;
    } else if (n < 0) {
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) failed(strerror(errno));
    } else {
        peer->read.used += n;
        while (has_complete_peer_command(peer)) dispatch_peer_command(self, peer);
    }
#undef failed
}

static void
write_to_peer(Peer *peer) {
    talk_mutex(lock);
    ssize_t n = send(peer->fd, peer->write.data, peer->write.used, MSG_NOSIGNAL);
    if (n == 0) {
        log_error("send() to peer failed to send any data");
        peer->write.used = 0;
        peer->write.failed = true;
    } else if (n < 0) {
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
            log_error("write() to peer socket failed with error: %s", strerror(errno));
            peer->write.used = 0;
            peer->write.failed = true;
        }
    } else {
        if ((size_t)n < peer->write.used) memmove(peer->write.data, peer->write.data + n, peer->write.used - n);
        peer->write.used -= n;
    }
    talk_mutex(unlock);
}

static void
wakeup_talk_loop(bool in_signal_handler) {
    if (talk_thread_started) wakeup_loop(&talk_data.loop_data, in_signal_handler, "talk_loop");
}


static bool
prune_peers(ChildMonitor *self) {
    bool pruned = false;
    for (size_t idx = talk_data.num_peers; idx-- > 0;) {
        Peer *p = talk_data.peers + idx;
        if (p->read.finished && !p->num_of_unresponded_messages_sent_to_main_thread && !p->write.used && !p->waiting_for_async_response) {
            notify_on_peer_removal(self, p);
            free_peer(p);
            remove_i_from_array(talk_data.peers, idx, talk_data.num_peers);
            pruned = true;
        }
    }
    return pruned;
}

static struct {
    size_t num;
    struct {
        int peer_fd, pipe_fd;
    } fds[16];
} peers_to_inject = {0};

static bool
add_peer_to_injection_queue(int peer_fd, int pipe_fd) {
    bool added = false;
    talk_mutex(lock);
    if (peers_to_inject.num < arraysz(peers_to_inject.fds)) {
        peers_to_inject.fds[peers_to_inject.num].peer_fd = peer_fd;
        peers_to_inject.fds[peers_to_inject.num].pipe_fd = pipe_fd;
        peers_to_inject.num++;
        added = true;
    }
    talk_mutex(unlock);
    return added;
}

static void
simple_write_to_pipe(int fd, void *data, size_t sz) {
    // write a small amount of data to a pipe handling only EINTR
    while (true) {
        ssize_t ret = write(fd, data, sz);
        if (ret == -1 && errno == EINTR) continue;
        break;
    }
}


static void *
talk_loop(void *data) {
    // The talk thread loop
    ChildMonitor *self = (ChildMonitor *)data;
    set_thread_name("KittyPeerMon");
    // talk_data.loop_data is initialized by the thread that spawns this one, before it is spawned (see inject_peer() and start())
    PollFD fds[PEER_LIMIT + 8] = {{0}};
    size_t num_listen_fds = 0, num_peer_fds = 0;
#define add_listener(which)                    \
    if (self->which > -1) {                    \
        fds[num_listen_fds].fd = self->which;  \
        fds[num_listen_fds++].events = POLLIN; \
    }
    add_listener(talk_fd);
    add_listener(listen_fd);
#undef add_listener
    fds[num_listen_fds].fd = talk_data.loop_data.wakeup_read_fd;
    fds[num_listen_fds++].events = POLLIN;

    while (LIKELY(!self->shutting_down)) {
        num_peer_fds = 0;
        bool need_to_wakup_main_loop = false;
        talk_mutex(lock);
        if (peers_to_inject.num) {
            for (size_t i = 0; i < peers_to_inject.num; i++) {
                id_type added_peer_id = add_peer(peers_to_inject.fds[i].peer_fd, true);
                simple_write_to_pipe(peers_to_inject.fds[i].pipe_fd, &added_peer_id, sizeof(id_type));
                safe_close(peers_to_inject.fds[i].pipe_fd, __FILE__, __LINE__);
            }
            peers_to_inject.num = 0;
        }
        if (talk_data.num_peers > 0) {
            if (prune_peers(self)) need_to_wakup_main_loop = true;
            for (size_t i = 0; i < talk_data.num_peers; i++) {
                Peer *p = talk_data.peers + i;
                if (!p->read.finished || p->write.used) {
                    p->fd_array_idx = num_listen_fds + num_peer_fds++;
                    fds[p->fd_array_idx].fd = p->fd;
                    fds[p->fd_array_idx].revents = 0;
                    int flags = 0;
                    if (!p->read.finished) flags |= POLLIN;
                    if (p->write.used) flags |= POLLOUT;
                    fds[p->fd_array_idx].events = flags;
                } else p->fd_array_idx = 0;
            }
        }
        talk_mutex(unlock);
        if (need_to_wakup_main_loop) wakeup_main_loop();
        for (size_t i = 0; i < num_listen_fds; i++) fds[i].revents = 0;
        int ret = poll(fds, num_listen_fds + num_peer_fds, -1);
        if (ret > 0) {
            for (size_t i = 0; i < num_listen_fds - 1; i++) {
                if (fds[i].revents & POLLIN) {
                    const bool is_remote_control_peer = fds[i].fd == self->listen_fd;
                    const bool verify_peer_uid = is_remote_control_peer ? self->verify_listen_peer_uid : self->verify_talk_peer_uid;
                    if (!accept_peer(fds[i].fd, self->shutting_down, is_remote_control_peer, verify_peer_uid)) goto end;
                }
            }
            if (fds[num_listen_fds - 1].revents & POLLIN) {
                drain_fd(fds[num_listen_fds - 1].fd); // wakeup
            }
            for (size_t k = 0; k < talk_data.num_peers; k++) {
                Peer *p = talk_data.peers + k;
                if (p->fd_array_idx) {
                    if (fds[p->fd_array_idx].revents & POLLIN) read_from_peer(self, p);
                    if (fds[p->fd_array_idx].revents & POLLOUT) write_to_peer(p);
                    if (fds[p->fd_array_idx].revents & POLLHUP) {
                        // try to read and write nonetheless these functions will set the failed flags.
                        if (!p->read.finished) read_from_peer(self, p);
                        if (p->write.used) write_to_peer(p);
                    }
                    if (fds[p->fd_array_idx].revents & POLLNVAL) {
                        p->read.finished = true;
                        p->write.failed = true;
                        p->write.used = 0;
                    }
                }
            }
        } else if (ret < 0) {
            if (errno != EAGAIN && errno != EINTR) perror("poll() on talk fds failed");
        }
    }
end:
    free_loop_data(&talk_data.loop_data);
    talk_mutex(lock);
    for (size_t i = 0; i < talk_data.num_peers; i++) free_peer(talk_data.peers + i);
    free(talk_data.peers);
    talk_data.peers = NULL;
    talk_data.num_peers = talk_data.peers_capacity = 0;
    talk_mutex(unlock);
    return 0;
}

static void
send_response_to_peer(id_type peer_id, const char *msg, size_t msg_sz, bool is_async_response) {
    bool wakeup = false;
    talk_mutex(lock);
    for (size_t i = 0; i < talk_data.num_peers; i++) {
        Peer *peer = talk_data.peers + i;
        if (peer->id == peer_id) {
            peer->waiting_for_async_response = is_async_response;
            if (peer->num_of_unresponded_messages_sent_to_main_thread) peer->num_of_unresponded_messages_sent_to_main_thread--;
            if (!peer->write.failed) {
                if (peer->write.capacity - peer->write.used < msg_sz) {
                    void *data = realloc(peer->write.data, peer->write.capacity + msg_sz);
                    if (data) {
                        peer->write.data = data;
                        peer->write.capacity += msg_sz;
                    } else fatal("Out of memory");
                }
                if (msg_sz && msg) {
                    memcpy(peer->write.data + peer->write.used, msg, msg_sz);
                    peer->write.used += msg_sz;
                }
            }
            wakeup = true;
            break;
        }
    }
    talk_mutex(unlock);
    if (wakeup) wakeup_talk_loop(false);
}

// }}}

// Boilerplate {{{
static PyMethodDef methods[] = {
    METHOD(add_child, METH_VARARGS) METHOD(inject_peer, METH_O) METHOD(fail_next_accepts, METH_O) METHOD(needs_write, METH_VARARGS) METHOD(start, METH_NOARGS)
        METHOD(wakeup, METH_NOARGS) METHOD(shutdown_monitor, METH_NOARGS) METHOD(main_loop, METH_NOARGS) METHOD(mark_for_close, METH_VARARGS)
            METHOD(resize_pty, METH_VARARGS) METHODB(handled_signals, METH_NOARGS),
    METHOD(set_wakeup_fd, METH_VARARGS) METHOD(parse_input_once, METH_NOARGS){"set_iutf8_winid", (PyCFunction)pyset_iutf8, METH_VARARGS, ""},
    {NULL} /* Sentinel */
};


PyTypeObject ChildMonitor_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "fast_data_types.ChildMonitor",
    .tp_basicsize = sizeof(ChildMonitor),
    .tp_dealloc = (destructor)dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "ChildMonitor",
    .tp_methods = methods,
    .tp_new = new_childmonitor_object,
};


static PyObject *
safe_pipe(PyObject *self UNUSED, PyObject *args) {
    int nonblock = 1;
    if (!PyArg_ParseTuple(args, "|p", &nonblock)) return NULL;
    int fds[2] = {0};
    if (!self_pipe(fds, nonblock)) return PyErr_SetFromErrno(PyExc_OSError);
    return Py_BuildValue("ii", fds[0], fds[1]);
}

static PyObject *
cocoa_set_menubar_title(PyObject *self UNUSED, PyObject *args UNUSED) {
#ifdef __APPLE__
    PyObject *title = NULL;
    if (!PyArg_ParseTuple(args, "U", &title)) return NULL;
    change_menubar_title(title);
#endif
    Py_RETURN_NONE;
}

static PyObject *
send_data_to_peer(PyObject *self UNUSED, PyObject *args) {
    char *msg;
    Py_ssize_t sz;
    unsigned long long peer_id;
    int is_async_response = 0;
    if (!PyArg_ParseTuple(args, "Ks#|p", &peer_id, &msg, &sz, &is_async_response)) return NULL;
    send_response_to_peer(peer_id, msg, sz, is_async_response);
    Py_RETURN_NONE;
}

#ifdef _WIN32
// Windows has had Unix sockets since 1803, but CPython does not build them, so
// listen_on unix: gets its socket here and hands it to the talk thread as the
// tcp one is. The peer's user is checked on accept, see getpeereid.
static PyObject *
listen_on_unix_socket(PyObject *self UNUSED, PyObject *args) {
    const char *path;
    Py_ssize_t len;
    if (!PyArg_ParseTuple(args, "s#", &path, &len)) return NULL;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if ((size_t)len >= sizeof(addr.sun_path)) {
        PyErr_Format(PyExc_ValueError, "The socket path %s is too long, a Unix socket path holds at most %zu bytes", path, sizeof(addr.sun_path) - 1);
        return NULL;
    }
    memcpy(addr.sun_path, path, len + 1);
    SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return PyErr_SetExcFromWindowsErr(PyExc_OSError, WSAGetLastError());
    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(s, SOMAXCONN) != 0) {
        const int err = WSAGetLastError();
        closesocket(s);
        return PyErr_SetExcFromWindowsErrWithFilename(PyExc_OSError, err, path);
    }
    return PyLong_FromLongLong((long long)s);
}

// CPython builds no AF_UNIX on Windows, so kitty connects to a Unix socket,
// such as the one a launcher waits on, from here
static PyObject*
send_to_unix_socket(PyObject *self UNUSED, PyObject *args) {
    const char *path, *data;
    Py_ssize_t len, data_len;
    if (!PyArg_ParseTuple(args, "s#y#", &path, &len, &data, &data_len)) return NULL;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if ((size_t)len >= sizeof(addr.sun_path)) {
        PyErr_Format(PyExc_ValueError, "The socket path %s is too long, a Unix socket path holds at most %zu bytes", path, sizeof(addr.sun_path) - 1);
        return NULL;
    }
    memcpy(addr.sun_path, path, len + 1);
    SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return PyErr_SetExcFromWindowsErr(PyExc_OSError, WSAGetLastError());
    int err = 0;
    if (connect(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) err = WSAGetLastError();
    for (Py_ssize_t sent = 0; !err && sent < data_len;) {
        const int k = send(s, data + sent, (int)(data_len - sent), 0);
        if (k <= 0) err = WSAGetLastError();
        else sent += k;
    }
    shutdown(s, SD_BOTH);
    closesocket(s);
    if (err) return PyErr_SetExcFromWindowsErrWithFilename(PyExc_OSError, err, path);
    Py_RETURN_NONE;
}
#endif

static PyMethodDef module_methods[] = {
    METHODB(safe_pipe, METH_VARARGS),
#ifdef _WIN32
    METHODB(listen_on_unix_socket, METH_VARARGS),
    METHODB(send_to_unix_socket, METH_VARARGS),
#endif
    {"add_timer", (PyCFunction)add_python_timer, METH_VARARGS, ""},
    {"remove_timer", (PyCFunction)remove_python_timer, METH_VARARGS, ""},
    METHODB(monitor_pid, METH_VARARGS),
    METHODB(send_data_to_peer, METH_VARARGS),
    METHODB(cocoa_set_menubar_title, METH_VARARGS),
    METHODB(mask_kitty_signals_process_wide, METH_NOARGS),
    {"sigqueue", (PyCFunction)sig_queue, METH_VARARGS, ""},
    {NULL} /* Sentinel */
};

bool
init_child_monitor(PyObject *module) {
    if (PyType_Ready(&ChildMonitor_Type) < 0) return false;
    if (PyModule_AddObject(module, "ChildMonitor", (PyObject *)&ChildMonitor_Type) != 0) return false;
    Py_INCREF(&ChildMonitor_Type);
    if (PyModule_AddFunctions(module, module_methods) != 0) return false;
#ifdef NO_SIGQUEUE
    PyModule_AddIntConstant(module, "has_sigqueue", 0);
#else
    PyModule_AddIntConstant(module, "has_sigqueue", 1);
#endif
    return true;
}

// }}}
