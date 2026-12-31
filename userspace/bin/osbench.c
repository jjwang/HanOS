/**-----------------------------------------------------------------------------

 @file    osbench.c
 @brief   Benchmark OS primitives and print an evaluation report

 @details
 @verbatim

   This file implements the 'osbench' command. It measures syscall latency,
   process creation, IPC, memory allocation and filesystem throughput, then
   prints a tabular report with reference-based scores.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <sysfunc.h>

/* *INDENT-OFF* */
static command_help_t help_msg[] = {
    {"<help> osbench",  "Benchmark OS primitives and print a report."},
};
/* *INDENT-ON* */

#define MAX_ROWS    32
#define MAX_NOTES   8
#define MAX_PATH    256

typedef struct {
    const char *cat;
    const char *name;
    uint64_t value;
    uint64_t reference;
    const char *unit;
    bool higher_better;
    uint32_t score;
} bench_row_t;

typedef struct {
    bench_row_t rows[MAX_ROWS];
    int32_t nrows;
    const char *notes[MAX_NOTES];
    int32_t nnotes;
    bool quick;
    const char *dir;
    char temp_dir[MAX_PATH];
} bench_report_t;

static volatile uint64_t bench_sink;

static const char *const categories[] = {
    "Syscall", "Process", "IPC", "Memory", "Filesystem"
};

static uint64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t) ts.tv_sec * 1000000000ull
        + (uint64_t) ts.tv_nsec;
}

static uint32_t clamp_score(uint64_t score)
{
    if (score > 100)
        return 100;
    return (uint32_t) score;
}

static void report_add(bench_report_t *r, const char *cat, const char *name,
                       uint64_t value, const char *unit, uint64_t reference,
                       bool higher_better)
{
    if (r->nrows >= MAX_ROWS || value == 0)
        return;

    bench_row_t *row = &r->rows[r->nrows++];

    row->cat = cat;
    row->name = name;
    row->value = value;
    row->reference = reference;
    row->unit = unit;
    row->higher_better = higher_better;

    uint64_t score;

    if (higher_better)
        score = value * 100ull / (reference ? reference : 1);
    else
        score = reference * 100ull / value;
    row->score = clamp_score(score);
}

static void report_note(bench_report_t *r, const char *note)
{
    if (r->nnotes < MAX_NOTES)
        r->notes[r->nnotes++] = note;
}

static void bench_syscalls(bench_report_t *r, uint64_t iters)
{
    uint64_t t0, t1;

    bench_sink = 0;
    t0 = now_ns();
    for (uint64_t i = 0; i < iters; i++)
        bench_sink += (uint64_t) getpid();
    t1 = now_ns();
    report_add(r, "Syscall", "getpid", (t1 - t0 + iters / 2) / iters,
               "ns/op", 1500, false);

    bench_sink = 0;
    t0 = now_ns();
    for (uint64_t i = 0; i < iters; i++)
        bench_sink += (uint64_t) getppid();
    t1 = now_ns();
    report_add(r, "Syscall", "getppid", (t1 - t0 + iters / 2) / iters,
               "ns/op", 1500, false);
}

static void bench_process(bench_report_t *r, uint64_t fork_iters,
                          uint64_t exec_iters)
{
    uint64_t t0 = now_ns();
    uint64_t done = 0;

    for (uint64_t i = 0; i < fork_iters; i++) {
        int32_t pid = fork();

        if (pid < 0)
            break;
        if (pid == 0)
            _exit(0);
        int32_t status;

        if (waitpid(pid, &status, 0) != pid)
            break;
        done++;
    }
    uint64_t elapsed = now_ns() - t0;

    if (done > 0)
        report_add(r, "Process", "fork+wait", (elapsed + done * 500) /
                   (done * 1000), "us/op", 2000, false);
    else
        report_note(r, "Process: fork+wait skipped");

    done = 0;
    t0 = now_ns();
    for (uint64_t i = 0; i < exec_iters; i++) {
        int32_t pid = fork();

        if (pid < 0)
            break;
        if (pid == 0) {
            close(STDIN_FILENO);
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            execl("/bin/echo", "echo", "ok", (char *) NULL);
            _exit(127);
        }
        int32_t status;

        if (waitpid(pid, &status, 0) != pid)
            break;
        if (!WIFEXITED(status) || WEXITSTATUS(status) == 127)
            break;
        done++;
    }
    elapsed = now_ns() - t0;

    if (done > 0)
        report_add(r, "Process", "fork+exec+wait", (elapsed + done * 500) /
                   (done * 1000), "us/op", 3000, false);
    else
        report_note(r, "Process: fork+exec+wait skipped");
}

