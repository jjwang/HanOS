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
#include <sys/stat.h>
#include <sysfunc.h>

static bool shell_file(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && !S_ISDIR(st.st_mode);
}

static bool comp_ready(int32_t pid)
{
    FILE *f = fopen("/data/.wl-ready", "r");
    char b[32];
    int32_t v = -1;

    if (f == NULL)
        return false;
    if (fgets(b, sizeof(b), f) != NULL)
        v = (int32_t) atoi(b);
    fclose(f);
    return v == pid;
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

    /* On a ports image, start the Wayland compositor once the data partition
     * (and its shared libraries) is mounted, then wait until it reports ready
     * before starting the login shell. Library loading and GPU set-up load the
     * system heavily; starting the shell first drops and delays keystrokes
     * typed at the login prompt. */
    bool comp_started = false;
    int32_t comp_pid = -1;

    if (shell_file("/etc/ports-image")) {
        struct timespec delay = { 0, 10 * 1000 * 1000 };

        for (int i = 0; i < 600; i++) {
            if (shell_file("/data/bin/compositor"))
                break;
            nanosleep(&delay, NULL);
        }
        if (shell_file("/data/bin/compositor")) {
            int32_t cpid = sys_fork();

            if (cpid == 0) {
                char *av[2] = { "/data/bin/compositor", NULL };
                int lfd = open("/data/compositor.log",
                               O_WRONLY | O_CREAT | O_APPEND, 0644);

                /* Keep the console and login prompt clean; compositor
                 * messages go to its log file. */
                if (lfd >= 0) {
                    dup2(lfd, 1);
                    dup2(lfd, 2);
                    if (lfd > 2)
                        close(lfd);
                }
                sys_exec("/data/bin/compositor", av);
                sys_exit(1);
            } else if (cpid > 0) {
                comp_started = true;
                comp_pid = cpid;
            }
        }
    }

    if (comp_started && comp_pid > 0) {
        /* Wait until the compositor confirms it is up before showing the login
         * prompt, so keystrokes do not land during its heavy start-up. */
        struct timespec delay = { 0, 10 * 1000 * 1000 };

        for (int i = 0; i < 1000; i++) {
            if (comp_ready(comp_pid))
                break;
            nanosleep(&delay, NULL);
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
