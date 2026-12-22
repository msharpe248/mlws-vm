/* platform.h - the only OS-specific surface of MLWSVM. Implementations live in
 * posix.c and win32.c; everything else is plain C11. */
#ifndef MLWSVM_PLATFORM_H
#define MLWSVM_PLATFORM_H

#include "../core/common.h"

/* Canonical absolute path (malloc'd) or NULL if the file does not exist. */
char *plat_realpath(const char *path);
/* Modification time in seconds since the epoch, or -1. */
int64_t plat_mtime(const char *path);
bool plat_is_dir(const char *path);
/* List directory entries (excluding . and ..). Caller frees each name and the array. */
bool plat_list_dir(const char *path, char ***names, size_t *n);
/* Monotonic clock in nanoseconds. */
uint64_t plat_now_ns(void);
int64_t plat_wall_ns(void);                  /* the wall clock: ns since 1970-01-01T00:00:00Z */
int64_t plat_local_offset_s(int64_t secs);   /* the local time zone's offset from UTC at a time */
void plat_sleep_ns(uint64_t ns);
/* Absolute path of the running executable (malloc'd), or NULL. */
char *plat_exe_path(const char *argv0);
bool plat_make_executable(const char *path); /* a file just written, as a program */
/* Bytes from stdin, without buffering: up to n, 0 at its end, or, waiting no
 * more than timeout_ns, -1 if none came (UINT64_MAX: waits as long as it takes). */
long plat_stdin_read(void *buf, size_t n, uint64_t timeout_ns);
/* For the test runner: standard input becomes the n bytes of data (a pipe that
 * holds them, its other end closed) until plat_stdin_restore. False if it
 * cannot (n is kept small: the pipe must hold all of it). */
bool plat_stdin_feed(const char *data, size_t n);
void plat_stdin_restore(void);
char *plat_find_in_path(const char *name); /* POSIX: an executable in $PATH, or NULL */
/* Path list separator for MLWSVM_PATH (':' on POSIX, ';' on Windows). */
char plat_path_sep(void);

/* Minimal TCP for the monitor (all sockets are plain ints; -1 = error). */
int plat_tcp_listen(const char *host, int port, char *err, size_t errlen); /* non-blocking listener */
int plat_tcp_accept(int listen_fd);           /* -1 if nothing is pending */
int plat_tcp_connect(const char *host, int port);
bool plat_wait_readable(int fd, uint64_t timeout_ns);
int plat_fd_socket(int fd); /* what a TLS library takes for a socket descriptor */
int plat_sock_dup(int fd, int *err); /* a second descriptor of a socket, or -1 */
long plat_sock_read(int fd, void *buf, size_t n, uint64_t timeout_ns); /* 0 = closed, -1 = error/timeout */
bool plat_sock_write_all(int fd, const void *buf, size_t n);
void plat_sock_close(int fd);
bool plat_is_tty(void);                       /* stdout is a terminal */
void plat_stdio_init(void);                   /* stdout and stderr write bytes as they are (Windows:
                                                 no newline translation, a UTF-8 console) */

/* Threads (pthreads on POSIX, Win32 threads/SRW locks/condition variables). */
typedef struct PlatThread PlatThread;
/* A lock for short critical sections (os_unfair_lock on macOS); PlatMutex is
 * the one to use with a condition variable. */
typedef struct PlatLock PlatLock; /* each on a cache line of its own */
PlatLock *plat_lock_new(void);
void plat_lock_free(PlatLock *l);
void plat_lock(PlatLock *l);
void plat_unlock(PlatLock *l);
typedef struct PlatMutex PlatMutex;
typedef struct PlatCond PlatCond;
PlatThread *plat_thread_start(void (*fn)(void *), void *arg);
void plat_thread_join(PlatThread *t);
PlatMutex *plat_mutex_new(void);
void plat_mutex_free(PlatMutex *m);
void plat_mutex_lock(PlatMutex *m);
void plat_mutex_unlock(PlatMutex *m);
PlatCond *plat_cond_new(void);
void plat_cond_free(PlatCond *c);
void plat_cond_wait(PlatCond *c, PlatMutex *m, uint64_t timeout_ns); /* 0 = no timeout */
void plat_cond_signal(PlatCond *c);
void plat_cond_broadcast(PlatCond *c);
int plat_cpu_count(void);
void plat_thread_detach(PlatThread *t); /* let it run on; its resources go when it ends */

