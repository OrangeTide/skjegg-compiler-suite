/* port.h : the platform seam for jsh */

/*
 * jsh.c holds the whole shell and touches the operating system only through
 * the functions declared here. One plat-<name>.c implements them for a
 * platform. A build is jsh.c plus exactly one plat file:
 *
 *     cc -DPORT_HAVE_FORK -DPORT_HAS_RAW_TTY jsh.c plat-posix.c -o jsh
 *
 * A platform is described by a handful of capability macros, set with -D on
 * the build command. jsh.c branches on these, never on a platform name, so a
 * new platform is one plat file and the flags that match it.
 *
 *   PORT_HAVE_FORK    The platform has fork(). jsh isolates a subshell and
 *                     each pipeline stage with a real child process, the way
 *                     a Unix shell does. Without it jsh runs a subshell in its
 *                     own process and launches each command with port_spawn.
 *
 *   PORT_INHERIT_FDS  A spawned child inherits the shell's open descriptors
 *                     0, 1 and 2, and the shell can rebind its own descriptors
 *                     with port_dup2. Set this for a no-fork platform whose
 *                     spawn call hands the child the shell's current fds
 *                     (DOS spawnv, a JOS kernel spawn, Win32 with inherited
 *                     standard handles). Leave it unset when a child's fds come
 *                     only from an explicit map passed to port_spawn.
 *
 *   PORT_SERIAL       The platform cannot run two processes at once, so a
 *                     pipeline runs one stage at a time, each stage's output
 *                     buffered through a temporary file the next stage reads.
 *                     A trailing & runs synchronously. Implies no fork.
 *
 *   PORT_HAS_RAW_TTY  The console can be put in raw mode for the line editor.
 *                     jsh then calls port_term_raw/port_term_restore and echoes
 *                     as the user types. Without it jsh reads cooked input and
 *                     does not echo, which suits a host-cooked console or a
 *                     pipe.
 *
 *   PORT_HAVE_KILL    The platform has a working port_kill, so jsh exposes a
 *                     `kill` built-in that acts on a child the shell started.
 *                     Set it only where the built-in does something real and
 *                     the platform has no external kill to fall back on (the
 *                     skjegg guest, for one). Leave it unset where a child
 *                     cannot be signalled, or where a real kill program is on
 *                     PATH: then `kill` is not a built-in and resolves as an
 *                     ordinary external command. This switch is only for a
 *                     built-in that can work as a separate program; the
 *                     control-flow and state built-ins (cd, export, set and
 *                     the rest) are always present.
 *
 *   PORT_LIBC_FREESTANDING  The platform's C library is not reached through the
 *                     usual <stdio.h> family. port.h then leaves the standard
 *                     includes to the plat file (see below). Most platforms do
 *                     not set this.
 *
 *   PORT_PATH_SEP     The character that separates entries in the PATH
 *                     variable, as a char constant. Defaults to ':' (POSIX).
 *                     A DOS or Windows port sets -DPORT_PATH_SEP=';' so jsh's
 *                     own PATH walk and the `path` built-in match the native
 *                     format the platform's spawn resolves against.
 *
 *   PORT_PATH_NOCASE  Set it where the filesystem ignores case in names, as DOS
 *                     and Windows do. The `path` built-in then compares PATH
 *                     entries without regard to ASCII case, so "C:/Bin" and
 *                     "c:/bin" are the same directory. Left unset, the compare
 *                     is case-sensitive (POSIX).
 *
 *   PORT_HAVE_GLOB    Set it where the platform can list a directory, so jsh
 *                     expands the pathname patterns *, ? and [...] on the
 *                     command line against the filesystem. It then needs the
 *                     port_opendir / port_readdir / port_closedir seam below.
 *                     Left unset, jsh compiles its globbing out and a pattern
 *                     is passed through literally, which suits a tiny platform
 *                     with no directory reader.
 *
 * jsh.c also uses one derived macro, PORT_SELF_FD_REBIND, set below whenever the
 * shell can rebind its own fd and have a child see the change (fork, or
 * inherited fds). It means the platform has a working dup2, so jsh applies an
 * external command's redirect to its own fds around the command; when it is
 * unset, a redirect reaches a spawned child only through the fd map passed to
 * port_spawn. Either way an in-shell command's output capture goes through the
 * port_cap_begin/port_cap_end seam, which hides the mechanism.
 */

#ifndef JSH_PORT_H
#define JSH_PORT_H

/*
 * Standard C library. Most platforms reach it through the usual headers, shared
 * by jsh.c and the plat file. A freestanding platform whose C library is not
 * laid out that way sets PORT_LIBC_FREESTANDING and supplies the same names
 * through its own headers, named in the branch below; a porter for such a
 * platform edits that branch. The names jsh.c needs are the ordinary ones:
 * the string, memory, printf, ctype, exit, atexit and setjmp families.
 */
#ifdef PORT_LIBC_FREESTANDING
#include "u.h"      /* freestanding libc: adjust for the platform */
#include "clib.h"
#else
#include <ctype.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

