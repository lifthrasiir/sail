/*
 * sail - scrolling tail.
 *
 * Like `tail -n N`, but while input is still coming, the last N lines seen so
 * far are shown on stderr and refreshed periodically. At EOF the preview is
 * removed and the correct last N lines are written to stdout.
 *
 * A preview is shown only when stdout and stderr are the same tty or file, so
 * `sail | cut` or a sail inside a pipeline never draws one:
 *   tty   - redrawn in place with ANSI escapes, erased at the end.
 *   file  - e.g. an agent capturing `2>&1` output: the preview region is
 *           rewritten with ftruncate(2) so that only one copy exists at a
 *           time, and truncated away before the final output. If anyone else
 *           has written to the file since our last update, the old preview is
 *           left alone (never truncating foreign data).
 * Nor is one drawn while reading from a terminal, whose echo it would garble.
 * Setting SAIL_NO_PREVIEW to any non-empty value disables the preview (-P).
 *
 * Multiple files are handled one by one with `==> name <==` headers as tail
 * does. With -f/-F, after the initial tails, appended data is streamed to
 * stdout as tail -f does (-F follows by name: rotation, recreation, files
 * appearing later). Only regular files are followed; files are polled.
 *
 * Anything sail does not implement (-c, -n +N, ...) is handed over to the
 * real tail unchanged: /usr/bin/tail (or -DTAIL_PATH=...) on POSIX, and the
 * tail.exe of Git for Windows on Windows.
 *
 * On SIGINT/SIGTERM/SIGHUP the current tail is emitted as if EOF was reached,
 * then sail dies with the same signal.
 *
 * Build: cc -O2 -o sail sail.c                          (macOS, Linux, BSD)
 *        x86_64-w64-mingw32-gcc -O2 -o sail.exe sail.c  (Windows; or cl sail.c)
 */
#ifdef _WIN32
#  ifndef _CRT_SECURE_NO_WARNINGS
#    define _CRT_SECURE_NO_WARNINGS
#  endif
#  ifndef _CRT_NONSTDC_NO_DEPRECATE
#    define _CRT_NONSTDC_NO_DEPRECATE
#  endif
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <io.h>
#else
#  define _XOPEN_SOURCE 700
#  define _DARWIN_C_SOURCE
#  include <poll.h>
#  include <sys/ioctl.h>
#  include <unistd.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <wchar.h>

#ifdef _MSC_VER
typedef intptr_t ssize_t;
#endif

typedef long long i64;
typedef struct { unsigned long long a, b; } fid_t;  /* (device, inode) */
#define FID_EQ(x, y) ((x).a == (y).a && (x).b == (y).b)

static volatile sig_atomic_t got_sig;
static void on_sig(int sig) { got_sig = sig; }

static void warn(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("sail: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    fflush(stderr);
}

static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        unsigned k = n > (1u << 30) ? 1u << 30 : (unsigned)n;
        ssize_t w = write(fd, p, k);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* ---- platform layer ----------------------------------------------------- */
#ifndef _WIN32

#ifndef TAIL_PATH
#define TAIL_PATH "/usr/bin/tail"
#endif

static void platform_init(void) {}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) { poll(NULL, 0, ms); }

/* >0: readable (or EOF/error pending), 0: timeout, <0: interrupted */
static int wait_readable(int fd, int ms) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    return poll(&pfd, 1, ms);
}

static int fd_info(int fd, fid_t *id, int *reg, i64 *size) {
    struct stat st;
    if (fstat(fd, &st) < 0) return -1;
    if (id) id->a = (unsigned long long)st.st_dev, id->b = (unsigned long long)st.st_ino;
    if (reg) *reg = S_ISREG(st.st_mode);
    if (size) *size = st.st_size;
    return 0;
}

static int path_id(const char *path, fid_t *id) {
    struct stat st;
    if (stat(path, &st) < 0) return -1;
    id->a = (unsigned long long)st.st_dev, id->b = (unsigned long long)st.st_ino;
    return 0;
}

static int open_ro(const char *path) { return open(path, O_RDONLY); }
static i64 fd_seek(int fd, i64 off, int whence) { return lseek(fd, (off_t)off, whence); }
static int fd_truncate(int fd, i64 size) { return ftruncate(fd, (off_t)size); }
static int is_term(int fd) { return isatty(fd); }

static int same_term(void) {
    fid_t a, b;
    return fd_info(1, &a, NULL, NULL) == 0 && fd_info(2, &b, NULL, NULL) == 0 && FID_EQ(a, b);
}

static void term_size(int fd, int *cols, int *rows) {
    struct winsize ws;
    if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row)
        *cols = ws.ws_col, *rows = ws.ws_row;
}