/* Memory for machine code (the JIT, src/vm/jit.inc): a region reserved once,
 * into which pieces of code are written and then made executable, never
 * writable and executable at once. Each piece starts at a multiple of
 * plat_code_align() and is not written again. */
void *plat_code_reserve(size_t size); /* NULL: none to be had */
bool plat_code_write(void *at, const void *src, size_t n);
void plat_code_free(void *region, size_t size);
size_t plat_code_align(void);

/* Shared libraries (native extensions and the FFI). */
void *plat_dlopen(const char *path, char *err, size_t errlen); /* NULL: the program's own symbols */
void *plat_dlsym(void *lib, const char *name);
const char *plat_dl_suffix(void);              /* ".dylib", ".so" or ".dll" */
/* Is a file or directory safe to trust code from: not writable by other users,
 * and owned by the current user or the administrator? If not, says why. */
bool plat_path_trusted(const char *path, char *why, size_t whylen);
bool plat_mkdir(const char *path);            /* one level; true if it now exists */
bool plat_mkdir_private(const char *path);    /* the same, usable by its owner only (0700) */
bool plat_restrict_writes(const char *path);  /* writable only by its owner (0644 / 0755) */

/* ---- I/O for std.fs, std.os and std.net (posix_io.c) ------------------------
 * Functions report failure with an errno-style code in *err; plat_err_code
 * names it for MLWSVM (E_NOT_FOUND, E_PERMISSION, ...). */
int plat_last_error(void);
const char *plat_err_code(int err);
const char *plat_err_text(int err);
/* plat_sock_connect's error when no local port is free, on every system:
 * E_RESOURCES, with this text. */
#define NO_PORT_TEXT "no local port is free (too many connections opened or recently closed)"

#define PLAT_O_READ 1
#define PLAT_O_WRITE 2
#define PLAT_O_RDWR 3
#define PLAT_O_ACCESS 3
#define PLAT_O_CREATE 4
#define PLAT_O_TRUNCATE 8
#define PLAT_O_APPEND 16
#define PLAT_O_EXCLUSIVE 32
#define PLAT_IO_ERR (-1)
#define PLAT_IO_AGAIN (-2) /* a non-blocking descriptor is not ready */
int plat_file_open(const char *path, int mode, int *err);
long plat_fd_read(int fd, void *buf, size_t n, int *err);
long plat_fd_write(int fd, const void *buf, size_t n, int *err);
bool plat_fd_close(int fd);
bool plat_fd_pollable(int fd); /* pipe, socket or terminal: waited for with the poller */
bool plat_fd_set_nonblocking(int fd, bool on);
int64_t plat_fd_seek(int fd, int64_t off, int whence, int *err); /* whence 0 start, 1 current, 2 end */

enum { PLAT_KIND_FILE = 1, PLAT_KIND_DIR = 2, PLAT_KIND_LINK = 3, PLAT_KIND_OTHER = 4 };
typedef struct {
    int64_t size, mtime_ns;
    uint32_t mode; /* permission bits */
    int kind;      /* PLAT_KIND_* */
} PlatStat;
bool plat_stat(const char *path, bool follow_links, PlatStat *st, int *err);
bool plat_remove(const char *path, int *err);
bool plat_rmdir(const char *path, int *err);
bool plat_rename(const char *from, const char *to, int *err);
bool plat_mkdir_err(const char *path, int *err);
char *plat_getcwd(void); /* malloc'd */
char *plat_temp_dir(void); /* malloc'd: $TMPDIR or /tmp; Windows' GetTempPath; without a trailing separator */
/* A new directory, private to its owner, in `dir` (the temp directory if NULL),
 * named prefix + random characters; malloc'd, or NULL with *err set. */
