/* iobench.c -- CS430 CURE Project, Phase 2
 *
 * Measures how fast four file I/O methods copy one file to another:
 *
 *   unbuf     read() / write()            one system call per chunk
 *   buf       fread() / fwrite()          stdio library buffers the calls
 *   mmap      mmap() both files + memcpy  file pages mapped into memory
 *   sendfile  sendfile()                  kernel copies, no user-space buffer
 *
 * Every method copies the same source file. Each method gets one warm-up
 * run (not recorded), then N timed trials. The median time is reported.
 *
 * Usage:
 *   ./iobench [-s file_MB] [-b buf_bytes] [-t trials] [-m methods]
 *             [-o results.csv] [-c] [-f]
 *
 *   -s  size of the test file in MB              (default 100)
 *   -b  chunk size for unbuf and buf, in bytes   (default 4096)
 *   -t  timed trials per method                  (default 5)
 *   -m  comma list of methods to run             (default all four)
 *   -o  append one CSV row per trial to this file
 *   -c  cold cache: drop the page cache before every trial (needs sudo)
 *   -f  fsync the copy inside the timing, so data really reaches the disk
 *
 * Example (live demo):  ./iobench -s 100
 *
 * Build:  gcc -O2 -Wall -Wextra -o iobench iobench.c
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/stat.h>

#define SRC_PATH "bench_tmp/source.dat"
#define DST_PATH "bench_tmp/copy.dat"
#define MAXTRIALS 100

static size_t buf_bytes = 4096;   /* chunk size for unbuf and buf */
static int    do_fsync  = 0;      /* -f */

static void die(const char *msg)
{
    perror(msg);
    exit(1);
}

/* Wall-clock time in seconds. CLOCK_MONOTONIC never jumps backwards,
 * so it is the right clock for measuring elapsed time. */
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ */
/* Test file setup and checks                                          */
/* ------------------------------------------------------------------ */

/* Write a source file of the given size, filled with a byte pattern */
static void make_source(off_t bytes)
{
    size_t chunk = 1 << 20;            /* write it 1 MB at a time */
    char *b = malloc(chunk);
    if (!b) die("malloc");
    for (size_t i = 0; i < chunk; i++)
        b[i] = (char)(i * 31 + 7);

    int fd = open(SRC_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) die("open source");

    off_t left = bytes;
    while (left > 0) {
        size_t n = left < (off_t)chunk ? (size_t)left : chunk;
        if (write(fd, b, n) != (ssize_t)n) die("write source");
        left -= n;
    }
    fsync(fd);
    close(fd);
    free(b);
}

/* 1 if the copy matches the source byte for byte */
static int same_files(void)
{
    int a = open(SRC_PATH, O_RDONLY), b = open(DST_PATH, O_RDONLY);
    if (a < 0 || b < 0) die("open for verify");

    char x[65536], y[65536];
    ssize_t n, m;
    int ok = 1;
    do {
        n = read(a, x, sizeof x);
        m = read(b, y, sizeof y);
        if (n != m || (n > 0 && memcmp(x, y, n) != 0)) { ok = 0; break; }
    } while (n > 0);

    close(a);
    close(b);
    return ok;
}

/* Cold cache: flush dirty pages, then tell the kernel to drop the page
 * cache, so the next read really comes from the disk. Needs root. */
static int drop_caches(void)
{
    sync();
    int fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
    if (fd < 0) return -1;
    int ok = write(fd, "3", 1) == 1;
    close(fd);
    return ok ? 0 : -1;
}

static void finish_dst(int out)
{
    if (do_fsync && fsync(out) < 0) die("fsync");
    close(out);
}

/* ------------------------------------------------------------------ */
/* The four copy methods                                               */
/* ------------------------------------------------------------------ */