static int term_init(int fd) { (void)fd; return 0; }
static void term_restore(void) {}
static int term_write(int fd, const char *p, size_t n) { return write_all(fd, p, n); }

static void install_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;        /* no SA_RESTART: interrupt read/poll */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

/* Not ours to handle: let the real tail do it, with the original arguments. */
static void passthrough(char **argv) {
    argv[0] = "tail";
    execv(TAIL_PATH, argv);
    warn("cannot run %s: %s", TAIL_PATH, strerror(errno));
    exit(2);
}

#else /* _WIN32 */

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif

static HANDLE fd_handle(int fd) { return (HANDLE)_get_osfhandle(fd); }

static void platform_init(void) {
    _setmode(0, _O_BINARY);
    _setmode(1, _O_BINARY);
    _setmode(2, _O_BINARY);
}

static long long now_ms(void) { return (long long)GetTickCount64(); }
static void sleep_ms(int ms) { Sleep((DWORD)ms); }

static int wait_readable(int fd, int ms) {
    HANDLE h = fd_handle(fd);
    DWORD type = GetFileType(h), mode;
    if (type == FILE_TYPE_PIPE) {
        long long end = now_ms() + ms;
        for (;;) {
            DWORD avail = 0;
            /* failure means a broken pipe: let read() report EOF */
            if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL) || avail) return 1;
            long long rem = end - now_ms();
            if (rem <= 0) return 0;
            if (got_sig) return -1;
            Sleep(rem < 10 ? (DWORD)rem : 10);
        }
    }
    if (type == FILE_TYPE_CHAR && GetConsoleMode(h, &mode))
        return WaitForSingleObject(h, (DWORD)ms) == WAIT_TIMEOUT ? 0 : 1;
    return 1;
}

static void set_errno_win(void) {
    switch (GetLastError()) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_NAME:
    case ERROR_INVALID_DRIVE: case ERROR_BAD_NETPATH:
        errno = ENOENT; break;
    case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION:
        errno = EACCES; break;
    default:
        errno = EIO;
    }
}

static int handle_info(HANDLE h, fid_t *id, int *reg, i64 *size) {
    BY_HANDLE_FILE_INFORMATION bi;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &bi)) {
        set_errno_win();
        return -1;
    }
    if (id) {
        id->a = bi.dwVolumeSerialNumber;
        id->b = (unsigned long long)bi.nFileIndexHigh << 32 | bi.nFileIndexLow;
    }
    if (reg) *reg = !(bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    if (size) *size = (i64)((unsigned long long)bi.nFileSizeHigh << 32 | bi.nFileSizeLow);
    return 0;
}

static int fd_info(int fd, fid_t *id, int *reg, i64 *size) {
    return handle_info(fd_handle(fd), id, reg, size);
}

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

static int path_id(const char *path, fid_t *id) {
    HANDLE h = CreateFileA(path, 0, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) { set_errno_win(); return -1; }
    int r = handle_info(h, id, NULL, NULL);
    CloseHandle(h);
    return r;
}

/* FILE_SHARE_DELETE so that following a log does not block its rotation. */
static int open_ro(const char *path) {
    HANDLE h = CreateFileA(path, GENERIC_READ, SHARE_ALL, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { set_errno_win(); return -1; }
    int fd = _open_osfhandle((intptr_t)h, _O_RDONLY | _O_BINARY);
    if (fd < 0) { CloseHandle(h); errno = EMFILE; }
    return fd;
}

static i64 fd_seek(int fd, i64 off, int whence) { return _lseeki64(fd, off, whence); }
static int fd_truncate(int fd, i64 size) { return _chsize_s(fd, size) ? -1 : 0; }

static int is_term(int fd) {
    DWORD mode;
    return GetConsoleMode(fd_handle(fd), &mode) != 0;
}

static int same_term(void) { return 1; }  /* a process has one console */

static void term_size(int fd, int *cols, int *rows) {
    CONSOLE_SCREEN_BUFFER_INFO ci;
    if (GetConsoleScreenBufferInfo(fd_handle(fd), &ci)) {
        *cols = ci.srWindow.Right - ci.srWindow.Left + 1;
        *rows = ci.srWindow.Bottom - ci.srWindow.Top + 1;
    }
}

static HANDLE term_h;
static DWORD term_mode;
static int term_saved;

static int term_init(int fd) {
    HANDLE h = fd_handle(fd);
    DWORD mode;
    if (!GetConsoleMode(h, &mode)) return -1;
    if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) return 0;
    if (!SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return -1;
    term_h = h, term_mode = mode, term_saved = 1;
    return 0;
}

static void term_restore(void) {
    if (term_saved) SetConsoleMode(term_h, term_mode);
    term_saved = 0;
}

/* The preview is valid UTF-8; write it as such whatever the code page is. */
static int term_write(int fd, const char *p, size_t n) {
    int wn = MultiByteToWideChar(CP_UTF8, 0, p, (int)n, NULL, 0);
    wchar_t *w = malloc(((size_t)wn + 1) * sizeof *w);
    if (!w) return -1;
    MultiByteToWideChar(CP_UTF8, 0, p, (int)n, w, wn);
    int ok = 1;
    for (DWORD off = 0, done; ok && off < (DWORD)wn; off += done)
        ok = WriteConsoleW(fd_handle(fd), w + off, (DWORD)wn - off, &done, NULL) && done;
    free(w);
    return ok ? 0 : -1;
}

static void install_signals(void) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
#ifdef SIGBREAK
    signal(SIGBREAK, on_sig);
#endif
}

