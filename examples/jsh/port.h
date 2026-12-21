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
 * new port writes one plat file and picks the flags that match it.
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
 *                     includes to the plat file (see below). Most ports do not
 *                     set this.
 *
 * jsh.c also uses one derived macro, PORT_SELF_FD_REBIND, set below whenever the
 * shell can rebind its own fd and have a child see the change (fork, or
 * inherited fds). It selects the in-process redirection strategy: dup2 the
 * shell's own fd for a redirected builtin and for a $(compound list) body, or,
 * when it is unset, route a spawned child's output through port_cmdsub_out and
 * leave an in-process builtin unredirected.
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
char *port_getenv(const char *name);
void  port_setenv(const char *name, const char *value);
char **port_environ(void);                            /* NULL-terminated, for export */
int   port_chdir(const char *path);                   /* for cd; <0 on error */

/*************************************************************************
 * Byte and descriptor primitives
 *
 * These mirror the POSIX calls jsh needs, named so jsh.c carries no system
 * headers. A short read or write is the caller's to resume; jsh wraps them.
 *************************************************************************/

long port_read(int fd, void *buf, long n);
long port_write(int fd, const void *buf, long n);
int  port_close(int fd);

/* Open a file for a redirect. Return the fd, or -1 (errno set) on error.
 * port_open_write truncates an existing file unless append is nonzero. */
int  port_open_read(const char *path);
int  port_open_write(const char *path, int append);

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
 * the program (falling back to the default shell for a non-exec file), and
 * returns only on failure with errno set; the child then reports and calls
 * port_child_exit. */
port_handle port_fork(void);
void        port_child_exec(char **argv);
void        port_child_exit(int code);
int         port_waitpid(port_handle pid, int *ws);   /* blocking; <0 on error */

#else

/*
 * Spawn model. port_spawn launches argv as a fresh child. For each standard
 * slot k (0,1,2), the child's descriptor k is the shell descriptor fds[k], or,
 * when fds[k] is -1, the shell's own descriptor k. The platform does whatever
 * its process model needs (rebind-and-inherit, or build an explicit fd map).
 * It searches PATH and reports "cmd: not found" itself. Returns a handle > 0,
 * or <= 0 on failure. port_wait blocks for one child and fills *ws.
 */
port_handle port_spawn(char **argv, const int fds[3]);
int         port_wait(port_handle h, int *ws);

/*
 * When PORT_SELF_FD_REBIND is unset, jsh cannot dup2 its own fd 1 onto a pipe
 * to capture a $(compound list). It instead calls this before running such a
 * body: a spawned child whose slot 1 would be the shell's own fd 1 is sent to
 * fd instead. Pass -1 to clear it. A no-op where self-rebind is available.
 */
#ifndef PORT_SELF_FD_REBIND
void port_cmdsub_out(int fd);
#endif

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
 * Temporary files, used only by a PORT_SERIAL platform, which has no pipe and
 * so stages a pipeline and captures a $(...) through temporary files. A
 * non-serial platform need not define these.
 *
 *   port_tmpname fills buf with a fresh temporary file path and returns buf,
 *     or NULL on failure. JSH_TMPMAX is a safe size for buf.
 *   port_remove deletes a file by path; the return value is ignored.
 */
#define JSH_TMPMAX 64
char *port_tmpname(char *buf, int cap);
int   port_remove(const char *path);

#endif /* JSH_PORT_H */