static void bench_ipc(bench_report_t *r, uint64_t rtt_iters,
                      uint64_t stream_bytes)
{
    int32_t fds[2];

    if (pipe(fds) != 0) {
        report_note(r, "IPC: pipe unavailable");
        return;
    }

    char c = 'x';
    uint64_t ok = 0;
    uint64_t t0 = now_ns();

    for (uint64_t i = 0; i < rtt_iters; i++) {
        if (write(fds[1], &c, 1) != 1 || read(fds[0], &c, 1) != 1)
            break;
        ok++;
    }
    uint64_t elapsed = now_ns() - t0;

    if (ok > 0)
        report_add(r, "IPC", "pipe roundtrip", (elapsed + ok / 2) / ok,
                   "ns/op", 50000, false);

    static uint8_t chunk[2048];
    memset(chunk, 0x5a, sizeof(chunk));
    uint64_t total = 0;

    t0 = now_ns();
    while (total < stream_bytes) {
        size_t n = sizeof(chunk);

        if (n > stream_bytes - total)
            n = (size_t) (stream_bytes - total);
        if (write(fds[1], chunk, n) != (ssize_t) n
            || read(fds[0], chunk, n) != (ssize_t) n)
            break;
        total += n;
    }
    elapsed = now_ns() - t0;

    if (total > 0 && elapsed > 0) {
        uint64_t mib = total * 1000000000ull / elapsed / (1024 * 1024);

        report_add(r, "IPC", "pipe stream", mib, "MiB/s", 64, true);
    }

    close(fds[0]);
    close(fds[1]);
}

static void bench_memory(bench_report_t *r, uint64_t iters,
                         uint64_t copy_bytes)
{
    uint64_t t0 = now_ns();

    bench_sink = 0;
    for (uint64_t i = 0; i < iters; i++) {
        uint8_t *p = malloc(64);

        if (p == NULL)
            break;
        p[0] = (uint8_t) i;
        bench_sink += p[0];
        free(p);
    }
    uint64_t elapsed = now_ns() - t0;

    if (elapsed > 0)
        report_add(r, "Memory", "malloc+free", (elapsed + iters / 2) / iters,
                   "ns/op", 200, false);

    uint64_t mapped = 0;

    t0 = now_ns();
    for (uint64_t i = 0; i < iters; i++) {
        void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED)
            break;
        *(volatile uint8_t *) p = (uint8_t) i;
        if (munmap(p, 4096) != 0)
            break;
        mapped++;
    }
    elapsed = now_ns() - t0;

    if (mapped > 0 && elapsed > 0)
        report_add(r, "Memory", "mmap+munmap", (elapsed + mapped / 2) /
                   mapped, "ns/op", 5000, false);
    else
        report_note(r, "Memory: mmap+munmap skipped");

    uint8_t *src = malloc((size_t) copy_bytes);
    uint8_t *dst = malloc((size_t) copy_bytes);

    if (src != NULL && dst != NULL) {
        memset(src, 0x3c, (size_t) copy_bytes);
        memset(dst, 0, (size_t) copy_bytes);
        t0 = now_ns();
        for (int32_t rep = 0; rep < 8; rep++) {
            memcpy(dst, src, (size_t) copy_bytes);
            bench_sink += dst[rep];
        }
        elapsed = now_ns() - t0;
        if (elapsed > 0) {
            uint64_t mib = (uint64_t) copy_bytes * 8 * 1000000000ull /
                elapsed / (1024 * 1024);

            report_add(r, "Memory", "memcpy", mib, "MiB/s", 4000, true);
        }
    }
    free(src);
    free(dst);
}