static int self_path(const wchar_t *path) {
    wchar_t self[MAX_PATH], a[MAX_PATH], b[MAX_PATH];
    if (!GetModuleFileNameW(NULL, self, MAX_PATH)) return 0;
    if (!GetFullPathNameW(self, MAX_PATH, a, NULL) || !GetFullPathNameW(path, MAX_PATH, b, NULL)) return 0;
    return _wcsicmp(a, b) == 0;
}

static int file_exists(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

/* Find `exe` in PATH, skipping this very program. */
static int search_path(const wchar_t *exe, wchar_t *out) {
    const wchar_t *path = _wgetenv(L"PATH");
    if (!path) return 0;
    for (const wchar_t *p = path; *p;) {
        const wchar_t *e = wcschr(p, L';');
        size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len && len < MAX_PATH - 16) {
            wmemcpy(out, p, len);
            out[len] = 0;
            if (out[len - 1] != L'\\' && out[len - 1] != L'/') wcscat(out, L"\\");
            wcscat(out, exe);
            if (file_exists(out) && !self_path(out)) return 1;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* Git for Windows' tail.exe: in PATH, next to git.exe, or the default place. */
static int find_tail(wchar_t *out) {
    if (search_path(L"tail.exe", out)) return 1;
    wchar_t git[MAX_PATH];
    if (search_path(L"git.exe", git)) {
        static const wchar_t *rel[] = { L"\\..\\usr\\bin\\tail.exe", L"\\..\\..\\usr\\bin\\tail.exe" };
        *wcsrchr(git, L'\\') = 0;    /* <root>\cmd, <root>\bin or <root>\mingw64\bin */
        for (int i = 0; i < 2; i++) {
            if (wcslen(git) + wcslen(rel[i]) >= MAX_PATH) continue;
            wcscpy(out, git);
            wcscat(out, rel[i]);
            if (file_exists(out)) return 1;
        }
    }
    static const wchar_t *env[] = { L"ProgramW6432", L"ProgramFiles", L"LOCALAPPDATA" };
    static const wchar_t *sub[] = { L"\\Git\\usr\\bin\\tail.exe", L"\\Git\\usr\\bin\\tail.exe",
                                    L"\\Programs\\Git\\usr\\bin\\tail.exe" };
    for (int i = 0; i < 3; i++) {
        const wchar_t *v = _wgetenv(env[i]);
        if (!v || wcslen(v) + wcslen(sub[i]) >= MAX_PATH) continue;
        wcscpy(out, v);
        wcscat(out, sub[i]);
        if (file_exists(out)) return 1;
    }
    return 0;
}

/* Run tail.exe with our own command line minus argv[0], verbatim. */
static void passthrough(char **argv) {
    (void)argv;
    wchar_t exe[MAX_PATH];
    if (!find_tail(exe)) {
        warn("unsupported option, and no tail.exe (Git for Windows) found to run instead");
        exit(2);
    }
    const wchar_t *cl = GetCommandLineW(), *rest = cl;
    if (*rest == L'"') {
        rest++;
        while (*rest && *rest != L'"') rest++;
        if (*rest) rest++;
    } else {
        while (*rest && *rest != L' ' && *rest != L'\t') rest++;
    }
    size_t len = wcslen(exe) + wcslen(rest) + 3;
    wchar_t *cmd = malloc(len * sizeof *cmd);
    if (!cmd) exit(2);
    swprintf(cmd, len, L"\"%ls\"%ls", exe, rest);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    HANDLE std[3] = { si.hStdInput, si.hStdOutput, si.hStdError };
    for (int i = 0; i < 3; i++)
        if (std[i] && std[i] != INVALID_HANDLE_VALUE)
            SetHandleInformation(std[i], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetConsoleCtrlHandler(NULL, TRUE);   /* Ctrl-C is for the child */
    if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        warn("cannot run %ls (error %lu)", exe, (unsigned long)GetLastError());
        exit(2);
    }
    DWORD code = 2;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    exit((int)code);
}

#endif /* _WIN32 */

/* ---- buffers and the line ring ------------------------------------------ */

typedef struct { char *p; size_t len, cap; } buf_t;

typedef struct {
    const char *path;   /* NULL for stdin */
    const char *name;   /* for headers and messages */
    int fd;             /* -1 if not open */
    int reg;            /* regular file, hence followable */
    fid_t id;
} file_t;

static buf_t *ring;          /* complete lines, each including its '\n' */
static size_t nmax, ncap, rhead, rcount; /* ring grows up to nmax */
static buf_t partial;        /* current incomplete line */

enum { P_NONE, P_TTY, P_FILE };
static int pmode;
static int prev_rows;          /* tty: rows currently drawn */
static i64 pbase, pend = -1;   /* file: preview region [pbase, pend) */

enum { F_NONE, F_DESCRIPTOR, F_NAME };
static int opt_follow;
static unsigned long opt_interval = 200;  /* preview refresh, ms */
static unsigned long opt_sleep = 1000;    /* follow poll interval, ms */

static int headers;
static const file_t *last_hdr;
static int any_output;

static char rbuf[65536];
static char **g_argv;

static void reserve(buf_t *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->len + extra) cap *= 2;
    if (!(b->p = realloc(b->p, cap))) { warn("out of memory"); exit(2); }
    b->cap = cap;
}

static void append(buf_t *b, const void *s, size_t n) {
    reserve(b, n);
    memcpy(b->p + b->len, s, n);
    b->len += n;
}

static void appends(buf_t *b, const char *s) { append(b, s, strlen(s)); }

static void out_write(const char *p, size_t n) {
    if (write_all(1, p, n) < 0) {
        if (errno != EPIPE) warn("write error: %s", strerror(errno));
        exit(1);
    }
}

static void ring_reset(void) {
    rhead = rcount = 0;
    partial.len = 0;
}

static void push_line(void) {
    if (nmax == 0) { partial.len = 0; return; }
    if (rcount == ncap && ncap < nmax) {   /* not full yet, so rhead == 0 */
        size_t cap = ncap ? ncap * 2 : 64;
        if (cap > nmax) cap = nmax;
        if (!(ring = realloc(ring, cap * sizeof *ring))) { warn("out of memory"); exit(2); }
        memset(ring + ncap, 0, (cap - ncap) * sizeof *ring);
        ncap = cap;
    }
    size_t slot;
    if (rcount < nmax) slot = rcount++;
    else { slot = rhead; rhead = (rhead + 1) % nmax; }
    buf_t t = ring[slot];   /* swap buffers instead of copying */
    ring[slot] = partial;
    partial = t;
    partial.len = 0;
}

static void feed(const char *p, size_t n) {
    while (n) {
        const char *nl = memchr(p, '\n', n);
        size_t k = nl ? (size_t)(nl - p) + 1 : n;
        append(&partial, p, k);
        if (nl) push_line();
        p += k;
        n -= k;
    }
}

/* Number of lines to show; an incomplete last line counts as one. */
static size_t tail_count(void) {
    size_t c = rcount + (partial.len > 0);
    return c < nmax ? c : nmax;
}

/* The i-th (0-based) of the last `cnt` lines. */
static const buf_t *tail_line(size_t i, size_t cnt) {
    size_t total = rcount + (partial.len > 0);
    size_t idx = total - cnt + i;
    if (idx == rcount) return &partial;
    return &ring[(rhead + idx) % nmax];
}

/* ---- preview ------------------------------------------------------------ */

/* Decode one UTF-8 sequence; 0 if invalid. */
static size_t u8_decode(const unsigned char *s, size_t n, unsigned *cp) {
    unsigned c = s[0], v;
    size_t len;
    if (c < 0x80) { *cp = c; return 1; }
    if (c < 0xc2) return 0;
    if (c < 0xe0) len = 2, v = c & 0x1f;
    else if (c < 0xf0) len = 3, v = c & 0x0f;
    else if (c < 0xf5) len = 4, v = c & 0x07;
    else return 0;
    if (n < len) return 0;
    for (size_t i = 1; i < len; i++) {
        if ((s[i] & 0xc0) != 0x80) return 0;
        v = v << 6 | (s[i] & 0x3f);
    }
    if ((len == 3 && v < 0x800) || (len == 4 && (v < 0x10000 || v > 0x10ffff)) ||
        (v >= 0xd800 && v <= 0xdfff))
        return 0;
    *cp = v;
    return len;
}

/* Terminal columns of a code point: an approximation of wcwidth(3). */
static int cp_width(unsigned cp) {
    static const unsigned zero[][2] = {
        {0x0300, 0x036f}, {0x0483, 0x0489}, {0x0591, 0x05bd}, {0x0610, 0x061a},
        {0x064b, 0x065f}, {0x0e31, 0x0e31}, {0x0e34, 0x0e3a}, {0x0e47, 0x0e4e},
        {0x1160, 0x11ff}, {0x1ab0, 0x1aff}, {0x1dc0, 0x1dff}, {0x200b, 0x200f},
        {0x202a, 0x202e}, {0x2060, 0x2064}, {0x20d0, 0x20ff}, {0xfe00, 0xfe0f},
        {0xfe20, 0xfe2f}, {0xfeff, 0xfeff}, {0xe0100, 0xe01ef},
    };
    static const unsigned wide[][2] = {
        {0x1100, 0x115f}, {0x231a, 0x231b}, {0x2329, 0x232a}, {0x23e9, 0x23ec},
        {0x23f0, 0x23f0}, {0x23f3, 0x23f3}, {0x25fd, 0x25fe}, {0x2614, 0x2615},
        {0x2648, 0x2653}, {0x267f, 0x267f}, {0x2693, 0x2693}, {0x26a1, 0x26a1},
        {0x26aa, 0x26ab}, {0x26bd, 0x26be}, {0x26c4, 0x26c5}, {0x26ce, 0x26ce},
        {0x26d4, 0x26d4}, {0x26ea, 0x26ea}, {0x26f2, 0x26f3}, {0x26f5, 0x26f5},
        {0x26fa, 0x26fa}, {0x26fd, 0x26fd}, {0x2705, 0x2705}, {0x270a, 0x270b},
        {0x2728, 0x2728}, {0x274c, 0x274c}, {0x274e, 0x274e}, {0x2753, 0x2755},
        {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27b0, 0x27b0}, {0x27bf, 0x27bf},
        {0x2b1b, 0x2b1c}, {0x2b50, 0x2b50}, {0x2b55, 0x2b55}, {0x2e80, 0x303e},
        {0x3041, 0x33ff}, {0x3400, 0x4dbf}, {0x4e00, 0x9fff}, {0xa000, 0xa4cf},
        {0xa960, 0xa97f}, {0xac00, 0xd7a3}, {0xf900, 0xfaff}, {0xfe10, 0xfe19},
        {0xfe30, 0xfe6f}, {0xff00, 0xff60}, {0xffe0, 0xffe6}, {0x16fe0, 0x18aff},
        {0x1b000, 0x1b2ff}, {0x1f004, 0x1f004}, {0x1f0cf, 0x1f0cf}, {0x1f18e, 0x1f18e},
        {0x1f191, 0x1f19a}, {0x1f200, 0x1f2ff}, {0x1f300, 0x1f64f}, {0x1f680, 0x1f6ff},
        {0x1f7e0, 0x1f7eb}, {0x1f90c, 0x1f9ff}, {0x1fa70, 0x1faff}, {0x20000, 0x3fffd},
    };
    if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0)) return -1;
    for (size_t i = 0; i < sizeof zero / sizeof *zero; i++)
        if (cp >= zero[i][0] && cp <= zero[i][1]) return 0;
    for (size_t i = 0; i < sizeof wide / sizeof *wide; i++)
        if (cp >= wide[i][0] && cp <= wide[i][1]) return 2;
    return 1;
}

