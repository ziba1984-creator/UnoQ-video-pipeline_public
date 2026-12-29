/* Helpers shared by uvc_capture (Linux) and uvc_capture_win (Windows). */
#ifndef CAPTURE_COMMON_H
#define CAPTURE_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define INDEX_HEADER "frame,sequence,cam_ts_ns,utc_ns,arrival_utc_ns,slot,file\n"
#define UTC_STAMP_LEN 48

/* UTC ns -> "YYYYMMDDTHHMMSS.ffffffZ": sorts chronologically, no ':' (valid on Windows). */
static inline void utc_stamp(int64_t utc_ns, char *out, size_t n)
{
    int64_t sec = utc_ns / 1000000000, ns = utc_ns % 1000000000;
    if (ns < 0) {
        ns += 1000000000;
        sec--;
    }
    int64_t days = sec / 86400, rem = sec % 86400;
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    /* days since 1970-01-01 -> civil date (Howard Hinnant's algorithm) */
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const unsigned doe = (unsigned)(days - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    const int y = (int)(yoe + era * 400) + (m <= 2);
    snprintf(out, n, "%04d%02u%02uT%02u%02u%02u.%06uZ", y, m, d, (unsigned)(rem / 3600),
             (unsigned)(rem / 60 % 60), (unsigned)(rem % 60), (unsigned)(ns / 1000));
}

/* Output slot on a grid anchored to the UTC epoch, so all cameras and processes share it. */
static inline int64_t utc_slot(int64_t utc_ns, unsigned fps)
{
    return (utc_ns / 1000000000) * fps + (utc_ns % 1000000000) * fps / 1000000000;
}

#endif