static ssize_t write_all(int32_t fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);

        if (n <= 0)
            return -1;
        done += (size_t) n;
    }
    return (ssize_t) done;
}

static ssize_t read_all(int32_t fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);

        if (n <= 0)
            break;
        done += (size_t) n;
    }
    return (ssize_t) done;
}

static bool bench_pick_file(const char *preferred, char *dir_out,
                            size_t dir_len, char *path, size_t len)
{
    static const char *const dirs[] = { "/tmp", "/data", "." };
    const char *candidates[4];
    int32_t n = 0;

    if (preferred != NULL)
        candidates[n++] = preferred;
    for (uint32_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        candidates[n++] = dirs[i];

    for (int32_t i = 0; i < n; i++) {
        int32_t used = snprintf(path, len, "%s/.osbench.tmp",
                                candidates[i]);

        if (used <= 0 || (size_t) used >= len)
            continue;
        int32_t fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);

        if (fd >= 0) {
            close(fd);
            snprintf(dir_out, dir_len, "%s", candidates[i]);
            return true;
        }
    }
    return false;
}

static void bench_filesystem(bench_report_t *r, const char *dir,
                             uint64_t iters, uint64_t file_bytes)
{
    char path[MAX_PATH];
    char chosen_dir[MAX_PATH];
    const char *preferred = (strcmp(dir, "auto") == 0) ? NULL : dir;

    if (!bench_pick_file(preferred, chosen_dir, sizeof(chosen_dir), path,
                         sizeof(path))) {
        report_note(r, "Filesystem: no writable temp directory");
        return;
    }
    snprintf(r->temp_dir, sizeof(r->temp_dir), "%s", chosen_dir);

    int32_t fd = open(path, O_WRONLY | O_TRUNC, 0600);

    if (fd >= 0) {
        char init[64];

        memset(init, 'b', sizeof(init));
        (void) write_all(fd, init, sizeof(init));
        close(fd);
    }

    uint64_t t0 = now_ns();
    uint64_t ok = 0;

    for (uint64_t i = 0; i < iters; i++) {
        fd = open(path, O_RDONLY | O_CLOEXEC);

        if (fd < 0)
            break;
        close(fd);
        ok++;
    }
    uint64_t elapsed = now_ns() - t0;

    if (ok > 0)
        report_add(r, "Filesystem", "open+close", (elapsed + ok * 500) /
                   (ok * 1000), "us/op", 150, false);

    ok = 0;
    t0 = now_ns();
    for (uint64_t i = 0; i < iters; i++) {
        struct stat st;

        if (stat(path, &st) != 0)
            break;
        ok++;
    }
    elapsed = now_ns() - t0;

    if (ok > 0)
        report_add(r, "Filesystem", "stat", (elapsed + ok * 500) /
                   (ok * 1000), "us/op", 80, false);

    char create_path[MAX_PATH];
    int32_t n = snprintf(create_path, sizeof(create_path), "%s/.osbench.new",
                         chosen_dir);

    if (n > 0 && (size_t) n < sizeof(create_path)) {
        ok = 0;
        t0 = now_ns();
        for (uint64_t i = 0; i < iters; i++) {
            fd = open(create_path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
            if (fd < 0)
                break;
            close(fd);
            if (unlink(create_path) != 0)
                break;
            ok++;
        }
        elapsed = now_ns() - t0;

        if (ok > 0)
            report_add(r, "Filesystem", "create+unlink",
                       (elapsed + ok * 500) / (ok * 1000), "us/op", 300,
                       false);
    }

    uint8_t *buf = malloc((size_t) file_bytes);

    if (buf != NULL) {
        memset(buf, 0x7e, (size_t) file_bytes);
        t0 = now_ns();
        fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
        uint64_t written = 0;

        if (fd >= 0) {
            ssize_t w = write_all(fd, buf, (size_t) file_bytes);

            if (w > 0)
                written = (uint64_t) w;
            close(fd);
        }
        elapsed = now_ns() - t0;

        if (written > 0 && elapsed > 0) {
            uint64_t mib = written * 1000000000ull / elapsed /
                (1024 * 1024);

            report_add(r, "Filesystem", "write", mib, "MiB/s", 50, true);
        }

        uint64_t read_bytes = 0;

        t0 = now_ns();
        fd = open(path, O_RDONLY);

        if (fd >= 0) {
            ssize_t got = read_all(fd, buf, (size_t) file_bytes);

            if (got > 0)
                read_bytes = (uint64_t) got;
            close(fd);
        }
        elapsed = now_ns() - t0;

        if (read_bytes > 0 && elapsed > 0) {
            uint64_t mib = read_bytes * 1000000000ull / elapsed /
                (1024 * 1024);

            report_add(r, "Filesystem", "read", mib, "MiB/s", 50, true);
        }
        free(buf);
    }

    unlink(path);
}

static void bench_readdir(bench_report_t *r, uint64_t loops)
{
    uint64_t entries = 0;
    uint64_t t0 = now_ns();
    uint64_t ok = 0;

    for (uint64_t i = 0; i < loops; i++) {
        DIR *d = opendir("/bin");

        if (d == NULL)
            break;
        struct dirent *de;

        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") != 0
                && strcmp(de->d_name, "..") != 0)
                entries++;
        }
        closedir(d);
        ok++;
    }
    uint64_t elapsed = now_ns() - t0;

    if (ok > 0 && entries > 0 && elapsed > 0) {
        uint64_t rate = entries * 1000000000ull / elapsed;

        report_add(r, "Filesystem", "readdir", rate, "entries/s", 50000,
                   true);
    } else {
        report_note(r, "Filesystem: readdir skipped");
    }
}

