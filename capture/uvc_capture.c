/*
 * uvc_capture: capture YUY2 frames from a UVC camera via V4L2 and store one
 * raw file per frame. For testing with a single camera, the same frame can be
 * stored as several virtual cameras (cam0, cam1, ...).
 *
 * Output layout (shared with uvc_capture_win):
 *   OUTDIR/capture_info.txt
 *   OUTDIR/camN/index.csv   frame,sequence,cam_ts_ns,utc_ns,arrival_utc_ns,slot,file
 *   OUTDIR/camN/YYYYMMDDTHHMMSS.ffffffZ_NNNNNNNN.yuy2   packed YUYV, width*2 bytes per row
 *
 * utc_ns is the camera timestamp converted to UTC; the file name carries it.
 * With -s FPS, only the first frame of each UTC-anchored 1/FPS slot is kept.
 */
#define _GNU_SOURCE
#include "capture_common.h"
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BUFFER_COUNT 6
#define MAX_CAMS 4
#define POLL_TIMEOUT_MS 2000

struct buffer {
    void *start;
    size_t length;
};

struct options {
    const char *device;
    const char *outdir;
    unsigned width;
    unsigned height;
    unsigned fps;
    unsigned out_fps;
    unsigned cams;
    unsigned long max_frames;
    double max_seconds;
    int keep_exposure_priority;
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r == -1 && errno == EINTR && !g_stop);
    return r;
}

static int64_t now_ns(clockid_t clk)
{
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* CLOCK_REALTIME - CLOCK_MONOTONIC, sampled with the tightest bracket. */
static int64_t mono_to_utc_offset(void)
{
    int64_t best = INT64_MAX, off = 0;
    for (int i = 0; i < 8; i++) {
        const int64_t a = now_ns(CLOCK_MONOTONIC);
        const int64_t r = now_ns(CLOCK_REALTIME);
        const int64_t b = now_ns(CLOCK_MONOTONIC);
        if (b - a < best) {
            best = b - a;
            off = r - (a + (b - a) / 2);
        }
    }
    return off;
}

static int write_all(int fd, const unsigned char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int parse_uint(const char *s, unsigned long min, unsigned long max, unsigned long *out)
{
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || end == s || *end || s[0] == '-' || v < min || v > max)
        return -1;
    *out = v;
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s -o OUTDIR [options]\n"
            "  -d DEV     V4L2 device (default /dev/video0)\n"
            "  -o OUTDIR  output directory (must not contain a previous capture)\n"
            "  -W WIDTH   width  (default 640)\n"
            "  -H HEIGHT  height (default 480)\n"
            "  -r FPS     frame rate (default 30)\n"
            "  -s FPS     keep one frame per UTC-anchored 1/FPS slot (default: keep all)\n"
            "  -c CAMS    store each frame as CAMS virtual cameras, 1-%d (default 1)\n"
            "  -n FRAMES  stop after FRAMES frames (default: unlimited)\n"
            "  -t SEC     stop after SEC seconds (default: unlimited)\n"
            "  -P         keep camera's exposure_auto_priority (may lower fps)\n"
            "Stop with Ctrl-C if neither -n nor -t is given.\n",
            prog, MAX_CAMS);
}

