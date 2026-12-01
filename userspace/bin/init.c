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
        int have_bash = 0;

        /* Wait for the data partition, but do not hang if it never appears:
         * fall back to the initrd shell so the console stays usable. */
        for (int i = 0; i < 1500; i++) {
            if (shell_file("/bin/bash") || shell_file("/data/bin/bash")) {
                have_bash = 1;
                break;
            }
            nanosleep(&delay, NULL);
        }
        if (have_bash) {
            /* The ports image carries a shadow store, so authenticate first
             * and let login pick the shell. */
            *name = "login";
            return "/bin/login";
        }
        sys_klog("init: /data bash missing, falling back to /bin/hansh\n",
                 sizeof("init: /data bash missing, falling back to /bin/hansh\n") - 1);
        *name = "hansh";
        return "/bin/hansh";
    }

    /* A plain image has no shadow store; start the shell directly. */
    *name = "hansh";
    return "/bin/hansh";
}

int32_t main(void)
{
    int32_t pid, wpid;

    /* Start the compositor from the initrd. The kernel loads /bin from the
     * initrd directly, so this runs before the VFS server or /data is ready;
     * do not gate it on a stat(), which is false until the VFS is up and made
     * init skip the compositor entirely. On a plain image the file is absent
     * and the child just exits. */
    {
        int pfd[2];

        if (pipe(pfd) == 0) {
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
                /* Show the login prompt only after the compositor signals
                 * that its display and socket are up. poll() only bounds a
                 * failed compositor; the normal path returns on the byte. */
                struct pollfd pr = {.fd = pfd[0], .events = POLLIN };
                char c = 0;

                close(pfd[1]);
                if (poll(&pr, 1, 10000) > 0)
                    (void) read(pfd[0], &c, 1);
                close(pfd[0]);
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
            /* This is parent process, note that child process id is pid. */
            sys_wait(-1);
        }
    }
    return 0;
}