static uint32_t category_score(const bench_report_t *r, const char *cat)
{
    uint64_t sum = 0;
    uint32_t count = 0;

    for (int32_t i = 0; i < r->nrows; i++) {
        if (strcmp(r->rows[i].cat, cat) == 0) {
            sum += r->rows[i].score;
            count++;
        }
    }
    return count ? (uint32_t) (sum / count) : 0;
}

static char grade_for(uint32_t score)
{
    if (score >= 85)
        return 'A';
    if (score >= 70)
        return 'B';
    if (score >= 55)
        return 'C';
    if (score >= 40)
        return 'D';
    return 'F';
}

static void print_report(FILE *f, const bench_report_t *r)
{
    char date[64] = "unknown";
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);

    if (tm != NULL)
        strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", tm);

    fprintf(f, "OSBench evaluation report\n");
    fprintf(f, "OS: HanOS (%s)\n",
#if defined(__x86_64__)
            "x86_64"
#else
            "unknown"
#endif
        );
    fprintf(f, "Date: %s\n", date);
    fprintf(f, "Mode: %s   Temp dir: %s\n\n",
            r->quick ? "quick" : "standard",
            r->temp_dir[0] != '\0' ? r->temp_dir : r->dir);
    fprintf(f, "%-11s %-18s %14s %-11s %10s %6s\n",
            "Category", "Benchmark", "Result", "Unit", "Reference",
            "Score");
    fprintf(f, "%-11s %-18s %14s %-11s %10s %6s\n",
            "-----------", "------------------", "--------------",
            "-----------", "----------", "------");

    for (int32_t i = 0; i < r->nrows; i++) {
        const bench_row_t *row = &r->rows[i];

        fprintf(f, "%-11s %-18s %14lu %-11s %10lu %6u\n",
                row->cat, row->name, (unsigned long) row->value, row->unit,
                (unsigned long) row->reference, (unsigned) row->score);
    }

    fprintf(f, "\nCategory evaluation\n");
    uint32_t total = 0;
    uint32_t cats = 0;

    for (uint32_t i = 0; i < sizeof(categories) / sizeof(categories[0]); i++) {
        uint32_t score = category_score(r, categories[i]);

        if (score == 0)
            continue;
        fprintf(f, "  %-12s %3u / 100\n", categories[i], (unsigned) score);
        total += score;
        cats++;
    }

    uint32_t overall = cats ? total / cats : 0;

    fprintf(f, "\nOverall score: %u / 100 (%c)\n",
            (unsigned) overall, grade_for(overall));

    if (r->nnotes > 0) {
        fprintf(f, "\nNotes\n");
        for (int32_t i = 0; i < r->nnotes; i++)
            fprintf(f, "  - %s\n", r->notes[i]);
    }
    fprintf(f, "\nScores are capped at 100 against fixed reference values.\n");
}

