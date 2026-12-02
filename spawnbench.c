/* spawnbench.c -- CS430 CURE Project, Phase 2
 *
 * Measures how long it takes to start a new program three ways:
 *
 *   fork     fork() + execv()     child gets a copy-on-write copy of the parent
 *   vfork    vfork() + execv()    child borrows the parent's memory; parent
 *                                 is paused until the child calls exec
 *   spawn    posix_spawn()        one library call that does both steps
 *
 * Each "spawn" starts /bin/true (a program that does nothing and exits 0)
 * and waits for it, so the time measured is the cost of creating and
 * starting a process, not of the program's work.
 *
 * The parent can first allocate and touch a block of memory (-m). A bigger
 * parent makes fork() slower because the kernel must copy its page tables;
 * vfork() and posix_spawn() should barely change. That is the experiment.
 *
 * Usage:
 *   ./spawnbench [-n spawns] [-m parent_MB] [-t trials] [-o results.csv]
 *
 *   -n  processes started per trial    (default 1000)
 *   -m  extra parent memory in MB      (default 0)
 *   -t  timed trials per method        (default 5)
 *   -o  append one CSV row per trial to this file
 *
 * Example (live demo):  ./spawnbench -n 1000 -m 256
 *
 * Build:  gcc -O2 -Wall -Wextra -o spawnbench spawnbench.c
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <spawn.h>
#include <sys/wait.h>

#define CHILD_PATH "/bin/true"
#define MAXTRIALS 100

extern char **environ;
static char *child_argv[] = {"true", NULL};

static void die(const char *msg)
{
    perror(msg);
    exit(1);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* Wait for one child; it must have exited with status 0 */
static void reap(pid_t pid)
{
    int status;
    if (waitpid(pid, &status, 0) < 0) die("waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "spawnbench: child failed (could not exec %s?)\n",
                CHILD_PATH);
        exit(1);
    }
}

/* ------------------------------------------------------------------ */
/* The three ways to start a process                                   */
/* ------------------------------------------------------------------ */

static void spawn_fork(void)
{
    pid_t pid = fork();
    if (pid < 0) die("fork");
    if (pid == 0) {
        execv(CHILD_PATH, child_argv);
        _exit(127);                    /* only reached if exec failed */
    }
    reap(pid);
}

static void spawn_vfork(void)
{
    /* After vfork() the child shares the parent's memory, so it may only
     * call exec or _exit. It must not return or change variables. */
    pid_t pid = vfork();
    if (pid < 0) die("vfork");
    if (pid == 0) {
        execv(CHILD_PATH, child_argv);
        _exit(127);
    }
    reap(pid);
}

static void spawn_posix(void)
{
    pid_t pid;
    int err = posix_spawn(&pid, CHILD_PATH, NULL, NULL, child_argv, environ);
    if (err != 0) {
        fprintf(stderr, "posix_spawn: %s\n", strerror(err));
        exit(1);
    }
    reap(pid);
}

struct method {
    const char *name;
    void (*run)(void);
};

static struct method methods[] = {
    {"fork",  spawn_fork},
    {"vfork", spawn_vfork},
    {"spawn", spawn_posix},
};
#define NMETHODS (int)(sizeof methods / sizeof methods[0])

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char *argv[])
{
    int n = 1000, trials = 5, opt;
    double parent_mb = 0;
    const char *csv_path = NULL;

    while ((opt = getopt(argc, argv, "n:m:t:o:")) != -1) {
        switch (opt) {
        case 'n': n         = atoi(optarg); break;
        case 'm': parent_mb = atof(optarg); break;
        case 't': trials    = atoi(optarg); break;
        case 'o': csv_path  = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-n spawns] [-m parent_MB] "
                            "[-t trials] [-o file.csv]\n", argv[0]);
            return 1;
        }
    }
    if (n < 1 || trials < 1 || trials > MAXTRIALS || parent_mb < 0) {
        fprintf(stderr, "spawnbench: bad -n, -m or -t value\n");
        return 1;
    }

    /* Grow the parent. Writing one byte per 4 KB page makes the kernel
     * really allocate every page, so fork() has page tables to copy. */
    size_t extra = (size_t)(parent_mb * 1024 * 1024);
    char *ballast = NULL;
    if (extra > 0) {
        ballast = malloc(extra);
        if (!ballast) die("malloc");
        for (size_t i = 0; i < extra; i += 4096)
            ballast[i] = 1;
    }

    FILE *csv = NULL;
    if (csv_path) {
        csv = fopen(csv_path, "a");
        if (!csv) die("open csv");
        fseek(csv, 0, SEEK_END);
        if (ftell(csv) == 0)
            fprintf(csv, "method,parent_mb,spawns,trial,seconds,us_per_spawn\n");
        fflush(csv);       /* empty the buffer so children don't repeat it */
    }

    printf("Parent +%.0f MB | %d spawns per trial | %d trials | child %s\n",
           parent_mb, n, trials, CHILD_PATH);
    printf("%-6s %16s %14s %14s\n",
           "method", "median (us/spawn)", "min", "max");
    fflush(stdout);        /* same reason: fork copies unflushed output */

    for (int m = 0; m < NMETHODS; m++) {
        double t[MAXTRIALS];

        for (int i = 0; i < 20; i++)       /* warm-up, not recorded */
            methods[m].run();

        for (int i = 0; i < trials; i++) {
            double start = now();
            for (int k = 0; k < n; k++)
                methods[m].run();
            double secs = now() - start;
            t[i] = secs / n * 1e6;          /* microseconds per spawn */

            if (csv) {
                fprintf(csv, "%s,%.0f,%d,%d,%.6f,%.2f\n",
                        methods[m].name, parent_mb, n, i + 1, secs, t[i]);
                fflush(csv);
            }
        }

        qsort(t, trials, sizeof t[0], cmp_double);
        double med = (trials % 2) ? t[trials / 2]
                                  : (t[trials / 2 - 1] + t[trials / 2]) / 2;
        printf("%-6s %16.1f %14.1f %14.1f\n",
               methods[m].name, med, t[0], t[trials - 1]);
        fflush(stdout);
    }

    if (csv) fclose(csv);
    free(ballast);
    return 0;
}