#ifdef _WIN32
/* Console programs write in the console code page, and so the console shows
 * our verbatim stdout. A line that is not UTF-8 is shown in that code page. */
static const char *preview_text(const char *s, size_t *n, buf_t *tmp) {
    const unsigned char *u = (const unsigned char *)s;
    unsigned cp;
    size_t i = 0, r;
    while (i < *n && (r = u8_decode(u + i, *n - i, &cp))) i += r;
    UINT ocp = GetConsoleOutputCP();
    if (i == *n || ocp == CP_UTF8 || *n > INT_MAX) return s;
    int wn = MultiByteToWideChar(ocp, 0, s, (int)*n, NULL, 0);
    wchar_t *w = wn > 0 ? malloc((size_t)wn * sizeof *w) : NULL;
    if (!w) return s;
    MultiByteToWideChar(ocp, 0, s, (int)*n, w, wn);
    int un = WideCharToMultiByte(CP_UTF8, 0, w, wn, NULL, 0, NULL, NULL);
    tmp->len = 0;
    reserve(tmp, un > 0 ? (size_t)un : 0);
    if (un > 0) WideCharToMultiByte(CP_UTF8, 0, w, wn, tmp->p, un, NULL, NULL);
    free(w);
    if (un <= 0) return s;
    *n = (size_t)un;
    return tmp->p;
}
#else
static const char *preview_text(const char *s, size_t *n, buf_t *tmp) {
    (void)n, (void)tmp;
    return s;
}
#endif

