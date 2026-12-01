#include "iap2_nmea.h"

#include <math.h>
#include <stdio.h>

static char hemi(double v, int is_lat)
{
    if (is_lat) {
        return v >= 0 ? 'N' : 'S';
    }
    return v >= 0 ? 'E' : 'W';
}

// Writes "DDMM.mmmm" (lat) or "DDDMM.mmmm" (lon) into buf.
static void coord(double value, int is_lat, char *buf, size_t cap)
{
    double a = fabs(value);
    int deg = (int)a;
    double minutes = (a - deg) * 60.0;
    if (minutes >= 60.0 - 0.00005) {
        deg += 1;
        minutes = 0.0;
    }
    snprintf(buf, cap, is_lat ? "%02d%07.4f" : "%03d%07.4f", deg, minutes);
}

// Wraps a sentence body as "$<body>*<checksum>\r\n". Checksum is XOR of the body bytes.
static int finish(const char *body, char *out, size_t cap)
{
    unsigned x = 0;
    for (const char *p = body; *p; p++) {
        x ^= (unsigned char)*p;
    }
    int n = snprintf(out, cap, "$%s*%02X\r\n", body, x & 0xFF);
    return (n < 0 || (size_t)n >= cap) ? -1 : n;
}

static int coords_valid(const iap2_nmea_fix_t *f)
{
    return isfinite(f->lat) && f->lat >= -90.0 && f->lat <= 90.0 && isfinite(f->lon) &&
           f->lon >= -180.0 && f->lon <= 180.0;
}

int iap2_nmea_gga(const iap2_nmea_fix_t *f, char *out, size_t cap)
{
    if (!coords_valid(f)) {
        return -1;
    }
    char latb[16], lonb[16];
    coord(f->lat, 1, latb, sizeof(latb));
    coord(f->lon, 0, lonb, sizeof(lonb));

    double hdop = 1.0;
    if (isfinite(f->accuracy_m) && f->accuracy_m > 0) {
        hdop = f->accuracy_m / 5.0;
        if (hdop < 0.5) {
            hdop = 0.5;
        } else if (hdop > 50.0) {
            hdop = 50.0;
        }
    }
    int q = f->quality < 0 ? 0 : (f->quality > 8 ? 8 : f->quality);
    int sat = f->satellites < 0 ? 0 : (f->satellites > 99 ? 99 : f->satellites);
    double alt = isfinite(f->alt) ? f->alt : 0.0;

    char body[128];
    snprintf(body, sizeof(body), "GPGGA,%02d%02d%02d.00,%s,%c,%s,%c,%d,%02d,%.1f,%.1f,M,0.0,M,,",
             f->hour, f->minute, f->sec, latb, hemi(f->lat, 1), lonb, hemi(f->lon, 0), q, sat, hdop,
             alt);
    return finish(body, out, cap);
}

int iap2_nmea_rmc(const iap2_nmea_fix_t *f, char *out, size_t cap)
{
    if (!coords_valid(f)) {
        return -1;
    }
    char latb[16], lonb[16];
    coord(f->lat, 1, latb, sizeof(latb));
    coord(f->lon, 0, lonb, sizeof(lonb));

    double speed_knots = (isfinite(f->speed_mps) && f->speed_mps >= 0) ? f->speed_mps * 1.94384449 : 0.0;
    char course[16];
    if (isfinite(f->bearing_deg)) {
        snprintf(course, sizeof(course), "%.2f", f->bearing_deg);
    } else {
        course[0] = '\0'; // unknown course stays empty; 0.00 would claim due north
    }

    char body[128];
    snprintf(body, sizeof(body), "GPRMC,%02d%02d%02d.00,A,%s,%c,%s,%c,%.2f,%s,%02d%02d%02d,,",
             f->hour, f->minute, f->sec, latb, hemi(f->lat, 1), lonb, hemi(f->lon, 0), speed_knots,
             course, f->day, f->month, f->year2);
    return finish(body, out, cap);
}
