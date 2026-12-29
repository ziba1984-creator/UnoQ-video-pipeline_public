/*
 * uvc_capture_win: Windows (Media Foundation) counterpart of uvc_capture.
 * Captures YUY2 frames from a UVC camera and stores one raw file per frame.
 *
 * Output layout (shared with the Linux version):
 *   OUTDIR/capture_info.txt
 *   OUTDIR/camN/index.csv   frame,sequence,cam_ts_ns,utc_ns,arrival_utc_ns,slot,file
 *   OUTDIR/camN/YYYYMMDDTHHMMSS.ffffffZ_NNNNNNNN.yuy2   packed YUYV, width*2 bytes per row
 *
 * cam_ts_ns is the Media Foundation sample time (QPC based); utc_ns is that time
 * converted to UTC and is also carried by the file name.
 * With -s FPS, only the first frame of each UTC-anchored 1/FPS slot is kept.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include "capture_common.h"
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <fcntl.h>
#include <io.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_CAMS 4
#define NAME_LEN 256
#define PATH_LEN 1024

struct options {
    int device_index;
    const char *device_name;
    const char *outdir;
    unsigned width;
    unsigned height;
    unsigned fps;
    unsigned out_fps;
    unsigned cams;
    unsigned long max_frames;
    double max_seconds;
    int list;
};

static volatile LONG g_stop;

static BOOL WINAPI on_ctrl(DWORD type)
{
    (void)type;
    InterlockedExchange(&g_stop, 1);
    return TRUE;
}

static int64_t qpc_ns(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    /* split to keep full precision: c * 1e9 overflows double's mantissa */
    return (c.QuadPart / freq.QuadPart) * 1000000000LL +
           (c.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart;
}

static int64_t realtime_ns(void)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (int64_t)(t - 116444736000000000ULL) * 100; /* 1601 -> 1970 epoch */
}

/* UTC - QPC, sampled with the tightest bracket. */
static int64_t qpc_to_utc_offset(void)
{
    int64_t best = INT64_MAX, off = 0;
    for (int i = 0; i < 8; i++) {
        const int64_t a = qpc_ns();
        const int64_t r = realtime_ns();
        const int64_t b = qpc_ns();
        if (b - a < best) {
            best = b - a;
            off = r - (a + (b - a) / 2);
        }
    }
    return off;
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
            "usage: %s -o OUTDIR [options]   |   %s -l\n"
            "  -l         list cameras\n"
            "  -d INDEX   camera index from -l (default 0)\n"
            "  -D NAME    camera whose name contains NAME (overrides -d)\n"
            "  -o OUTDIR  output directory (must not contain a previous capture)\n"
            "  -W WIDTH   width  (default 640)\n"
            "  -H HEIGHT  height (default 480)\n"
            "  -r FPS     camera frame rate to request (default 30)\n"
            "  -s FPS     keep one frame per UTC-anchored 1/FPS slot (default: keep all)\n"
            "  -c CAMS    store each frame as CAMS virtual cameras, 1-%d (default 1)\n"
            "  -n FRAMES  stop after FRAMES output frames (default: unlimited)\n"
            "  -t SEC     stop after SEC seconds (default: unlimited)\n"
            "Stop with Ctrl-C if neither -n nor -t is given.\n",
            prog, prog, MAX_CAMS);
}

static int parse_options(int argc, char **argv, struct options *o)
{
    unsigned long v;

    *o = (struct options){ .width = 640, .height = 480, .fps = 30, .cams = 1 };
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1] || a[2])
            goto bad;
        if (a[1] == 'l') { o->list = 1; continue; }
        if (a[1] == 'h') { usage(argv[0]); exit(0); }
        if (i + 1 >= argc)
            goto bad;
        const char *val = argv[++i];
        switch (a[1]) {
        case 'd': if (parse_uint(val, 0, 63, &v)) goto bad; o->device_index = (int)v; break;
        case 'D': o->device_name = val; break;
        case 'o': o->outdir = val; break;
        case 'W': if (parse_uint(val, 16, 8192, &v)) goto bad; o->width = (unsigned)v; break;
        case 'H': if (parse_uint(val, 16, 8192, &v)) goto bad; o->height = (unsigned)v; break;
        case 'r': if (parse_uint(val, 1, 240, &v)) goto bad; o->fps = (unsigned)v; break;
        case 's': if (parse_uint(val, 1, 240, &v)) goto bad; o->out_fps = (unsigned)v; break;
        case 'c': if (parse_uint(val, 1, MAX_CAMS, &v)) goto bad; o->cams = (unsigned)v; break;
        case 'n': if (parse_uint(val, 1, ULONG_MAX, &v)) goto bad; o->max_frames = v; break;
        case 't': {
            char *end;
            errno = 0;
            o->max_seconds = strtod(val, &end);
            if (errno || end == val || *end || !(o->max_seconds > 0))
                goto bad;
            break;
        }
        default: goto bad;
        }
    }
    if (o->list)
        return 0;
    if (!o->outdir)
        goto bad;
    if (o->width % 2) {
        fprintf(stderr, "width must be even for YUY2\n");
        return -1;
    }
    return 0;