char *plat_make_temp_dir(const char *dir, const char *prefix, int *err);
char *const *plat_environ(void); /* NAME=VALUE strings, NULL-terminated */
void plat_unsetenv(const char *name); /* for the children this process starts */
const char *plat_os_name(void);  /* "macos", "linux", "freebsd", "windows", ... */

/* Child processes. `pipes` selects which of stdin/stdout/stderr get a pipe
 * (the others are inherited); PLAT_MERGE_ERR sends stderr to stdout. */
#define PLAT_PIPE_IN 1
#define PLAT_PIPE_OUT 2
#define PLAT_PIPE_ERR 4
#define PLAT_MERGE_ERR 8
typedef struct {
    int64_t pid;
    int in_fd, out_fd, err_fd; /* our ends of the pipes, or -1 */
} PlatChild;
bool plat_spawn(char *const argv[], int pipes, PlatChild *c, int *err); /* searches PATH */
bool plat_wait_child(int64_t pid, int *exit_code, int *err);           /* blocks; 128+N for signal N */
bool plat_signal_child(int64_t pid, int sig);                          /* 9 = kill, else terminate */

/* Signals to this program that it may take as messages (os.trap): SIGINT,
 * SIGTERM, SIGHUP; on Windows, Ctrl+C and Ctrl+Break are SIGINT and closing
 * the console (or logging off, or shutting down) SIGTERM. While one is
 * trapped, its arrival calls deliver(which), on a thread of its own, not in
 * the signal handler; deliver returns false if nobody took it, and then the
 * signal does what it would have done (usually, the program ends). Let go
 * (on false), it does what it did before it was trapped. */
enum { PLAT_SIGINT = 1, PLAT_SIGTERM = 2, PLAT_SIGHUP = 3, PLAT_SIG__COUNT };
bool plat_signal_trap(int which, bool on, bool (*deliver)(int which));

/* Sockets (std.net). Listening and accepted sockets are non-blocking; connect
 * blocks (run it on the I/O pool). Hosts may be names unless noted. */
void plat_ignore_sigpipe(void);
void plat_raise_fd_limit(void);
bool plat_host_numeric(const char *host); /* "" or an IPv4/IPv6 literal: no DNS needed */
int plat_sock_listen(const char *host, int port, int *err);
int plat_sock_accept(int listen_fd, int *err); /* PLAT_IO_AGAIN if none is waiting */
int plat_sock_connect(const char *host, int port, int64_t timeout_ms, int *err);
int plat_sock_port(int fd); /* the local port */
bool plat_sock_peer(int fd, char *ip, size_t n, int *port);
bool plat_sock_shutdown_write(int fd);
bool plat_resolve(const char *name, char ***addrs, size_t *n, int *err); /* malloc'd strings */
int plat_udp_open(const char *host, int port, int *err);
long plat_udp_send(int fd, const char *host, int port, const void *buf, size_t n, int *err);
long plat_udp_recv(int fd, void *buf, size_t n, char *ip, size_t iplen, int *port, int *err);
bool plat_random_bytes(void *buf, size_t n); /* from the OS's entropy source */

/* The poller: one-shot waits for descriptors to become readable or writable. */
typedef struct PlatPoller PlatPoller;
#define PLAT_POLL_READ 1
#define PLAT_POLL_WRITE 2
PlatPoller *plat_poller_new(void);
void plat_poller_free(PlatPoller *p);
bool plat_poller_arm(PlatPoller *p, int fd, int events, uint64_t token); /* token != 0 */
void plat_poller_forget(PlatPoller *p, int fd);                          /* before closing fd */
int plat_poller_wait(PlatPoller *p, uint64_t *tokens, int max, int64_t timeout_ns); /* -1: forever */
void plat_poller_wake(PlatPoller *p);

#endif
