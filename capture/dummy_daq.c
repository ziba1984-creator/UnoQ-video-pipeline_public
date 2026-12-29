/*
 * dummy_daq: stand-in for the cRIO/VeriStand measurement log.
 * Writes 8 synthetic channels at a fixed rate with UTC timestamps on the
 * same clock as the capture programs, so video and data can be aligned.
 *
 *   OUTDIR/channels.csv       ch,name,unit,min,max
 *   OUTDIR/measurements.csv   utc_ns,ch1,...,ch8
 *
 * Samples are placed on an exact UTC grid (like a hardware-timed DAQ); the
 * values are functions of that time. ch8 (flow) steps at every 10 s UTC
 * boundary, which makes video/data alignment easy to check by eye.
 *
 * Builds on Windows (mingw-w64) and Linux (gcc, NI Linux RT cross gcc).
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#endif
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define NCH 8
#define PATH_LEN 1024

static const struct {
    const char *name, *unit;
    double min, max;
} channels[NCH] = {
    { "温度1", "°C", 15, 35 },     { "温度2", "°C", 15, 35 },
    { "圧力", "kPa", 95, 108 },    { "回転数", "rpm", 0, 3500 },
    { "電圧", "V", 23, 25 },       { "電流", "A", 0, 8 },
    { "振動加速度", "m/s²", -4, 4 }, { "流量", "L/min", 0, 30 },
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int64_t utc_now_ns(void)
{
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (int64_t)(t - 116444736000000000ULL) * 100;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#endif
}

static void sleep_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static int make_dir(const char *path)
{
#ifdef _WIN32
    if (CreateDirectoryA(path, NULL) || GetLastError() == ERROR_ALREADY_EXISTS)
        return 0;
#else
    if (mkdir(path, 0755) == 0 || errno == EEXIST)
        return 0;
#endif
    fprintf(stderr, "mkdir %s failed\n", path);
    return -1;
}

/* Deterministic noise in [-1, 1] from sample index and channel. */
static double noise(uint64_t k, unsigned ch)
{
    uint64_t x = k * 0x9E3779B97F4A7C15ULL + ch * 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 31;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 29;
    return (double)(x >> 11) / (double)(1ULL << 52) - 1.0;
}

static void sample(int64_t utc_ns, uint64_t k, double v[NCH])
{
    const double pi2 = 6.283185307179586;
    /* seconds within the hour keeps doubles precise */
    const double t = (double)(utc_ns % 3600000000000LL) / 1e9;
    const double ph = fmod(t, 30.0); /* rpm cycle: 10 s ramp up, 10 s hold, 10 s ramp down */
    const double rpm = ph < 10 ? 300 * ph : ph < 20 ? 3000 : 300 * (30 - ph);

    v[0] = 25 + 5 * sin(pi2 * t / 60) + 0.1 * noise(k, 0);
    v[1] = 25 + 4 * sin(pi2 * (t - 8) / 60) + 0.1 * noise(k, 1);
    v[2] = 101.3 + 3 * sin(pi2 * t / 7) + 0.2 * noise(k, 2);
    v[3] = rpm + 10 * noise(k, 3);
    v[4] = 24 + 0.05 * noise(k, 4);
    v[5] = 1 + 1.5 * rpm / 1000 + 0.05 * noise(k, 5);
    v[6] = 2.5 * sin(pi2 * 13 * t) * rpm / 3000 + 0.3 * noise(k, 6);
    v[7] = 10 + 5 * (double)((utc_ns / 10000000000LL) % 4); /* steps every 10 s (UTC) */
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s -o OUTDIR [-r HZ] [-t SEC]\n"
            "  -o OUTDIR  output directory\n"
            "  -r HZ      sample rate, 1-1000 (default 100)\n"
            "  -t SEC     stop after SEC seconds (default: until Ctrl-C)\n",
            prog);
}

int main(int argc, char **argv)
{
    const char *outdir = NULL;
    unsigned long rate = 100;
    double seconds = 0;
    char path[PATH_LEN];

    for (int i = 1; i < argc; i++) {
        char *end;
        if (!strcmp(argv[i], "-o") && i + 1 < argc) {
            outdir = argv[++i];
        } else if (!strcmp(argv[i], "-r") && i + 1 < argc) {
            rate = strtoul(argv[++i], &end, 10);
            if (*end || rate < 1 || rate > 1000)
                goto bad;
        } else if (!strcmp(argv[i], "-t") && i + 1 < argc) {
            seconds = strtod(argv[++i], &end);
            if (*end || !(seconds > 0))
                goto bad;
        } else {
            goto bad;
        }
    }
    if (!outdir)
        goto bad;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#ifdef _WIN32
    timeBeginPeriod(1);
#endif
    if (make_dir(outdir))
        return 1;

    snprintf(path, sizeof path, "%s/channels.csv", outdir);
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "create %s: %s\n", path, strerror(errno));
        return 1;
    }
    fputs("ch,name,unit,min,max\n", f);
    for (unsigned c = 0; c < NCH; c++)
        fprintf(f, "ch%u,%s,%s,%g,%g\n", c + 1, channels[c].name, channels[c].unit,
                channels[c].min, channels[c].max);
    if (fclose(f)) {
        perror("write channels.csv");
        return 1;
    }

    snprintf(path, sizeof path, "%s/measurements.csv", outdir);
    FILE *m = fopen(path, "wb");
    if (!m) {
        fprintf(stderr, "create %s: %s\n", path, strerror(errno));
        return 1;
    }
    fputs("utc_ns", m);
    for (unsigned c = 0; c < NCH; c++)
        fprintf(m, ",ch%u", c + 1);
    fputc('\n', m);

    const int64_t period = 1000000000LL / (int64_t)rate;
    const int64_t start = utc_now_ns();
    int64_t next = (start / period + 1) * period; /* first grid point after now */
    const int64_t stop = seconds > 0 ? start + (int64_t)(seconds * 1e9) : INT64_MAX;
    unsigned long n = 0;
    int64_t max_late = 0;

    fprintf(stderr, "dummy_daq: %lu Hz, %d channels -> %s\n", rate, NCH, path);
    while (!g_stop && next < stop) {
        int64_t now;
        while ((now = utc_now_ns()) < next && !g_stop)
            sleep_ms((unsigned)((next - now) / 1000000 > 1 ? 1 : 0));
        if (g_stop)
            break;
        if (now - next > max_late)
            max_late = now - next;
        double v[NCH];
        sample(next, (uint64_t)(next / period), v);
        fprintf(m, "%" PRId64, next);
        for (unsigned c = 0; c < NCH; c++)
            fprintf(m, ",%.4f", v[c]);
        fputc('\n', m);
        n++;
        next += period;
    }
    if (fclose(m)) {
        perror("write measurements.csv");
        return 1;
    }
#ifdef _WIN32
    timeEndPeriod(1);
#endif
    fprintf(stderr, "dummy_daq: samples=%lu max_late_ms=%.2f\n", n, max_late / 1e6);
    return 0;
bad:
    usage(argv[0]);
    return 2;
}