static int parse_options(int argc, char **argv, struct options *o)
{
    unsigned long v;
    int c;

    *o = (struct options){ .device = "/dev/video0", .width = 640, .height = 480,
                           .fps = 30, .cams = 1 };
    while ((c = getopt(argc, argv, "d:o:W:H:r:s:c:n:t:Ph")) != -1) {
        switch (c) {
        case 'd': o->device = optarg; break;
        case 'o': o->outdir = optarg; break;
        case 'W': if (parse_uint(optarg, 16, 8192, &v)) goto bad; o->width = (unsigned)v; break;
        case 'H': if (parse_uint(optarg, 16, 8192, &v)) goto bad; o->height = (unsigned)v; break;
        case 'r': if (parse_uint(optarg, 1, 240, &v)) goto bad; o->fps = (unsigned)v; break;
        case 's': if (parse_uint(optarg, 1, 240, &v)) goto bad; o->out_fps = (unsigned)v; break;
        case 'c': if (parse_uint(optarg, 1, MAX_CAMS, &v)) goto bad; o->cams = (unsigned)v; break;
        case 'n': if (parse_uint(optarg, 1, ULONG_MAX, &v)) goto bad; o->max_frames = v; break;
        case 't': {
            char *end;
            errno = 0;
            o->max_seconds = strtod(optarg, &end);
            if (errno || end == optarg || *end || !(o->max_seconds > 0))
                goto bad;
            break;
        }
        case 'P': o->keep_exposure_priority = 1; break;
        case 'h': usage(argv[0]); exit(0);
        default: goto bad;
        }
    }
    if (!o->outdir || optind != argc)
        goto bad;
    if (o->width % 2) {
        fprintf(stderr, "width must be even for YUYV\n");
        return -1;
    }
    return 0;
bad:
    usage(argv[0]);
    return -1;
}

static int make_dir(const char *path)
{
    if (mkdir(path, 0755) == 0 || errno == EEXIST)
        return 0;
    fprintf(stderr, "mkdir %s: %s\n", path, strerror(errno));
    return -1;
}

