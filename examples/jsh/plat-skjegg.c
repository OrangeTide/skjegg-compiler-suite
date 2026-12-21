/* plat-skjegg.c : the skjegg port of jsh */

/*
 * Build (in the skjegg tree, which has fs.h and the syscall seam):
 *   cc -DPORT_HAVE_KILL jsh.c plat-skjegg.c      (spawn model, explicit fd map)
 *
 * jsh runs as a guest under skj-run, one sandbox per process, with no fork.
 * A command spawns a fresh sandbox and the shell waits on its handle. A child
 * inherits no descriptors: its 0/1/2 come from an explicit fd map the shell
 * fills from its own descriptors, a pipe, or a redirect. This is the spawn
 * model with no fd inheritance, so PORT_SELF_FD_REBIND is left unset and the
 * fd map, not dup2, carries every redirect and pipe end. The host console is
 * cooked, so there is no raw tty.
 *
 * This file cannot be compiled in the jsh host tree, which has no fs.h or
 * syscall seam. It is built and tested in the skjegg tree, where its run-jsh.sh
 * pairs this file with jsh.c against the fs-interpose libc and runs the demo
 * under skj-run. It runs on the rv32, ColdFire and MIPS guests and build-verifies on
 * the LP64 (arm64, x86-64) guests, so the spawn_req layout holds on both an
 * ILP32 and an LP64 guest.
 */

#include "port.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fs.h"

/* The emulator-private lifecycle calls and the fd primitives. */
extern unsigned skj_spawnv(const void *req);
extern unsigned skj_wait(unsigned handle);
extern unsigned skj_kill(unsigned handle, unsigned status);
extern int sched_yield(void);
int pipe(int fd[2]);

/* The spawn/wait ABI constants, as the emulator defines them (emu/sched.h). */
#define SKJ_SPAWN_FLAG_SHARE_MOUNTS 0x1u
#define SKJ_WAIT_BADHANDLE          0xffffffffu
#define SKJ_WAIT_WOULDBLOCK         0xfffffffeu

/* When >= 0, a spawned command's stdout (slot 1, if not otherwise placed) is
 * sent here. Command substitution sets it for a compound body, so a spawned
 * child's output reaches the capture pipe without a dup2 the model lacks. */
static int cmdsub_out_fd = -1;

/*
 * The spawn descriptor is a row of pointer-width words, so an address field
 * (image, argv, fdmap) holds a guest pointer on either an ILP32 or an LP64
 * guest. `unsigned long` is the pointer width on every target here.
 */
struct spawn_req {
    unsigned long size;
    unsigned long image;
    unsigned long image_len;
    unsigned long argv;
    unsigned long argc;
    unsigned long flags;
    unsigned long fdmap;
    unsigned long fdmap_n;
};

/* One fd-map entry: the capability index backing a shell fd, and the id the
 * child should see it as. Matches the host's {gfd, dst} wire layout. */
struct fdent {
    unsigned gfd;
    unsigned dst;
};

/*************************************************************************
 * Console (cooked: every terminal call is a no-op)
 *************************************************************************/

void port_init(void)         { }
void port_term_raw(void)     { }
void port_term_restore(void) { }

/*
 * The guest has no isatty: skj-run wires fd 0 to a file, a pipe or the host
 * console, and the sandbox cannot tell which. Report not-interactive so no
 * prompt is printed, which keeps a piped or redirected script's captured output
 * clean. A genuinely interactive session gets no prompt either, the accepted
 * limitation of a cooked console that cannot detect a terminal.
 */
int  port_isatty(void)       { return 0; }

/*************************************************************************
 * Process identity, environment, working directory
 *************************************************************************/

int   port_getpid(void)                            { return 1; } /* no pid namespace */
char *port_getenv(const char *name)                { return getenv(name); }
char **port_environ(void)                          { extern char **environ; return environ; }
int   port_chdir(const char *path)                 { return fs_chdir(path); }

/*
 * The guest libc reads the environment (getenv, environ) but cannot grow it:
 * there is no setenv, and the spawn request carries no environment, so a child
 * inherits the shell's mounts but not its variables. export therefore cannot
 * propagate a name to a spawned child here; it stays a no-op. The shell still
 * keeps exported names in its own variable table, so $VAR expansion in the
 * shell is unaffected, and getenv still returns what skj-run passed in.
 */
void  port_setenv(const char *name, const char *v) { (void)name; (void)v; }

/*************************************************************************
 * Byte and descriptor primitives
 *
 * There is no dup2 in this model; the fd map carries fd placement instead, so
 * port_dup/port_dup2 are stubs jsh never calls (PORT_SELF_FD_REBIND is unset).
 *************************************************************************/

long port_read(int fd, void *buf, long n)        { return read(fd, buf, (size_t)n); }
long port_write(int fd, const void *buf, long n) { return write(fd, buf, (size_t)n); }
int  port_close(int fd)                           { return close(fd); }
int  port_pipe(int fd[2])                         { return pipe(fd); }
int  port_dup(int fd)                             { (void)fd; return -1; }
int  port_dup2(int oldfd, int newfd)             { (void)oldfd; (void)newfd; return -1; }

