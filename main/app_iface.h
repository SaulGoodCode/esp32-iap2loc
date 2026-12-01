// The seam between the Wi-Fi/web task and the main application task. Both functions are
// implemented in main.c and take the app lock, so the web task never touches session state
// directly (it may be torn down and recreated on the app task at any time).
#pragma once

#include <stdbool.h>
#include <stddef.h>

/**
 * Snapshot of the current state for the web UI. `phase` is a short word like "running" or
 * "connecting"; `connected` means the iPhone RFCOMM link is up. Any out pointer may be NULL.
 */
void app_get_status(double *lat, double *lon, double *alt, bool *connected, char *phase,
                    size_t phase_cap, unsigned *fixes);

/** Sets the active WGS-84 target (persisted). Returns false on out-of-range coordinates. */
bool app_set_target(double lat, double lon, double alt);

typedef struct {
    char mac[18];
    char name[32];
    bool is_phone;
} app_scan_dev_t;

/** Copies up to `max` discovered devices into `out`; sets `*scanning`. Returns the count. */
int app_scan_list(app_scan_dev_t *out, int max, bool *scanning);

/** Asks the app task to run a Bluetooth inquiry (disconnects first if connected). */
void app_request_scan(void);

/** Current chosen peer: writes "AA:BB:.." (or "") to `mac`, sets `*has_pref`. */
void app_get_peer(char mac[18], bool *has_pref);

/** Chooses the peer to connect to: a "AA:BB:.." MAC, or NULL/"" to clear (auto). Reconnects.
 *  Returns false on a malformed MAC. */
bool app_set_peer(const char *mac);