int main(int argc, char **argv)
{
    struct options opt;
    struct buffer bufs[BUFFER_COUNT] = { 0 };
    FILE *index[MAX_CAMS] = { 0 };
    unsigned nbufs = 0;
    int fd = -1, streaming = 0, rc = 1;
    char path[PATH_MAX];

    if (parse_options(argc, argv, &opt))
        return 2;

    struct sigaction sa = { .sa_handler = on_signal };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    fd = open(opt.device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", opt.device, strerror(errno));
        return 1;
    }

    struct v4l2_capability cap = { 0 };
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == -1) {
        perror("VIDIOC_QUERYCAP");
        goto out;
    }
    uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "%s: not a streaming video capture device\n", opt.device);
        goto out;
    }

    struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    fmt.fmt.pix.width = opt.width;
    fmt.fmt.pix.height = opt.height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(fd, VIDIOC_S_FMT, &fmt) == -1) {
        perror("VIDIOC_S_FMT");
        goto out;
    }
    if (fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV || fmt.fmt.pix.width != opt.width ||
        fmt.fmt.pix.height != opt.height) {
        fprintf(stderr, "camera does not support YUYV %ux%u (got %ux%u)\n", opt.width,
                opt.height, fmt.fmt.pix.width, fmt.fmt.pix.height);
        goto out;
    }
    const size_t row_bytes = (size_t)opt.width * 2;
    const size_t stride = fmt.fmt.pix.bytesperline ? fmt.fmt.pix.bytesperline : row_bytes;
    const size_t frame_bytes = row_bytes * opt.height;
    if (stride < row_bytes) {
        fprintf(stderr, "invalid bytesperline %zu\n", stride);
        goto out;
    }

    struct v4l2_streamparm parm = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = opt.fps;
    if (xioctl(fd, VIDIOC_S_PARM, &parm) == -1)
        perror("warning: VIDIOC_S_PARM");
    double actual_fps = 0;
    if (parm.parm.capture.timeperframe.numerator)
        actual_fps = (double)parm.parm.capture.timeperframe.denominator /
                     parm.parm.capture.timeperframe.numerator;

    /* Auto exposure may lengthen exposure and drop the frame rate unless this is 0. */
    if (!opt.keep_exposure_priority) {
        struct v4l2_control ctl = { .id = V4L2_CID_EXPOSURE_AUTO_PRIORITY, .value = 0 };
        if (xioctl(fd, VIDIOC_S_CTRL, &ctl) == -1)
            fprintf(stderr, "note: exposure_auto_priority not changed: %s\n", strerror(errno));
    }

    if (make_dir(opt.outdir))
        goto out;
    snprintf(path, sizeof path, "%s/capture_info.txt", opt.outdir);
    FILE *info = fopen(path, "wx");
    if (!info) {
        fprintf(stderr, "create %s: %s\n", path, strerror(errno));
        goto out;
    }
    const int64_t utc_offset = mono_to_utc_offset();
    fprintf(info,
            "device=%s\ncard=%s\nformat=YUYV\nwidth=%u\nheight=%u\nbytes_per_line=%zu\n"
            "bytes_per_frame=%zu\nrequested_fps=%u\ndriver_fps=%.3f\noutput_fps=%u\ncameras=%u\n"
            "duplicated_from_single_camera=%s\nbackend=V4L2\n"
            "timestamp_clock=CLOCK_MONOTONIC\nutc_offset_ns=%" PRId64 "\n"
            "file_name=YYYYMMDDTHHMMSS.ffffffZ_FRAME.yuy2 (UTC)\n",
            opt.device, (const char *)cap.card, opt.width, opt.height, row_bytes, frame_bytes,
            opt.fps, actual_fps, opt.out_fps, opt.cams, opt.cams > 1 ? "yes" : "no", utc_offset);
    if (fclose(info)) {
        perror("write capture_info.txt");
        goto out;
    }

    for (unsigned c = 0; c < opt.cams; c++) {
        snprintf(path, sizeof path, "%s/cam%u", opt.outdir, c);
        if (make_dir(path))
            goto out;
        snprintf(path, sizeof path, "%s/cam%u/index.csv", opt.outdir, c);
        index[c] = fopen(path, "wx");
        if (!index[c]) {
            fprintf(stderr, "create %s: %s\n", path, strerror(errno));
            goto out;
        }
        fputs(INDEX_HEADER, index[c]);
    }

    struct v4l2_requestbuffers req = { .count = BUFFER_COUNT,
                                       .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                       .memory = V4L2_MEMORY_MMAP };
    if (xioctl(fd, VIDIOC_REQBUFS, &req) == -1) {
        perror("VIDIOC_REQBUFS");
        goto out;
    }
    if (req.count < 2 || req.count > BUFFER_COUNT) {
        fprintf(stderr, "unexpected buffer count %u\n", req.count);
        goto out;
    }
    for (nbufs = 0; nbufs < req.count; nbufs++) {
        struct v4l2_buffer b = { .type = req.type, .memory = req.memory, .index = nbufs };
        if (xioctl(fd, VIDIOC_QUERYBUF, &b) == -1) {
            perror("VIDIOC_QUERYBUF");
            goto out;
        }
        bufs[nbufs].length = b.length;
        bufs[nbufs].start = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        if (bufs[nbufs].start == MAP_FAILED) {
            bufs[nbufs].start = NULL;
            perror("mmap");
            goto out;
        }
        if (xioctl(fd, VIDIOC_QBUF, &b) == -1) {
            perror("VIDIOC_QBUF");
            nbufs++;
            goto out;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &type) == -1) {
        perror("VIDIOC_STREAMON");
        goto out;
    }
    streaming = 1;
    fprintf(stderr, "capturing %ux%u YUYV, driver fps %.3f, %u camera file set(s) -> %s\n",
            opt.width, opt.height, actual_fps, opt.cams, opt.outdir);

    unsigned long saved = 0, received = 0, skipped = 0, dropped = 0, error_frames = 0;
    uint32_t prev_seq = 0;
    int have_prev = 0;
    int64_t first_ts = 0, last_ts = 0, max_write_ns = 0, last_slot = -1;
    const int64_t start_ns = now_ns(CLOCK_MONOTONIC);

    while (!g_stop) {
        if (opt.max_frames && saved >= opt.max_frames)
            break;
        if (opt.max_seconds > 0 &&
            now_ns(CLOCK_MONOTONIC) - start_ns >= (int64_t)(opt.max_seconds * 1e9))
            break;

        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, POLL_TIMEOUT_MS);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            goto out;
        }
        if (pr == 0) {
            fprintf(stderr, "timeout: no frame for %d ms\n", POLL_TIMEOUT_MS);
            goto out;
        }

        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (xioctl(fd, VIDIOC_DQBUF, &b) == -1) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            perror("VIDIOC_DQBUF");
            goto out;
        }
        const int64_t arrival_utc = now_ns(CLOCK_REALTIME);
        const int64_t ts = (int64_t)b.timestamp.tv_sec * 1000000000LL +
                           (int64_t)b.timestamp.tv_usec * 1000;
        /* uvcvideo stamps buffers with CLOCK_MONOTONIC; otherwise fall back to arrival time. */
        const int mono_ts = (b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) ==
                            V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
        const int64_t utc = mono_ts ? ts + utc_offset : arrival_utc;

        if (have_prev && b.sequence != prev_seq + 1)
            dropped += (uint32_t)(b.sequence - prev_seq - 1);
        prev_seq = b.sequence;
        have_prev = 1;
        received++;

        const int64_t slot = opt.out_fps ? utc_slot(utc, opt.out_fps) : -1;
        if ((b.flags & V4L2_BUF_FLAG_ERROR) || b.index >= nbufs ||
            b.bytesused < stride * (opt.height - 1) + row_bytes) {
            error_frames++;
        } else if (opt.out_fps && slot <= last_slot) {
            skipped++;
        } else {
            const int64_t w0 = now_ns(CLOCK_MONOTONIC);
            const unsigned char *src = bufs[b.index].start;
            char name[UTC_STAMP_LEN + 16], stamp[UTC_STAMP_LEN];
            utc_stamp(utc, stamp, sizeof stamp);
            snprintf(name, sizeof name, "%s_%08lu.yuy2", stamp, saved);
            for (unsigned c = 0; c < opt.cams; c++) {
                snprintf(path, sizeof path, "%s/cam%u/%s", opt.outdir, c, name);
                int ofd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
                if (ofd < 0) {
                    fprintf(stderr, "open %s: %s\n", path, strerror(errno));
                    goto out;
                }
                int werr = 0;
                if (stride == row_bytes) {
                    werr = write_all(ofd, src, frame_bytes);
                } else {
                    for (unsigned y = 0; y < opt.height && !werr; y++)
                        werr = write_all(ofd, src + (size_t)y * stride, row_bytes);
                }
                if (werr | close(ofd)) {
                    fprintf(stderr, "write %s: %s\n", path, strerror(errno));
                    goto out;
                }
                fprintf(index[c], "%lu,%" PRIu32 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64
                        ",%s\n", saved, b.sequence, ts, utc, arrival_utc, slot, name);
            }
            const int64_t wt = now_ns(CLOCK_MONOTONIC) - w0;
            if (wt > max_write_ns)
                max_write_ns = wt;
            if (!saved)
                first_ts = ts;
            last_ts = ts;
            last_slot = slot;
            saved++;
        }

        if (xioctl(fd, VIDIOC_QBUF, &b) == -1) {
            perror("VIDIOC_QBUF");
            goto out;
        }
    }

    const double span = (last_ts - first_ts) / 1e9;
    fprintf(stderr,
            "received=%lu saved=%lu skipped=%lu span=%.3fs saved_fps=%.2f dropped=%lu "
            "error_frames=%lu max_write_ms=%.2f bytes_written=%.1fMB\n",
            received, saved, skipped, span, (saved > 1 && span > 0) ? (saved - 1) / span : 0.0,
            dropped, error_frames, max_write_ns / 1e6,
            (double)saved * opt.cams * frame_bytes / 1e6);
    if (saved) {
        rc = 0;
    } else {
        fprintf(stderr, "error: no frame was saved\n");
    }

out:
    if (streaming) {
        enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(fd, VIDIOC_STREAMOFF, &t);
    }
    for (unsigned i = 0; i < nbufs; i++)
        if (bufs[i].start)
            munmap(bufs[i].start, bufs[i].length);
    for (unsigned c = 0; c < MAX_CAMS; c++)
        if (index[c] && fclose(index[c]) && rc == 0) {
            perror("write index.csv");
            rc = 1;
        }
    if (fd >= 0)
        close(fd);
    return rc;
}