int
port_open_read(const char *path)
{
    return open(path, O_RDONLY, 0);
}

int
port_open_write(const char *path, int append)
{
    int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);

    return open(path, flags, 0644);
}

/*************************************************************************
 * Wait-status decoding
 *************************************************************************/

int port_ws_exited(int ws)   { (void)ws; return 1; }
int port_ws_code(int ws)     { return ws >> 8; }
int port_ws_signaled(int ws) { (void)ws; return 0; }
int port_ws_termsig(int ws)  { (void)ws; return 0; }

/*************************************************************************
 * Running a command (spawn model, explicit fd map)
 *************************************************************************/

/* Read a whole file into a malloc'd buffer. Returns the buffer and sets *len,
 * or NULL on any error. The caller frees it after the spawn. */
static void *
slurp_image(const char *path, unsigned *len)
{
    struct stat st;
    char *buf;
    int fd, off = 0, n;

    fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) < 0 || st.st_size <= 0) {
        close(fd);
        return NULL;
    }
    buf = malloc((unsigned)st.st_size);
    if (!buf) {
        close(fd);
        return NULL;
    }
    while (off < (int)st.st_size &&
           (n = read(fd, buf + off, (int)st.st_size - off)) > 0)
        off += n;
    close(fd);
    if (off != (int)st.st_size) {
        free(buf);
        return NULL;
    }
    *len = (unsigned)st.st_size;
    return buf;
}

/* Resolve a command name to a program-image path. A name that names a mount
 * (has a ':' selector) or starts at a root ('/') is used as is; a bare name is
 * looked up in the bin: mount. */
static const char *
resolve_cmd(const char *name, char *buf, int cap)
{
    int i = 0, j = 0;

    if (strchr(name, ':') || name[0] == '/')
        return name;
    while (j < cap - 1 && "bin:"[j]) {
        buf[j] = "bin:"[j];
        j++;
    }
    while (j < cap - 1 && name[i])
        buf[j++] = name[i++];
    buf[j] = '\0';
    return buf;
}

/*
 * Spawn argv as a fresh sandbox. For each slot k the child's descriptor k is
 * fds[k] when set, else the command-substitution capture fd for slot 1, else
 * the shell's own fd k. Each becomes an {gfd, dst} map entry via fs_fd_backing.
 * Returns the child handle, or 0 on failure (after a "not found" message).
 */
port_handle
port_spawn(char **argv, const int fds[3])
{
    char pathbuf[FS_PATH_MAX];
    const char *path;
    struct spawn_req req;
    struct fdent map[3];
    void *img;
    unsigned len, h;
    int n = 0, k, argc = 0;

    path = resolve_cmd(argv[0], pathbuf, sizeof pathbuf);
    img = slurp_image(path, &len);
    if (!img) {
        write(STDOUT_FILENO, argv[0], strlen(argv[0]));
        puts(": not found");
        return 0;
    }

    for (k = 0; k < 3; k++) {
        int pfd, gfd;

        if (fds[k] >= 0)
            pfd = fds[k];                   /* a redirect or pipe placed it */
        else if (k == 1 && cmdsub_out_fd >= 0)
            pfd = cmdsub_out_fd;            /* capturing stdout for $(...) */
        else
            pfd = k;                        /* the shell's own descriptor */

        if (fs_fd_backing(pfd, &gfd) == 0) {
            map[n].gfd = (unsigned)gfd;
            map[n].dst = (unsigned)k;
            n++;
        }
    }

    while (argv[argc] != NULL)
        argc++;

    req.size = sizeof req;
    req.image = (unsigned long)img;
    req.image_len = len;
    req.argv = (unsigned long)argv;
    req.argc = (unsigned long)argc;
    req.flags = SKJ_SPAWN_FLAG_SHARE_MOUNTS;
    req.fdmap = (unsigned long)map;
    req.fdmap_n = (unsigned long)n;
    h = skj_spawnv(&req);
    free(img);
    return (port_handle)h;
}

/* Route a spawned child's default stdout to fd (or -1 to clear). */
void
port_cmdsub_out(int fd)
{
    cmdsub_out_fd = fd;
}

/*
 * Wait for one child. On a parking core skj_wait blocks until it exits; on a
 * core that cannot park it reports WOULDBLOCK, so retry after yielding. A stale
 * handle reads as success. Fills *ws with the synthetic wstatus.
 */
int
port_wait(port_handle h, int *ws)
{
    for (;;) {
        unsigned st = skj_wait((unsigned)h);

        if (st == SKJ_WAIT_WOULDBLOCK) {
            sched_yield();
            continue;
        }
        if (st == SKJ_WAIT_BADHANDLE) {
            *ws = 0;
            return 1;
        }
        *ws = (int)((st & 0xffu) << 8);
        return 1;
    }
}

/* No non-blocking reap in this model; a backgrounded child is cleaned up when
 * the shell exits. */
int
port_reap_nohang(int *ws, port_handle *who)
{
    (void)ws;
    (void)who;
    return 0;
}

#ifdef PORT_HAVE_KILL
int
port_kill(port_handle h, int status)
{
    skj_kill((unsigned)h, (unsigned)status);
    return 0;
}
#endif
