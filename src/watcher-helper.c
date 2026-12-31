// watcher-helper.c — watchdog launcher for the treeland-debug events watcher.
//
// sudo forks us and stays as our parent. We fork the real watcher
// (stdbuf -> treeland-debug) and then poll getppid(): as soon as sudo dies
// (the shim SIGKILLs it when the selection ends, or the desktop process
// exits), we SIGKILL the watcher and exit ourselves. The watcher runs as
// root, so the desktop process cannot kill it directly; this watchdog is the
// only way to guarantee the watcher never outlives a selection.

#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    pid_t orig_ppid = getppid();
    if (orig_ppid <= 1)
        return 4;

    pid_t kid = fork();
    if (kid < 0)
        return 3;
    if (kid == 0) {
        execvp(argv[1], &argv[1]);
        perror("execvp");
        _exit(5);
    }

    for (;;) {
        if (getppid() != orig_ppid) {
            kill(kid, SIGKILL);
            break;
        }
        if (waitpid(kid, NULL, WNOHANG) == kid)
            break;
        usleep(200000);
    }
    return 0;
}
