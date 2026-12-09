/*
 * ports/ps5/ps5_title.c - a game on win32hle as a PlayStation 5 homebrew
 * title: the process around the game (ps5_title.h).
 *
 * Built into a title for the console only (__PROSPERO__, the payload SDK's
 * compiler); elsewhere it is empty.
 */
#ifdef __PROSPERO__

#include "ps5_title.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int sceSystemServiceLoadExec(const char *path, const char *const *argv);
int sceKernelUsleep(uint32_t microseconds);

static const char *s_data;
static const char *s_data_why;

/* ---- the folders ---------------------------------------------------------------- */

const char *ps5_title_content_dir(void) { return "/app0/"; }

static int folder_takes_a_file(const char *folder)
{
    char path[96];
    snprintf(path, sizeof path, "%s.pcrecomp-write-probe", folder);
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return 0;
    close(fd);
    unlink(path);
    return 1;
}

/* Decided once: /app0/ when it can be written and does not say it is an
 * image (an image mounted writable is replaced whole by the next build, and
 * saves kept in it would go with it), else /download0/, which the console
 * keeps for the title when the title's param.json gives it room
 * (link-title.sh --download-mb). stat, not access: access is refused to a
 * title for every path. */
const char *ps5_title_data_dir(void)
{
    if (!s_data) {
        struct stat st;
        if (stat("/app0/content.image", &st) == 0) {
            s_data = "/download0/";
            s_data_why = "the content is an image (content.image)";
        } else if (folder_takes_a_file("/app0/")) {
            s_data = "/app0/";
            s_data_why = "the title's folder can be written";
        } else {
            s_data = "/download0/";
            s_data_why = "the title's folder cannot be written";
        }
    }
    return s_data;
}

/* ---- the log -------------------------------------------------------------------- */

static int s_log_file = -1, s_log_in = -1, s_log_piped;
static pthread_t s_log_thread;

static void *log_writer(void *unused)
{
    char buf[16384];
    ssize_t n;
    (void)unused;
    while ((n = read(s_log_in, buf, sizeof buf)) > 0)
        for (ssize_t done = 0; done < n; ) {
            ssize_t w = write(s_log_file, buf + done, (size_t)(n - done));
            if (w <= 0) break;
            done += w;
        }
    close(s_log_in);
    return NULL;
}

void ps5_title_start(const char *name)
{
    char path[256], before[256];
    const char *data = ps5_title_data_dir();
    if (!name || !*name) name = "title";
    snprintf(path, sizeof path, "%s%s.log", data, name);
    snprintf(before, sizeof before, "%s%s.before.log", data, name);
    /* The run before keeps its log: where the data folder is /download0 it
     * can be fetched only while the title runs, so a crashed run's log is
     * read during the next one. */
    (void)rename(path, before);
    /* A title's writes to its folder are slow (a write can take a few hundred
     * milliseconds), and whatever thread wrote a line waited for it: the
     * game's, twice every ten seconds (its frame-rate lines, the Vulkan
     * driver's). Standard output and error go into a pipe instead, which a
     * thread of its own empties into the file. */
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    int p[2];
    if (fd >= 0) chmod(path, 0666);   /* the FTP server is another process: it has to be let in */
    if (fd >= 0 && pipe(p) == 0) {
        pthread_attr_t attr;
        s_log_file = fd;
        s_log_in = p[0];
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, (size_t)256 << 10);
        if (pthread_create(&s_log_thread, &attr, log_writer, NULL) == 0) {
            fflush(stdout), fflush(stderr);
            dup2(p[1], 1), dup2(p[1], 2);
            close(p[1]);
            setvbuf(stderr, NULL, _IONBF, 0);
            setvbuf(stdout, NULL, _IOLBF, 0);
            s_log_piped = 1;
        } else {
            close(p[0]), close(p[1]);
        }
        pthread_attr_destroy(&attr);
    }
    if (!s_log_piped) {                /* no pipe: the file itself, as before */
        if (fd >= 0) close(fd);
        if (freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
    }
    fprintf(stderr, "content %s, data %s: %s; the log %s\n", ps5_title_content_dir(), data, s_data_why ? s_data_why : "",
            s_log_piped ? "is written by a thread of its own" : "is written by whoever says something");
}

/* The log's end: what is in the pipe reaches the file before the title goes. */
static void log_close(void)
{
    if (!s_log_piped) { fflush(NULL); return; }
    s_log_piped = 0;
    fflush(NULL);
    close(1), close(2);                /* the pipe's last writers: the thread reads to its end */
    pthread_join(s_log_thread, NULL);
    close(s_log_file);
}

/* ---- the game's thread ---------------------------------------------------------- */

struct run_args {
    int (*body)(void *);
    void *arg;
    int result;
};

static void *run_body(void *p)
{
    struct run_args *r = (struct run_args *)p;
    r->result = r->body(r->arg);
    return NULL;
}

/* The stack is the title heap's, which is direct memory (the platform
 * layer's malloc): a stack the size of a desktop's is too much for the
 * flexible memory libkernel would take it from. */
int ps5_title_run(int (*body)(void *), void *arg, size_t stack_bytes)
{
    struct run_args r = { body, arg, -1 };
    pthread_attr_t attr;
    pthread_t t;
    stack_bytes = (stack_bytes + 0xFFFF) & ~(size_t)0xFFFF;
    void *stack = aligned_alloc(0x10000, stack_bytes);
    if (!stack) {
        fprintf(stderr, "no %zu MB for the game's stack\n", stack_bytes >> 20);
        return -1;
    }
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, stack, stack_bytes);
    int rc = pthread_create(&t, &attr, run_body, &r);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        fprintf(stderr, "no thread for the game (%d)\n", rc);
        free(stack);
        return -1;
    }
    pthread_join(t, NULL);
    free(stack);
    return r.result;
}

/* ---- the end -------------------------------------------------------------------- */

void ps5_title_exit(int code)
{
    fprintf(stderr, "exit status %d: asking the shell to close the title\n", code);
    log_close();
    (void)sceSystemServiceLoadExec("exit", NULL);
    for (;;) sceKernelUsleep(100000);   /* the shell closes the title when it gets to it */
}

/* What the title's start-up code calls when main returns. */
void catchReturnFromMain(int status) { ps5_title_exit(status); }

/* exit() itself, which the title's link wraps: a process that exits is
 * reported by the console as a crash. */
void __wrap_exit(int code) { ps5_title_exit(code); }

/* pathconf: no module a title loads exports it, so link-title.sh binds the
 * name to this (the C++ library's std::filesystem asks it). */
long ps5_title_pathconf(const char *path, int name)
{
    (void)path;
    if (name == _PC_PATH_MAX) return 1024;
    if (name == _PC_NAME_MAX) return 255;
    errno = EINVAL;
    return -1;
}

#else
typedef int pcrecomp_ps5_title_unused;
#endif /* __PROSPERO__ */