/* Append a line made safe (valid UTF-8, no controls) for `width` columns. */
static void sanitize(buf_t *out, const char *s, size_t n, int width) {
    static buf_t tmp;
    s = preview_text(s, &n, &tmp);
    const unsigned char *u = (const unsigned char *)s;
    int col = 0;
    size_t i = 0;
    while (i < n) {
        unsigned c = u[i], cp;
        if (c == 0x1b) {                     /* skip CSI / 2-byte escapes */
            i++;
            if (i < n && u[i] == '[') {
                i++;
                while (i < n && !(u[i] >= 0x40 && u[i] <= 0x7e)) i++;
                if (i < n) i++;
            } else if (i < n) i++;
            continue;
        }
        if (c == '\t') {
            if (col + 1 > width) break;
            append(out, " ", 1);
            col++, i++;
            continue;
        }
        size_t r = u8_decode(u + i, n - i, &cp);
        if (!r) {
            if (col + 1 > width) break;
            append(out, "?", 1);
            col++, i++;
            continue;
        }
        int w = cp_width(cp);
        if (w < 0) { i += r; continue; }
        if (col + w > width) break;
        append(out, s + i, r);
        col += w;
        i += r;
    }
}

static void render_tty(int final) {
    buf_t out = {0};
    if (prev_rows) {
        char tmp[32];
        snprintf(tmp, sizeof tmp, "\r\033[%dA", prev_rows);
        appends(&out, tmp);
    }
    prev_rows = 0;
    if (!final) {
        int cols = 80, rows = 24;
        term_size(2, &cols, &rows);
        size_t cnt = tail_count();
        size_t show = cnt;
        if (rows > 1 && show > (size_t)(rows - 1)) show = (size_t)(rows - 1);
        for (size_t i = cnt - show; i < cnt; i++) {
            const buf_t *l = tail_line(i, cnt);
            size_t len = l->len;
            if (len && l->p[len - 1] == '\n') len--;
            sanitize(&out, l->p, len, cols > 1 ? cols - 1 : 1);
            appends(&out, "\033[K\n");
            prev_rows++;
        }
    }
    appends(&out, "\033[J");
    if (term_write(2, out.p, out.len) < 0) pmode = P_NONE;
    free(out.p);
}

