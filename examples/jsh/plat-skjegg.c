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
 * sent here. The output-capture seam (port_cap_begin) sets it to the capture
 * file's descriptor while it runs an in-shell command, so a command the body
 * spawns reaches the same sink without a dup2 the model lacks. */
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
char **port_environ(void)                          { extern char **environ; return environ; }
int   port_chdir(const char *path)                 { return fs_chdir(path); }
/* The fs interpose moves the cwd with fs_chdir but exposes no read of it, so the
 * shell cannot report where it is; pwd says so rather than guess. An fs_getcwd
 * would fill this in. */
char *port_getcwd(char *buf, int cap)              { (void)buf; (void)cap; return NULL; }

/*
 * The guest reads the inherited environment through port_environ at startup,
 * but the spawn request carries no environment, so port_spawn cannot hand the
 * shell's exported variables to a child. export therefore does not reach a
 * spawned child here; the shell still keeps exported names in its own table, so
 * $VAR expansion in the shell is unaffected.
 */
/* The skjegg guest resolves a command through its fs mounts at spawn time and
 * has no standalone execute test, so which/type/command -v report a name as not
 * found rather than guess. The fs interpose exposes no stat either, so every
 * file test (-e, -f, -d, ...) is false here too. */
int   port_can_exec(const char *path)              { (void)path; return 0; }
int   port_filestat(const char *path)              { (void)path; return 0; }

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

long
port_lseek(int fd, long off, int whence)
{
    return (long)lseek(fd, (off_t)off,
                       whence == PORT_SEEK_CUR ? SEEK_CUR : SEEK_SET);
}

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

/* A fresh name in the current directory. The leading dot keeps the capture
 * file out of an `ls` (without -a) run inside a $(...) that lists the cwd. */
char *
port_tmpname(char *buf, int cap)
{
    static unsigned seq;
    int n = snprintf(buf, (size_t)cap, ".jsht%03u.tmp", seq++ % 1000u);

    if (n <= 0 || n >= cap)
        return NULL;
    return buf;
}

int
port_remove(const char *path)
{
    return unlink(path);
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
 * fds[k] when set, else the output-capture fd for slot 1 (when a capture is
 * open), else the shell's own fd k. Each becomes an {gfd, dst} map entry via
 * fs_fd_backing.
 * The spawn request carries no environment, so env is ignored and export does
 * not reach the child. Returns the child handle, or 0 on failure (after a "not
 * found" message).
 */
port_handle
port_spawn(char **argv, const int fds[3], char **env)
{
    char pathbuf[FS_PATH_MAX];
    const char *path;
    struct spawn_req req;
    struct fdent map[3];
    void *img;
    unsigned len, h;
    int n = 0, k, argc = 0;

    (void)env;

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

/*************************************************************************
 * Output capture (see port.h)
 *
 * This model has no dup2 to rebind fd 1, so a capture goes to a file. The
 * shell points jout at a buffered stream over that file, and cmdsub_out_fd is
 * set to the file's descriptor so a command the body spawns writes to the same
 * file through the fd map (its stdout slot). The shell flushes jout before each
 * spawn, so the two interleave in order. For a $(...) body the file is a
 * temporary read back into a buffer; for a redirect it is the target file.
 * Calls nest LIFO.
 *************************************************************************/
#define PORT_CAP_MAX 16
static struct {
    FILE *fp;
    int prev_out;
    int readback;
    char path[JSH_TMPMAX];
} port_cap_stk[PORT_CAP_MAX];
static int port_cap_sp;

FILE *
port_cap_begin(const char *path, int append)
{
    char tmp[JSH_TMPMAX];
    FILE *fp;
    int i = port_cap_sp, readback = (path == NULL);

    if (i >= PORT_CAP_MAX)
        return NULL;
    if (readback) {
        if (!port_tmpname(tmp, sizeof tmp))
            return NULL;
        path = tmp;
        append = 0;
    }
    fp = fopen(path, append ? "ab" : "wb");
    if (fp == NULL)
        return NULL;
    port_cap_stk[i].fp = fp;
    port_cap_stk[i].readback = readback;
    port_cap_stk[i].prev_out = cmdsub_out_fd;
    port_cap_stk[i].path[0] = '\0';
    if (readback)
        snprintf(port_cap_stk[i].path, JSH_TMPMAX, "%s", path);
    cmdsub_out_fd = fileno(fp);	/* a spawned child's stdout joins this file */
    port_cap_sp++;
    return fp;
}

int
port_cap_end(FILE *stream, char **buf)
{
    int i, len = 0;

    (void)stream;
    if (buf != NULL)
        *buf = NULL;
    if (port_cap_sp <= 0)
        return -1;
    i = --port_cap_sp;
    fflush(port_cap_stk[i].fp);
    fclose(port_cap_stk[i].fp);
    cmdsub_out_fd = port_cap_stk[i].prev_out;
    if (port_cap_stk[i].readback) {
        if (buf != NULL) {
            int fd = port_open_read(port_cap_stk[i].path);

            if (fd >= 0) {
                char *b = NULL, chunk[512];
                long r;

                while ((r = port_read(fd, chunk, (long)sizeof chunk)) > 0) {
                    char *nb = realloc(b, (size_t)len + (size_t)r + 1);

                    if (nb == NULL) { free(b); b = NULL; len = 0; break; }
                    b = nb;
                    memcpy(b + len, chunk, (size_t)r);
                    len += (int)r;
                }
                if (b != NULL)
                    b[len] = '\0';
                *buf = b;
                port_close(fd);
            }
        }
        port_remove(port_cap_stk[i].path);
    }
    return len;
}
