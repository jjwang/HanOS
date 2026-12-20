/**-----------------------------------------------------------------------------

 @file    init.c
 @brief   Initialization process for HanOS userspace
 @details
 @verbatim

  This file provides the implementation of the initialization process for the
  HanOS userspace. It includes the main function that continuously starts the
  shell by forking and executing the shell program. bash runs when the image
  carries it; otherwise init starts hansh. The init process is responsible for
  ensuring that the shell is always running and handles the necessary process
  management.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <sys/stat.h>
#include <sysfunc.h>

static bool shell_file(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && !S_ISDIR(st.st_mode);
}

static const char *shell_path(const char **name)
{
    struct timespec delay = { 0, 10 * 1000 * 1000 };

    /* The VFS server may register after init starts. Wait for the initrd
     * namespace before the bash lookup. */
    for (int i = 0; i < 100; i++) {
        if (shell_file("/bin/hansh"))
            break;
        nanosleep(&delay, NULL);
    }

    /* A ports image carries /etc/ports-image in the initrd. Wait for the
     * requested bash until the data partition is mounted, so login can find
     * it. */
    if (shell_file("/etc/ports-image")) {
        /* Give the data partition time to mount so login can find bash there,
         * then authenticate. Do not fall back to a bare shell when bash is
         * late: login picks the shell itself and falls back to /bin/hansh, and
         * a bare /bin/hansh hides the login prompt the console expects. */
        for (int i = 0; i < 1500; i++) {
            if (shell_file("/bin/bash") || shell_file("/data/bin/bash"))
                break;
            nanosleep(&delay, NULL);
        }
        *name = "login";
        return "/bin/login";
    }

    /* A plain image has no shadow store; start the shell directly. */
    *name = "hansh";
    return "/bin/hansh";
}

int32_t main(void)
{
    int32_t pid, wpid;

    /* The compositor links against libwayland-server, libffi and libc from
     * the initrd. On a slow boot the loader resolved the binary but not those
     * libraries, and the compositor died with unresolved symbols. Wait until
     * the VFS exposes them before loading it. A plain image has no ports
     * marker and no compositor, so it skips the library wait. */
    int ports = 0;

    {
        struct timespec wd = { 0, 10 * 1000 * 1000 };

        for (int i = 0; i < 600; i++) {
            if (shell_file("/bin/hansh")) {
                ports = shell_file("/etc/ports-image");
                break;
            }
            nanosleep(&wd, NULL);
        }
        if (ports) {
            for (int i = 0; i < 1500; i++) {
                if (shell_file("/bin/compositor")
                    && shell_file("/lib/libwayland-server.so.0")
                    && shell_file("/lib/libffi.so.8")
                    && shell_file("/lib/libc.so"))
                    break;
                nanosleep(&wd, NULL);
            }
        }
    }

    if (ports) {
        for (;;) {
            int pfd[2];

            if (pipe(pfd) != 0) {
                struct timespec d = { 0, 500 * 1000 * 1000 };

                nanosleep(&d, NULL);
                continue;
            }
            int32_t cpid = sys_fork();

            if (cpid == 0) {
                char fdbuf[16];

                close(pfd[0]);
                snprintf(fdbuf, sizeof(fdbuf), "%d", pfd[1]);
                int lfd = open("/dev/null", O_WRONLY);

                if (lfd >= 0) {
                    dup2(lfd, 1);
                    dup2(lfd, 2);
                    if (lfd > 2)
                        close(lfd);
                }
                char *av[3] = { "/bin/compositor", fdbuf, NULL };

                sys_exec("/bin/compositor", av);
                sys_exit(1);
            } else if (cpid > 0) {
                struct pollfd pr = {.fd = pfd[0], .events = POLLIN };
                char c = 0;

                close(pfd[1]);
                if (poll(&pr, 1, 10000) > 0)
                    (void) read(pfd[0], &c, 1);
                close(pfd[0]);
                sys_wait(cpid);
                struct timespec d = { 0, 200 * 1000 * 1000 };

                nanosleep(&d, NULL);
            } else {
                close(pfd[0]);
                close(pfd[1]);
            }
        }
    }

    /* Loop to start shell program */
    for (;;) {
        const char *name;
        char *argv[2];

        printf("init: starting sh...type \"help\" for command list\n");
        pid = sys_fork();
        if (pid < 0) {
            printf("init: fork failed\n");
            sys_exit(1);
        } else if (pid == 0) {
            /* This is child process */
            const char *path = shell_path(&name);

            argv[0] = (char *) name;
            argv[1] = NULL;
            sys_exec(path, argv);
            printf("init: exec sh failed\n");
            sys_exit(1);
        } else {
            /* Wait for this shell/login child only. sys_wait(-1) waits for every
             * child to exit, and the compositor forked above never exits, so it
             * would block forever and never restart login. */
            sys_wait(pid);
        }
    }
    return 0;
}
