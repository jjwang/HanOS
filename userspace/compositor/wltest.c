#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/wait.h>

#define CLIENT "/data/bin/wlclient"

static pid_t spawn(const char *role, int frames, int ready_fd)
{
    char count[16];
    char fdbuf[16];

    snprintf(count, sizeof(count), "%d", frames);
    snprintf(fdbuf, sizeof(fdbuf), "%d", ready_fd);
    pid_t p = fork();

    if (p == 0) {
        char *argv[5] = { (char *) CLIENT, (char *) role, count, NULL, NULL };

        if (ready_fd >= 0) {
            argv[3] = fdbuf;
            argv[4] = NULL;
        }
        execv(CLIENT, argv);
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

    if (pipe(p) != 0) {
        printf("wltest: pipe FAIL\n");
        return 1;
    }

    /* Start A and wait until the compositor has processed its create_surface,
     * so A takes the first window slot regardless of start-up timing. */
    pid_t a = spawn("A", frames_a, p[1]);

    close(p[1]);
    if (read(p[0], &c, 1) != 1)
        printf("wltest: A ready handshake FAIL\n");
    close(p[0]);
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