#ifndef STDIN_FILENO
#define STDIN_FILENO  0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO 2
#endif

/* Derived: can the shell rebind its own fd and have a child inherit it? */
#if defined(PORT_HAVE_FORK) || defined(PORT_INHERIT_FDS)
#define PORT_SELF_FD_REBIND 1
#endif

#if defined(PORT_SERIAL) && defined(PORT_HAVE_FORK)
#error "PORT_SERIAL is for platforms without fork; do not combine with PORT_HAVE_FORK"
#endif

/* The PATH entry separator: ':' on POSIX, ';' on DOS and Windows. */
#ifndef PORT_PATH_SEP
#define PORT_PATH_SEP ':'
#endif

/*
 * A process handle. In the fork model it is a pid; in the spawn model it is
 * whatever opaque token the platform's spawn returns. Signed so a value <= 0
 * can report failure.
 */
typedef long port_handle;

/*************************************************************************
 * Lifecycle and console
 *************************************************************************/

/* Called once at startup, before any other port call. */
void port_init(void);

/* Nonzero if standard input is an interactive terminal. */
int port_isatty(void);

/*
 * Put the console in / out of raw mode for the line editor. Both are no-ops
 * unless PORT_HAS_RAW_TTY. port_term_restore is also safe to call when raw mode
 * was never entered, so error and exit paths can call it unconditionally.
 */
void port_term_raw(void);
void port_term_restore(void);

/*************************************************************************
 * Process identity, environment, working directory
 *************************************************************************/

int   port_getpid(void);                              /* for $$ */

/* True if path names a file this platform would run, for which, type and
 * command -v to report. A platform that cannot test a file for execute returns
 * 0; those builtins then report the name as not found rather than guess. */
int   port_can_exec(const char *path);

/* File predicates for the test builtin. Return a bitmask of the PORT_F_* bits
 * true of path, or 0 when it does not exist or cannot be examined (so a platform
 * that cannot stat leaves every file test false). */
#define PORT_F_EXIST 0x01
#define PORT_F_REG   0x02      /* a regular file */
#define PORT_F_DIR   0x04      /* a directory */
#define PORT_F_READ  0x08      /* readable */
#define PORT_F_WRITE 0x10      /* writable */
#define PORT_F_EXEC  0x20      /* executable */
int   port_filestat(const char *path);

/* The inherited environment at startup, NULL-terminated "NAME=VALUE" strings.
 * jsh copies it into its own variables once (import_environ) and thereafter
 * owns the environment it hands to children (see port_spawn / port_child_exec),
 * so there is no port_setenv/port_getenv: the shell does not mutate or re-read
 * the host environment. */
char **port_environ(void);
int   port_chdir(const char *path);                   /* for cd; <0 on error */

/* The current directory, for pwd, written into buf (cap bytes) and returned, or
 * NULL when the platform cannot report it. The authority is the system, not the
 * shell: a tracked copy would drift from a cd the system resolves (a ".." it
 * collapses, say), so pwd asks each time rather than remembering. */
char *port_getcwd(char *buf, int cap);

/*************************************************************************
 * Byte and descriptor primitives
 *
 * These mirror the POSIX calls jsh needs, named so jsh.c carries no system
 * headers. A short read or write is the caller's to resume; jsh wraps them.
 *************************************************************************/

long port_read(int fd, void *buf, long n);
long port_write(int fd, const void *buf, long n);
int  port_close(int fd);

/*
 * Reposition fd's file offset, like POSIX lseek. whence is PORT_SEEK_SET (an
 * absolute offset) or PORT_SEEK_CUR (relative to the current offset). Returns
 * the resulting absolute offset, or -1 when the fd cannot seek: a pipe, a tty,
 * or a platform with no seek. The reader calls it only on STDIN_FILENO, to read
 * a script a block at a time when standard input is a regular file, seeking back
 * to the first unconsumed byte before an external command inherits that fd. A
 * platform that cannot seek standard input returns -1 and the reader falls back
 * to reading one byte at a time.
 */
#define PORT_SEEK_SET 0
#define PORT_SEEK_CUR 1
long port_lseek(int fd, long off, int whence);

/* Open a file for a redirect. Return the fd, or -1 (errno set) on error.
 * port_open_write truncates an existing file unless append is nonzero. */
int  port_open_read(const char *path);
int  port_open_write(const char *path, int append);

/*
 * Directory listing, for command-line globbing. Built only where PORT_HAVE_GLOB
 * is set. port_opendir returns an opaque handle, or NULL if path is not a
 * readable directory. port_readdir returns the next entry's name (including "."
 * and ".."), valid until the next call on that handle, or NULL at the end.
 * port_closedir releases the handle.
 */
#ifdef PORT_HAVE_GLOB
typedef struct port_dir port_dir;
port_dir   *port_opendir(const char *path);
const char *port_readdir(port_dir *d);
void        port_closedir(port_dir *d);
#endif