bad:
    usage(argv[0]);
    return -1;
}

static void hr_error(const char *what, HRESULT hr)
{
    fprintf(stderr, "%s failed: 0x%08lx\n", what, (unsigned long)hr);
}

static void device_name(IMFActivate *act, char *out, size_t outlen)
{
    WCHAR *w = NULL;
    UINT32 len = 0;
    out[0] = 0;
    if (SUCCEEDED(IMFActivate_GetAllocatedString(act, &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &w,
                                                 &len))) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)outlen, NULL, NULL);
        CoTaskMemFree(w);
    }
}

static int make_dir(const char *path)
{
    if (CreateDirectoryA(path, NULL) || GetLastError() == ERROR_ALREADY_EXISTS)
        return 0;
    fprintf(stderr, "mkdir %s: error %lu\n", path, GetLastError());
    return -1;
}

static FILE *create_new_text(const char *path)
{
    int fd = _open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_TEXT, _S_IREAD | _S_IWRITE);
    if (fd < 0) {
        fprintf(stderr, "create %s: %s\n", path, strerror(errno));
        return NULL;
    }
    FILE *f = _fdopen(fd, "w");
    if (!f)
        _close(fd);
    return f;
}

static int write_new_file(const char *path, const void *data, DWORD n)
{
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "create %s: error %lu\n", path, GetLastError());
        return -1;
    }
    DWORD w = 0;
    BOOL ok = WriteFile(h, data, n, &w, NULL) && w == n;
    if (!ok)
        fprintf(stderr, "write %s: error %lu\n", path, GetLastError());
    if (!CloseHandle(h))
        ok = FALSE;
    return ok ? 0 : -1;
}

/* Copies the sample into a tightly packed YUY2 frame. */
static int copy_frame(IMFSample *sample, unsigned char *dst, size_t row_bytes, unsigned height)
{
    IMFMediaBuffer *buf = NULL;
    IMF2DBuffer *buf2d = NULL;
    int rc = -1;

    if (FAILED(IMFSample_ConvertToContiguousBuffer(sample, &buf)))
        return -1;
    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buf, &IID_IMF2DBuffer, (void **)&buf2d))) {
        BYTE *scan0;
        LONG pitch;
        if (SUCCEEDED(IMF2DBuffer_Lock2D(buf2d, &scan0, &pitch))) {
            if ((size_t)(pitch < 0 ? -pitch : pitch) >= row_bytes) {
                for (unsigned y = 0; y < height; y++)
                    memcpy(dst + y * row_bytes, scan0 + (ptrdiff_t)y * pitch, row_bytes);
                rc = 0;
            }
            IMF2DBuffer_Unlock2D(buf2d);
        }
        IMF2DBuffer_Release(buf2d);
    } else {
        BYTE *p;
        DWORD maxlen, curlen;
        if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, &maxlen, &curlen))) {
            if (curlen >= row_bytes * height) {
                memcpy(dst, p, row_bytes * height);
                rc = 0;
            }
            IMFMediaBuffer_Unlock(buf);
        }
    }
    IMFMediaBuffer_Release(buf);
    return rc;
}

static HRESULT select_yuy2(IMFSourceReader *reader, const struct options *o, double *fps_out)
{
    const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    IMFMediaType *best = NULL;
    double best_fps = 0, best_diff = 1e9;

    for (DWORD i = 0;; i++) {
        IMFMediaType *t = NULL;
        if (FAILED(IMFSourceReader_GetNativeMediaType(reader, stream, i, &t)))
            break;
        GUID sub;
        UINT64 size = 0, rate = 0;
        if (SUCCEEDED(IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub)) &&
            IsEqualGUID(&sub, &MFVideoFormat_YUY2) &&
            SUCCEEDED(IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &size)) &&
            (UINT32)(size >> 32) == o->width && (UINT32)size == o->height &&
            SUCCEEDED(IMFMediaType_GetUINT64(t, &MF_MT_FRAME_RATE, &rate)) && (UINT32)rate) {
            double fps = (double)(UINT32)(rate >> 32) / (UINT32)rate;
            double diff = fps > o->fps ? fps - o->fps : o->fps - fps;
            if (diff < best_diff) {
                if (best)
                    IMFMediaType_Release(best);
                best = t;
                best_fps = fps;
                best_diff = diff;
                continue;
            }
        }
        IMFMediaType_Release(t);
    }
    if (!best) {
        fprintf(stderr, "camera does not offer YUY2 %ux%u\n", o->width, o->height);
        return E_FAIL;
    }
    HRESULT hr = IMFSourceReader_SetCurrentMediaType(reader, stream, NULL, best);
    IMFMediaType_Release(best);
    *fps_out = best_fps;
    return hr;
}

