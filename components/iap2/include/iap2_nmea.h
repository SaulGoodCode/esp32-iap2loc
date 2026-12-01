// Encodes a fix as the GGA / RMC NMEA sentences the iPhone expects inside a 0xFFFB
// LocationInformation message. Only GGA and RMC are ever sent (0xFFFA subscribes to those two).
// Ported from iap2loc Protocol/Nmea.cs (same bytes as catgo's Nmea.encode()).
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    double lat;         // WGS-84 degrees, -90..90
    double lon;         // WGS-84 degrees, -180..180
    double alt;         // metres (GGA)
    int quality;        // GGA fix quality, clamped 0..8
    int satellites;     // GGA satellites used, clamped 0..99
    double accuracy_m;  // GGA HDOP = accuracy/5 clamped 0.5..50; <=0 or non-finite → 1.0
    double speed_mps;   // RMC speed; <0 or non-finite → 0
    double bearing_deg; // RMC course; non-finite (NAN) → empty field, not 0
    int hour, minute, sec;   // UTC time of fix
    int day, month, year2;   // UTC date; year2 = year % 100
} iap2_nmea_fix_t;

/**
 * Writes "$GPGGA,...*XX\r\n" (NUL-terminated) to `out`. Returns the length written excluding the
 * NUL, or -1 on invalid coordinates or if `cap` is too small. GGA ignores speed/bearing.
 */
int iap2_nmea_gga(const iap2_nmea_fix_t *f, char *out, size_t cap);

/** Writes "$GPRMC,...*XX\r\n" (NUL-terminated) to `out`. Same return convention. */
int iap2_nmea_rmc(const iap2_nmea_fix_t *f, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
