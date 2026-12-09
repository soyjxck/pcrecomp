/*
 * ports/ps5/ps5_title.h - a game on win32hle as a PlayStation 5 homebrew
 * title (payload SDK): the process around the game.
 *
 * What a console title has that a desktop program does not, and what a port's
 * main() calls instead:
 *
 *   - two folders, and no working directory to fall back on: the content
 *     (/app0/, what the title was shipped with and what was put beside it, the
 *     game's own files among them; read only where it is an image or an
 *     installed package) and the data folder for everything the title writes
 *     (the same /app0/ for a title run from a folder under /data/homebrew,
 *     /download0/ where /app0 cannot be written or holds content.image);
 *   - a log nobody reads unless it is a file: standard error goes to
 *     <data>/<name>.log, the run before's kept as <name>.before.log;
 *   - a main thread with a small stack: ps5_title_run puts the game on a
 *     thread of its own with a stack as large as asked, in direct memory;
 *   - an end that is a request to the shell: exit() and a return from main
 *     are reported as a crash, so both come here (the title's link wraps
 *     exit, ports/ps5/link-title.sh).
 *
 * Written from the Drakengard 3 port's PS5 host (ps3recomp,
 * runtime/platform/ps5/ps5_host.c), which runs on consoles.
 */
#ifndef PCRECOMP_PS5_TITLE_H
#define PCRECOMP_PS5_TITLE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* First thing in main: the log (standard error to <data>/<name>.log). */
void ps5_title_start(const char *name);

/* The two folders, each with a trailing slash. */
const char *ps5_title_content_dir(void);
const char *ps5_title_data_dir(void);

/* Runs body(arg) on a thread with a stack of that many bytes and returns
 * what it returned; -1 when there is no such thread to be had. */
int ps5_title_run(int (*body)(void *), void *arg, size_t stack_bytes);

/* Ends the title as the console wants it ended. Does not return. */
void ps5_title_exit(int code) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif

#endif /* PCRECOMP_PS5_TITLE_H */