static void usage(const char *prog)
{
    printf("Usage: %s [options]\n", prog);
    printf("  -q, --quick          short run for smoke tests\n");
    printf("  -o, --output FILE    also write the report to FILE\n");
    printf("  -d, --dir PATH       temp directory for file tests\n");
    printf("  -h, --help           show this help\n");
}

int32_t main(int32_t argc, char *argv[])
{
    bench_report_t rep;

    memset(&rep, 0, sizeof(rep));
    rep.dir = "auto";

    const char *output = NULL;

    for (int32_t i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-q") == 0
            || strcmp(argv[i], "--quick") == 0) {
            rep.quick = true;
        } else if ((strcmp(argv[i], "-o") == 0
                    || strcmp(argv[i], "--output") == 0)
                   && i + 1 < argc) {
            output = argv[++i];
        } else if ((strcmp(argv[i], "-d") == 0
                    || strcmp(argv[i], "--dir") == 0)
                   && i + 1 < argc) {
            rep.dir = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0
                   || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "osbench: unknown option '%s'\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    FILE *report = NULL;

    if (output != NULL) {
        report = fopen(output, "w");
        if (report == NULL) {
            fprintf(stderr, "osbench: cannot write '%s'\n", output);
            return 1;
        }
    }

    uint64_t sys_iters = rep.quick ? 20000 : 200000;
    uint64_t mem_iters = rep.quick ? 20000 : 200000;
    uint64_t fork_iters = rep.quick ? 20 : 100;
    uint64_t exec_iters = rep.quick ? 5 : 20;
    uint64_t pipe_rtt = rep.quick ? 500 : 3000;
    uint64_t stream_bytes = rep.quick ? 256 * 1024 : 2 * 1024 * 1024;
    uint64_t fs_iters = rep.quick ? 100 : 500;
    uint64_t file_bytes = rep.quick ? 256 * 1024 : 2 * 1024 * 1024;
    uint64_t copy_bytes = rep.quick ? 512 * 1024 : 4 * 1024 * 1024;
    uint64_t dir_loops = rep.quick ? 20 : 100;

    printf("Running OSBench (%s)...\n", rep.quick ? "quick" : "standard");
    fflush(stdout);

    bench_syscalls(&rep, sys_iters);
    bench_process(&rep, fork_iters, exec_iters);
    bench_ipc(&rep, pipe_rtt, stream_bytes);
    bench_memory(&rep, mem_iters, copy_bytes);
    bench_filesystem(&rep, rep.dir, fs_iters, file_bytes);
    bench_readdir(&rep, dir_loops);

    print_report(stdout, &rep);
    if (report != NULL) {
        print_report(report, &rep);
        if (fclose(report) != 0) {
            fprintf(stderr, "osbench: report write failed\n");
            return 1;
        }
        printf("\nReport saved to %s\n", output);
    }
    return 0;
}
