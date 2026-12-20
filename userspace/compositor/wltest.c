/**
 * @file wltest.c
 * @brief Launcher for multi-client Wayland end-to-end tests.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <errno.h>
#include <poll.h>
#include <sys/wait.h>

static const char *g_client = "/data/bin/wlclient";

static pid_t spawn(const char *role, int frames, int ready_fd)
{
    char count[16];
    char fdbuf[16];

    snprintf(count, sizeof(count), "%d", frames);
    snprintf(fdbuf, sizeof(fdbuf), "%d", ready_fd);
    pid_t p = fork();

    if (p == 0) {
        char *argv[5] = { (char *) g_client, (char *) role, count, NULL, NULL };

        if (ready_fd >= 0) {
            argv[3] = fdbuf;
            argv[4] = NULL;
        }
        execv(g_client, argv);
        if (ready_fd >= 0) {
            ssize_t w = write(ready_fd, "X", 1);

            (void) w;
        }
        _exit(127);
    }
    return p;
}

int main(int argc, char **argv)
{
    int frames_a = (argc > 1) ? atoi(argv[1]) : 400;
    int frames_b = (argc > 2) ? atoi(argv[2]) : 250;
    int p[2];
    char c = 0;
    ssize_t rn = -1;

    if (access("/bin/wlclient", X_OK) == 0)
        g_client = "/bin/wlclient";
    else if (access("/data/bin/wlclient", X_OK) == 0)
        g_client = "/data/bin/wlclient";
    else
        printf("wltest: wlclient missing\n");
    if (pipe(p) != 0) {
        printf("wltest: pipe FAIL\n");
        return 1;
    }

    /* Start A and wait until the compositor has processed its create_surface,
     * so A takes the first window slot regardless of start-up timing. Bound
     * the wait so a failed A does not hang the launcher. */
    pid_t a = spawn("A", frames_a, p[1]);

    close(p[1]);
    struct pollfd pfd = {.fd = p[0], .events = POLLIN };

    int pr = poll(&pfd, 1, 60000);

    if (pr > 0) {
        do {
            rn = read(p[0], &c, 1);
        } while (rn < 0 && errno == EINTR);
    }
    close(p[0]);
    if (rn == 1 && c == 'R')
        ;                       /* A created its surface first */
    else if (rn == 1 && c == 'X')
        printf("wltest: A exec failed\n");
    else if (rn == 1)
        printf("wltest: A failed before ready\n");
    else
        printf("wltest: A ready handshake FAIL (pr=%d rn=%ld)\n", pr,
               (long) rn);

    pid_t b = spawn("B", frames_b, -1);

    printf("wltest: launched A=%d B=%d\n", (int) a, (int) b);
    fflush(stdout);

    int status = 0;

    if (a > 0)
        waitpid(a, &status, 0);
    printf("wltest: A exited status=%d\n", status);
    fflush(stdout);
    if (b > 0)
        waitpid(b, &status, 0);
    printf("wltest: B exited status=%d\n", status);
    printf("wltest: launcher done\n");
    fflush(stdout);
    return 0;
}