/* Truncate our previous preview away if nobody else wrote after it. */
static int file_rewind(void) {
    i64 size;
    if (fd_info(2, NULL, NULL, &size) < 0) return -1;
    if (pend >= 0 && size == pend) {
        if (fd_truncate(2, pbase) < 0) return -1;
    } else {
        pbase = size;  /* foreign data (or first time): start anew */
    }
    if (fd_seek(2, pbase, SEEK_SET) < 0) return -1;
    pend = pbase;
    return 0;
}

static void render_file(int final) {
    if (file_rewind() < 0) { pmode = P_NONE; return; }
    if (final) return;
    buf_t out = {0};
    size_t cnt = tail_count();
    for (size_t i = 0; i < cnt; i++) {
        const buf_t *l = tail_line(i, cnt);
        append(&out, l->p, l->len);
    }
    if (partial.len && cnt) append(&out, "\n", 1);
    i64 size;
    if (write_all(2, out.p, out.len) < 0 || fd_info(2, NULL, NULL, &size) < 0) pmode = P_NONE;
    else pend = size;
    free(out.p);
}

static void render(int final) {
    if (pmode == P_TTY) render_tty(final);
    else if (pmode == P_FILE) render_file(final);
}

/* ---- files -------------------------------------------------------------- */

static void print_header(const file_t *f) {
    if (!headers || last_hdr == f) return;
    buf_t b = {0};
    if (any_output) appends(&b, "\n");
    appends(&b, "==> ");
    appends(&b, f->name);
    appends(&b, " <==\n");
    out_write(b.p, b.len);
    free(b.p);
    last_hdr = f;
    any_output = 1;
}

static int open_file(file_t *f) {
    int fd = f->path ? open_ro(f->path) : 0;
    if (fd < 0) return -1;
    f->fd = fd;
    if (fd_info(fd, &f->id, &f->reg, NULL) < 0) {   /* pipe, console, ... */
        f->reg = 0;
        memset(&f->id, 0, sizeof f->id);
    }
    return 0;
}