/* A pipe, or -1 if the platform has none (a PORT_SERIAL platform may). */
int  port_pipe(int fd[2]);

/* Duplicate a descriptor. port_dup returns the lowest free fd; port_dup2 binds
 * onto newfd. Meaningful only where PORT_SELF_FD_REBIND is set. */
int  port_dup(int fd);
int  port_dup2(int oldfd, int newfd);

/*************************************************************************
 * Wait-status decoding
 *
 * port_waitpid / port_wait / port_reap_nohang fill an int whose encoding is
 * the platform's own; jsh reads it only through these four calls.
 *************************************************************************/

int port_ws_exited(int ws);    /* nonzero if the child exited normally */
int port_ws_code(int ws);      /* its exit status (0-255) when it did */
int port_ws_signaled(int ws);  /* nonzero if a signal killed it */
int port_ws_termsig(int ws);   /* that signal number when it did */

/*************************************************************************
 * Running a command
 *************************************************************************/

#ifdef PORT_HAVE_FORK

/* Fork model. port_fork returns 0 in the child, the child's pid in the parent,
 * or <0 on error. The child calls port_child_exec, which searches PATH, runs
 * the program with env as its environment (a NULL-terminated "NAME=VALUE"
 * array the shell built from its exported variables), falling back to the
 * default shell for a non-exec file, and returns only on failure with errno
 * set; the child then reports and calls port_child_exit. */
port_handle port_fork(void);
void        port_child_exec(char **argv, char **env);
void        port_child_exit(int code);
int         port_waitpid(port_handle pid, int *ws);   /* blocking; <0 on error */

#else

/*
 * Spawn model. port_spawn launches argv as a fresh child. For each standard
 * slot k (0,1,2), the child's descriptor k is the shell descriptor fds[k], or,
 * when fds[k] is -1, the shell's own descriptor k. The platform does whatever
 * its process model needs (rebind-and-inherit, or build an explicit fd map).
 * env is the child's environment, a NULL-terminated "NAME=VALUE" array the
 * shell built from its exported variables; a platform whose spawn cannot carry
 * an environment may ignore it, at the cost of export not reaching the child.
 * It searches PATH and reports "cmd: not found" itself. Returns a handle > 0,
 * or <= 0 on failure. port_wait blocks for one child and fills *ws.
 */
port_handle port_spawn(char **argv, const int fds[3], char **env);
int         port_wait(port_handle h, int *ws);

#endif /* PORT_HAVE_FORK */

/* Reap a finished background child without blocking. Returns 1 and fills *ws
 * and *who when one was collected, else 0. A no-op (returns 0) on a platform
 * that does not track background children. */
int port_reap_nohang(int *ws, port_handle *who);

#ifdef PORT_HAVE_KILL
/* Terminate a child the shell started. Returns 0 on success, <0 if the
 * platform cannot (errno or a message is the plat file's choice). Needed only
 * when PORT_HAVE_KILL is set; see the capability notes above. */
int port_kill(port_handle h, int status);
#endif

/*
 * Temporary files. A here-document is staged through one on every platform; a
 * PORT_SERIAL platform also stages a pipeline through them, and port_cap_begin
 * below captures a $(...) through one where it rebinds fd 1. A platform that
 * needs none of these (no serial pipeline, and a capture that uses a memory
 * stream) need not define them.
 *
 *   port_tmpname fills buf with a fresh temporary file path and returns buf,
 *     or NULL on failure. JSH_TMPMAX is a safe size for buf.
 *   port_remove deletes a file by path; the return value is ignored.
 */
#define JSH_TMPMAX 64
char *port_tmpname(char *buf, int cap);
int   port_remove(const char *path);

/*
 * Capture the output of an in-shell command: a $(...) body, or a builtin or
 * function whose stdout a redirect sends to a file. Every platform implements
 * this, so the shell needs no per-platform code for it. The caller runs the
 * command with its builtin output stream (jout) pointed at the returned FILE*;
 * a command the body spawns sends its stdout to the same place. The port
 * chooses the mechanism: rebind fd 1 onto the file where it has dup2 (so a
 * spawned child is captured too), swap in a memory stream where it has none
 * (WASI), or route both the shell's output and a spawned child's output to one
 * sink on an fd-map model (skjegg). Nestable (LIFO).
 *
 *   port_cap_begin starts a capture to a temporary buffer when path is NULL, or
 *     to the file at path (append chooses truncate vs append) otherwise. It
 *     returns the stream to use as jout, or NULL on failure.
 *   port_cap_end ends the innermost capture and restores the previous output.
 *     For a buffer capture it sets *buf to the captured bytes, malloc'd and
 *     NUL-terminated (the caller frees them), and returns the length; for a file
 *     it sets *buf to NULL and returns 0; it returns -1 on error.
 */
FILE *port_cap_begin(const char *path, int append);
int   port_cap_end(FILE *stream, char **buf);

#endif /* JSH_PORT_H */