/* 1. Unbuffered: every read() and write() is a system call */
static void copy_unbuf(void)
{
    int in  = open(SRC_PATH, O_RDONLY);
    int out = open(DST_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (in < 0 || out < 0) die("open (unbuf)");

    char *b = malloc(buf_bytes);
    if (!b) die("malloc");

    ssize_t n;
    while ((n = read(in, b, buf_bytes)) > 0) {
        ssize_t done = 0;
        while (done < n) {               /* write() may write less */
            ssize_t w = write(out, b + done, n - done);
            if (w < 0) die("write (unbuf)");
            done += w;
        }
    }
    if (n < 0) die("read (unbuf)");

    free(b);
    close(in);
    finish_dst(out);
}

/* 2. Buffered: fread()/fwrite() go through stdio's own buffer, so many
 *    small calls turn into fewer, larger system calls. */
static void copy_buf(void)
{
    FILE *in  = fopen(SRC_PATH, "rb");
    FILE *out = fopen(DST_PATH, "wb");
    if (!in || !out) die("fopen (buf)");

    char *b = malloc(buf_bytes);
    if (!b) die("malloc");

    size_t n;
    while ((n = fread(b, 1, buf_bytes, in)) > 0)
        if (fwrite(b, 1, n, out) != n) die("fwrite (buf)");
    if (ferror(in)) die("fread (buf)");

    free(b);
    fclose(in);
    if (fflush(out) != 0) die("fflush");
    if (do_fsync && fsync(fileno(out)) < 0) die("fsync");
    fclose(out);
}

/* 3. Memory-mapped: map both files into memory and copy with memcpy.
 *    No read()/write() calls; the kernel moves pages on page faults. */
static void copy_mmap(void)
{
    int in  = open(SRC_PATH, O_RDONLY);
    int out = open(DST_PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (in < 0 || out < 0) die("open (mmap)");

    struct stat st;
    if (fstat(in, &st) < 0) die("fstat");
    size_t size = st.st_size;

    if (size > 0) {
        if (ftruncate(out, size) < 0) die("ftruncate");  /* make room */

        void *src = mmap(NULL, size, PROT_READ, MAP_PRIVATE, in, 0);
        void *dst = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, out, 0);
        if (src == MAP_FAILED || dst == MAP_FAILED) die("mmap");

        memcpy(dst, src, size);

        if (do_fsync && msync(dst, size, MS_SYNC) < 0) die("msync");
        munmap(src, size);
        munmap(dst, size);
    }
    close(in);
    finish_dst(out);
}

/* 4. Zero-copy: sendfile() moves the data inside the kernel, from one
 *    file to the other, without copying it into user space at all. */
static void copy_sendfile(void)
{
    int in  = open(SRC_PATH, O_RDONLY);
    int out = open(DST_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (in < 0 || out < 0) die("open (sendfile)");

    struct stat st;
    if (fstat(in, &st) < 0) die("fstat");

    off_t offset = 0;
    off_t left = st.st_size;
    while (left > 0) {                    /* may copy less than asked */
        ssize_t n = sendfile(out, in, &offset, left);
        if (n <= 0) die("sendfile");
        left -= n;
    }
    close(in);
    finish_dst(out);
}

/* ------------------------------------------------------------------ */
/* Running and reporting                                               */
/* ------------------------------------------------------------------ */

struct method {
    const char *name;
    void (*run)(void);
    int uses_buf;          /* does the chunk size matter for it? */
};

static struct method methods[] = {
    {"unbuf",    copy_unbuf,    1},
    {"buf",      copy_buf,      1},
    {"mmap",     copy_mmap,     0},
    {"sendfile", copy_sendfile, 0},
};
#define NMETHODS (int)(sizeof methods / sizeof methods[0])

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* Is name in the comma list? (NULL list = every method) */
static int wanted(const char *list, const char *name)
{
    if (list == NULL) return 1;
    size_t len = strlen(name);
    for (const char *p = list; (p = strstr(p, name)) != NULL; p += len)
        if ((p == list || p[-1] == ',') && (p[len] == ',' || p[len] == '\0'))
            return 1;
    return 0;
}

int main(int argc, char *argv[])
{
    double size_mb = 100;
    int trials = 5, cold = 0, opt;
    const char *csv_path = NULL, *only = NULL;

    while ((opt = getopt(argc, argv, "s:b:t:m:o:cf")) != -1) {
        switch (opt) {
        case 's': size_mb   = atof(optarg); break;
        case 'b': buf_bytes = strtoul(optarg, NULL, 10); break;
        case 't': trials    = atoi(optarg); break;
        case 'm': only      = optarg; break;
        case 'o': csv_path  = optarg; break;
        case 'c': cold      = 1; break;
        case 'f': do_fsync  = 1; break;
        default:
            fprintf(stderr, "usage: %s [-s MB] [-b bytes] [-t trials] "
                            "[-m unbuf,buf,mmap,sendfile] [-o file.csv] [-c] [-f]\n",
                    argv[0]);
            return 1;
        }
    }
    if (size_mb <= 0 || buf_bytes == 0 || trials < 1 || trials > MAXTRIALS) {
        fprintf(stderr, "iobench: bad -s, -b or -t value\n");
        return 1;
    }

    off_t bytes = (off_t)(size_mb * 1024 * 1024);
    mkdir("bench_tmp", 0755);
    make_source(bytes);

    if (cold && drop_caches() < 0) {
        fprintf(stderr, "iobench: -c needs root (run with sudo); "
                        "continuing with a warm cache\n");
        cold = 0;
    }

    /* CSV: write the header only if the file is new or empty */
    FILE *csv = NULL;
    if (csv_path) {
        csv = fopen(csv_path, "a");
        if (!csv) die("open csv");
        fseek(csv, 0, SEEK_END);
        if (ftell(csv) == 0)
            fprintf(csv, "method,file_mb,buf_bytes,cache,fsync,trial,seconds,mb_per_s\n");
    }

    printf("File %.0f MB | chunk %zu B | %d trials | %s cache%s\n",
           size_mb, buf_bytes, trials, cold ? "cold" : "warm",
           do_fsync ? " | fsync" : "");
    printf("%-9s %12s %12s %12s %10s\n",
           "method", "median (s)", "min (s)", "max (s)", "MB/s");

    for (int m = 0; m < NMETHODS; m++) {
        if (!wanted(only, methods[m].name))
            continue;

        double t[MAXTRIALS];

        methods[m].run();                       /* warm-up, not recorded */
        if (!same_files()) {
            fprintf(stderr, "iobench: %s produced a wrong copy\n",
                    methods[m].name);
            return 1;
        }

        for (int i = 0; i < trials; i++) {
            unlink(DST_PATH);                   /* every trial starts fresh */
            if (cold) drop_caches();

            double start = now();
            methods[m].run();
            t[i] = now() - start;

            if (csv)
                fprintf(csv, "%s,%.0f,%zu,%s,%d,%d,%.6f,%.1f\n",
                        methods[m].name, size_mb,
                        methods[m].uses_buf ? buf_bytes : 0,
                        cold ? "cold" : "warm", do_fsync,
                        i + 1, t[i], size_mb / t[i]);
        }

        qsort(t, trials, sizeof t[0], cmp_double);
        double med = (trials % 2) ? t[trials / 2]
                                  : (t[trials / 2 - 1] + t[trials / 2]) / 2;
        printf("%-9s %12.4f %12.4f %12.4f %10.1f\n",
               methods[m].name, med, t[0], t[trials - 1], size_mb / med);
        fflush(stdout);
    }

    if (csv) fclose(csv);
    unlink(DST_PATH);
    unlink(SRC_PATH);
    rmdir("bench_tmp");
    return 0;
}