static int read_full(int fd, char *p, size_t n) {
    while (n) {
        ssize_t r = read(fd, p, (unsigned)n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* For a seekable regular file, seek to the start of the last nmax lines. */
static void seek_tail(int fd) {
    i64 cur = fd_seek(fd, 0, SEEK_CUR), size;
    if (cur < 0 || fd_info(fd, NULL, NULL, &size) < 0 || size <= cur) return;
    i64 pos = size, start = cur;
    size_t cnt = 0;
    if (nmax == 0) { fd_seek(fd, size, SEEK_SET); return; }
    while (pos > cur) {
        size_t k = pos - cur < (i64)sizeof rbuf ? (size_t)(pos - cur) : sizeof rbuf;
        pos -= (i64)k;
        if (fd_seek(fd, pos, SEEK_SET) < 0 || read_full(fd, rbuf, k) < 0) break;
        for (size_t i = k; i-- > 0;) {
            if (rbuf[i] != '\n' || pos + (i64)i == size - 1) continue;
            if (++cnt == nmax) { start = pos + (i64)i + 1; goto done; }
        }
    }
done:
    fd_seek(fd, start, SEEK_SET);
}

/* Read f to EOF with a live preview, then print its tail. */
static int tail_file(file_t *f) {
    int status = 0, dirty = 0;
    long long last = 0;
    /* A terminal input echoes what is typed, which the preview would garble. */
    int pv = pmode != P_NONE && !is_term(f->fd);

    ring_reset();
    if (f->reg) seek_tail(f->fd);
    while (!got_sig) {
        if (dirty && pv && pmode != P_NONE) {
            long long wait = last + (long long)opt_interval - now_ms();
            if (wait <= 0) { render(0); last = now_ms(); dirty = 0; continue; }
            if (wait_readable(f->fd, (int)wait) <= 0) continue;  /* timeout/EINTR */
        }
        ssize_t r = read(f->fd, rbuf, sizeof rbuf);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (pv) render(1);
            warn("error reading '%s': %s", f->name, strerror(errno));
            status = 1;
            break;
        }
        if (r == 0) break;
        feed(rbuf, (size_t)r);
        dirty = 1;
    }
    if (pv) render(1);

    print_header(f);
    buf_t out = {0};
    size_t cnt = tail_count();
    for (size_t i = 0; i < cnt; i++) {
        const buf_t *l = tail_line(i, cnt);
        append(&out, l->p, l->len);
    }
    out_write(out.p, out.len);
    if (out.len) any_output = 1;
    free(out.p);
    return status;
}

/* Copy whatever has been appended to f since the last read. */
static void drain(file_t *f) {
    i64 cur = fd_seek(f->fd, 0, SEEK_CUR), size;
    if (fd_info(f->fd, NULL, NULL, &size) == 0 && cur > size) {
        warn("%s: file truncated", f->name);
        fd_seek(f->fd, 0, SEEK_SET);
    }
    while (!got_sig) {
        ssize_t r = read(f->fd, rbuf, sizeof rbuf);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        print_header(f);
        out_write(rbuf, (size_t)r);
    }
}

/* -F: notice the name pointing to another file, or (dis)appearing. */
static void check_name(file_t *f) {
    fid_t id;
    if (path_id(f->path, &id) < 0) {
        int e = errno;
        if (f->fd >= 0) {
            drain(f);
            close(f->fd);
            f->fd = -1;
            warn("'%s' has become inaccessible: %s", f->name, strerror(e));
        }
        return;
    }
    if (f->fd >= 0 && FID_EQ(id, f->id)) return;
    int was_open = f->fd >= 0;
    if (was_open) {
        drain(f);
        close(f->fd);
        f->fd = -1;
    }
    if (open_file(f) < 0) return;
    if (!f->reg) { close(f->fd); f->fd = -1; return; }
    warn("'%s' has %s; following new file", f->name, was_open ? "been replaced" : "appeared");
}

static void follow(file_t *files, int nfiles) {
    int named = 0;  /* tail -f on a stdin pipe just exits, silently */
    for (int i = 0; i < nfiles; i++) named |= files[i].path != NULL || files[i].fd >= 0;
    for (;;) {
        int alive = 0;
        for (int i = 0; i < nfiles && !got_sig; i++) {
            file_t *f = &files[i];
            if (opt_follow == F_NAME && f->path) {
                check_name(f);
                alive++;
            }
            if (f->fd < 0 || !f->reg) continue;
            if (!(opt_follow == F_NAME && f->path)) alive++;
            drain(f);
        }
        if (got_sig) return;
        if (!alive) {
            if (named) warn("no files remaining");
            return;
        }
        sleep_ms((int)opt_sleep);
    }
}

/* ---- main --------------------------------------------------------------- */

static void usage(void) {
    fputs("usage: sail [-fFqvP] [-n N | -N] [-s SEC] [-i MS] [file ...]\n"
          "  -n N   output the last N lines (default 10)\n"
          "  -f     follow appended data (--follow=descriptor)\n"
          "  -F     follow by name, retrying (--follow=name --retry)\n"
          "  -q/-v  never/always print file name headers\n"
          "  -s SEC follow polling interval in seconds (default 1)\n"
          "  -i MS  preview refresh interval in milliseconds (default 200)\n"
          "  -P     disable the stderr preview (or set SAIL_NO_PREVIEW)\n"
          "Other options are handed over to the real tail.\n", stderr);
    exit(2);
}

static void fallback(void) { passthrough(g_argv); }

static unsigned long parse_num(const char *s) {
    char *end;
    if (*s < '0' || *s > '9') fallback();
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end) fallback();
    return v;
}

static unsigned long parse_sec(const char *s) {
    char *end;
    double v = strtod(s, &end);
    if (!*s || *end || !(v >= 0) || v > 1e6) fallback();
    return (unsigned long)(v * 1000);
}

int main(int argc, char **argv) {
    unsigned long n = 10;
    int no_preview = 0, opt_headers = -1, opts_done = 0, nfiles = 0;
    file_t *files = calloc((size_t)argc + 1, sizeof *files);
    if (!files) { warn("out of memory"); return 2; }

    g_argv = argv;
    platform_init();
    if (argc > 1 && argv[1][0] == '+') fallback();  /* obsolete `tail +N` */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (opts_done || a[0] != '-' || !a[1]) {
            files[nfiles].path = a;
            files[nfiles++].name = a;
            continue;
        }
        if (a[1] == '-') {
            const char *eq = strchr(a, '=');
            size_t kl = eq ? (size_t)(eq - a) : strlen(a);
#define LONG(s) (kl == strlen(s) && !strncmp(a, s, kl))
#define ARG() (eq ? eq + 1 : (++i < argc ? argv[i] : (fallback(), "")))
            if (!a[2]) opts_done = 1;
            else if (LONG("--lines")) n = parse_num(ARG());
            else if (LONG("--follow")) {
                if (!eq || !strcmp(eq + 1, "descriptor")) opt_follow = F_DESCRIPTOR;
                else if (!strcmp(eq + 1, "name")) opt_follow = F_NAME;
                else fallback();
            }
            else if (LONG("--retry")) { /* implied by --follow=name */ }
            else if (LONG("--quiet") || LONG("--silent")) opt_headers = 0;
            else if (LONG("--verbose")) opt_headers = 1;
            else if (LONG("--sleep-interval")) opt_sleep = parse_sec(ARG());
            else if (LONG("--help")) usage();
            else fallback();
            continue;
        }
        for (int j = 1; a[j]; j++) {
            char c = a[j];
            if (c >= '0' && c <= '9') {
                char tmp[32];
                size_t k = 0;
                while (a[j] >= '0' && a[j] <= '9' && k < sizeof tmp - 1) tmp[k++] = a[j++];
                tmp[k] = 0;
                n = parse_num(tmp);
                j--;
                continue;
            }
            if (c == 'n' || c == 's' || c == 'i') {
                const char *v = a[j + 1] ? a + j + 1 : (++i < argc ? argv[i] : NULL);
                if (!v) fallback();
                if (c == 'n') n = parse_num(v);
                else if (c == 's') opt_sleep = parse_sec(v);
                else opt_interval = parse_num(v);
                break;
            }
            switch (c) {
            case 'f': opt_follow = F_DESCRIPTOR; break;
            case 'F': opt_follow = F_NAME; break;
            case 'q': opt_headers = 0; break;
            case 'v': opt_headers = 1; break;
            case 'P': no_preview = 1; break;
            default: fallback();
            }
        }
    }
    for (int i = 0; i < nfiles; i++)
        if (!strcmp(files[i].path, "-")) files[i].path = NULL;
    if (nfiles == 0) nfiles = 1;
    for (int i = 0; i < nfiles; i++) {
        files[i].fd = -1;
        if (!files[i].path) files[i].name = "standard input";
    }
    headers = opt_headers >= 0 ? opt_headers : nfiles > 1;
    nmax = n;

    const char *env = getenv("SAIL_NO_PREVIEW");
    if (env && *env) no_preview = 1;
    pmode = P_NONE;
    if (!no_preview && nmax) {
        fid_t a, b;
        int reg = 0;
        if (is_term(1) && is_term(2)) {
            if (same_term() && term_init(2) == 0) pmode = P_TTY;
        } else if (fd_info(1, &a, NULL, NULL) == 0 && fd_info(2, &b, &reg, NULL) == 0 &&
                   FID_EQ(a, b) && reg) {
            pmode = P_FILE;
        }
    }

    install_signals();

    int status = 0;
    for (int i = 0; i < nfiles && !got_sig; i++) {
        file_t *f = &files[i];
        if (open_file(f) < 0) {
            warn("cannot open '%s' for reading: %s", f->name, strerror(errno));
            status = 1;
            continue;
        }
        status |= tail_file(f);
        if (!opt_follow || !f->reg) {
            if (f->path) close(f->fd);
            f->fd = -1;
        }
    }
    term_restore();

    if (opt_follow && !got_sig) follow(files, nfiles);

    if (got_sig) {
        signal(got_sig, SIG_DFL);
        raise(got_sig);
    }
    return status;
}