int main(int argc, char **argv)
{
    struct options opt;
    IMFAttributes *attr = NULL;
    IMFActivate **devs = NULL;
    UINT32 ndevs = 0;
    IMFMediaSource *source = NULL;
    IMFSourceReader *reader = NULL;
    FILE *index[MAX_CAMS] = { 0 };
    unsigned char *frame = NULL;
    char path[PATH_LEN], name[NAME_LEN];
    int rc = 1, com = 0, mf = 0;
    HRESULT hr;

    if (parse_options(argc, argv, &opt))
        return 2;
    SetConsoleCtrlHandler(on_ctrl, TRUE);

    if (FAILED(hr = CoInitializeEx(NULL, COINIT_MULTITHREADED))) {
        hr_error("CoInitializeEx", hr);
        return 1;
    }
    com = 1;
    if (FAILED(hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        hr_error("MFStartup", hr);
        goto out;
    }
    mf = 1;

    if (FAILED(hr = MFCreateAttributes(&attr, 1)) ||
        FAILED(hr = IMFAttributes_SetGUID(attr, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                          &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) ||
        FAILED(hr = MFEnumDeviceSources(attr, &devs, &ndevs))) {
        hr_error("MFEnumDeviceSources", hr);
        goto out;
    }

    if (opt.list) {
        for (UINT32 i = 0; i < ndevs; i++) {
            device_name(devs[i], name, sizeof name);
            printf("%u: %s\n", i, name);
        }
        rc = 0;
        goto out;
    }

    int sel = -1;
    for (UINT32 i = 0; i < ndevs; i++) {
        device_name(devs[i], name, sizeof name);
        if (opt.device_name ? strstr(name, opt.device_name) != NULL : (int)i == opt.device_index) {
            sel = (int)i;
            break;
        }
    }
    if (sel < 0) {
        fprintf(stderr, "camera not found (use -l to list)\n");
        goto out;
    }
    device_name(devs[sel], name, sizeof name);

    if (FAILED(hr = IMFActivate_ActivateObject(devs[sel], &IID_IMFMediaSource, (void **)&source)) ||
        FAILED(hr = MFCreateSourceReaderFromMediaSource(source, NULL, &reader))) {
        hr_error("open camera", hr);
        goto out;
    }
    double cam_fps = 0;
    if (FAILED(hr = select_yuy2(reader, &opt, &cam_fps))) {
        hr_error("SetCurrentMediaType", hr);
        goto out;
    }

    const size_t row_bytes = (size_t)opt.width * 2;
    const size_t frame_bytes = row_bytes * opt.height;
    frame = malloc(frame_bytes);
    if (!frame) {
        fprintf(stderr, "out of memory\n");
        goto out;
    }

    if (make_dir(opt.outdir))
        goto out;
    snprintf(path, sizeof path, "%s\\capture_info.txt", opt.outdir);
    FILE *info = create_new_text(path);
    if (!info)
        goto out;
    const int64_t utc_offset = qpc_to_utc_offset();
    fprintf(info,
            "device=%s\ncard=%s\nformat=YUYV\nwidth=%u\nheight=%u\nbytes_per_line=%zu\n"
            "bytes_per_frame=%zu\nrequested_fps=%u\ndriver_fps=%.3f\noutput_fps=%u\n"
            "cameras=%u\nduplicated_from_single_camera=%s\nbackend=MediaFoundation\n"
            "timestamp_clock=QPC\nutc_offset_ns=%" PRId64 "\n"
            "file_name=YYYYMMDDTHHMMSS.ffffffZ_FRAME.yuy2 (UTC)\n",
            name, name, opt.width, opt.height, row_bytes, frame_bytes, opt.fps, cam_fps,
            opt.out_fps, opt.cams, opt.cams > 1 ? "yes" : "no", utc_offset);
    if (fclose(info)) {
        perror("write capture_info.txt");
        goto out;
    }
    for (unsigned c = 0; c < opt.cams; c++) {
        snprintf(path, sizeof path, "%s\\cam%u", opt.outdir, c);
        if (make_dir(path))
            goto out;
        snprintf(path, sizeof path, "%s\\cam%u\\index.csv", opt.outdir, c);
        if (!(index[c] = create_new_text(path)))
            goto out;
        fputs(INDEX_HEADER, index[c]);
    }

    fprintf(stderr, "capturing %ux%u YUY2 from \"%s\", camera fps %.3f, output fps %u%s, "
            "%u camera file set(s) -> %s\n",
            opt.width, opt.height, name, cam_fps, opt.out_fps,
            opt.out_fps ? "" : " (all frames)", opt.cams, opt.outdir);

    unsigned long saved = 0, received = 0, skipped = 0, bad = 0;
    int64_t first_ts = -1, last_ts = 0, max_write_ns = 0, last_slot = -1;
    int64_t max_latency = INT64_MIN, min_latency = INT64_MAX;
    const int64_t start_ns = qpc_ns();

    while (!g_stop) {
        if (opt.max_frames && saved >= opt.max_frames)
            break;
        if (opt.max_seconds > 0 && qpc_ns() - start_ns >= (int64_t)(opt.max_seconds * 1e9))
            break;

        DWORD flags = 0;
        LONGLONG ts100 = 0;
        IMFSample *sample = NULL;
        hr = IMFSourceReader_ReadSample(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                        NULL, &flags, &ts100, &sample);
        if (FAILED(hr)) {
            hr_error("ReadSample", hr);
            goto out;
        }
        if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) {
            fprintf(stderr, "camera stream ended (flags 0x%lx)\n", (unsigned long)flags);
            if (sample)
                IMFSample_Release(sample);
            goto out;
        }
        if (!sample)
            continue;
        const int64_t arrival_utc = realtime_ns();
        const int64_t ts = (int64_t)ts100 * 100;
        const int64_t utc = ts + utc_offset;
        const unsigned long seq = received++;
        int ok = copy_frame(sample, frame, row_bytes, opt.height) == 0;
        IMFSample_Release(sample);
        if (!ok) {
            bad++;
            continue;
        }
        if (first_ts < 0)
            first_ts = ts;
        last_ts = ts;
        if (arrival_utc - utc > max_latency)
            max_latency = arrival_utc - utc;
        if (arrival_utc - utc < min_latency)
            min_latency = arrival_utc - utc;

        const int64_t slot = opt.out_fps ? utc_slot(utc, opt.out_fps) : -1;
        if (opt.out_fps && slot <= last_slot) {
            skipped++;
            continue;
        }

        const int64_t w0 = qpc_ns();
        char fname[UTC_STAMP_LEN + 16], stamp[UTC_STAMP_LEN];
        utc_stamp(utc, stamp, sizeof stamp);
        snprintf(fname, sizeof fname, "%s_%08lu.yuy2", stamp, saved);
        for (unsigned c = 0; c < opt.cams; c++) {
            snprintf(path, sizeof path, "%s\\cam%u\\%s", opt.outdir, c, fname);
            if (write_new_file(path, frame, (DWORD)frame_bytes))
                goto out;
            fprintf(index[c], "%lu,%lu,%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%s\n",
                    saved, seq, ts, utc, arrival_utc, slot, fname);
        }
        const int64_t wt = qpc_ns() - w0;
        if (wt > max_write_ns)
            max_write_ns = wt;
        last_slot = slot;
        saved++;
    }

    const double span = first_ts >= 0 ? (last_ts - first_ts) / 1e9 : 0;
    const int have_latency = first_ts >= 0;
    fprintf(stderr,
            "received=%lu camera_fps=%.2f saved=%lu skipped=%lu bad=%lu "
            "latency_ms=%.1f..%.1f max_write_ms=%.2f bytes_written=%.1fMB\n",
            received, (received > 1 && span > 0) ? (received - 1 - bad) / span : 0.0, saved,
            skipped, bad, have_latency ? min_latency / 1e6 : 0.0,
            have_latency ? max_latency / 1e6 : 0.0, max_write_ns / 1e6,
            (double)saved * opt.cams * frame_bytes / 1e6);
    if (saved) {
        rc = 0;
    } else {
        fprintf(stderr, "error: no frame was saved\n");
    }

out:
    for (unsigned c = 0; c < MAX_CAMS; c++)
        if (index[c] && fclose(index[c]) && rc == 0) {
            perror("write index.csv");
            rc = 1;
        }
    free(frame);
    if (reader)
        IMFSourceReader_Release(reader);
    if (source) {
        IMFMediaSource_Shutdown(source);
        IMFMediaSource_Release(source);
    }
    for (UINT32 i = 0; i < ndevs; i++)
        IMFActivate_Release(devs[i]);
    CoTaskMemFree(devs);
    if (attr)
        IMFAttributes_Release(attr);
    if (mf)
        MFShutdown();
    if (com)
        CoUninitialize();
    return rc;
}
