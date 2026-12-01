// The accessory side of the control session: identification, MFi authentication and the
// location subscription. Identification is implemented; authentication and location streaming
// are still TODOs. Reference: iap2loc Protocol/LocationSession.cs.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iap2_identification.h"
#include "iap2_link.h"
#include "iap2_mfi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Control-session message ids seen in iap2loc. */
#define IAP2_MSG_START_IDENTIFICATION 0x1D00
#define IAP2_MSG_IDENTIFICATION_INFORMATION 0x1D01
#define IAP2_MSG_IDENTIFICATION_ACCEPTED 0x1D02
#define IAP2_MSG_IDENTIFICATION_REJECTED 0x1D03
#define IAP2_MSG_REQUEST_AUTH_CERTIFICATE 0xAA00
#define IAP2_MSG_AUTH_CERTIFICATE 0xAA01
#define IAP2_MSG_REQUEST_AUTH_CHALLENGE_RESPONSE 0xAA02
#define IAP2_MSG_AUTH_CHALLENGE_RESPONSE 0xAA03
#define IAP2_MSG_AUTH_FAILED 0xAA04
#define IAP2_MSG_AUTH_SUCCEEDED 0xAA05
#define IAP2_MSG_START_LOCATION_INFORMATION 0xFFFA
#define IAP2_MSG_LOCATION_INFORMATION 0xFFFB
#define IAP2_MSG_STOP_LOCATION_INFORMATION 0xFFFC

typedef struct {
    bool link_ready;
    bool identification_started;
    bool identified;
    bool identification_rejected;
    bool authenticated;
    bool subscribed;
    bool has_target;
    uint32_t messages;
    uint32_t location_reports; // 0xFFFB messages sent
} iap2_session_status_t;

typedef struct iap2_session iap2_session_t;

/**
 * `identity` is copied. `bt_mac` is the accessory's own Bluetooth address, reported in the
 * Bluetooth transport component (group 17, param 3) of the identification.
 *
 * `cert`/`cert_len` and `signer` are the MFi material and may be NULL/0 — then the session still
 * identifies but cannot authenticate (it logs that authentication was requested without an
 * identity). The session borrows all three; the caller keeps ownership and must outlive it.
 */
iap2_session_t *iap2_session_create(iap2_link_t *link, const iap2_identity_t *identity,
                                    const uint8_t bt_mac[6], const uint8_t *cert, size_t cert_len,
                                    iap2_mfi_t *signer);
void iap2_session_destroy(iap2_session_t *session);

void iap2_session_on_ready(iap2_session_t *session);
void iap2_session_on_csm(iap2_session_t *session, uint16_t message_id, const uint8_t *params, size_t len);

/** Sets the WGS-84 target the accessory streams. Returns false on out-of-range coordinates. */
bool iap2_session_set_target(iap2_session_t *session, double lat, double lon, double alt);

/** Default report period (ms) when the iPhone's 0xFFFA subscription asks for none. Min 10. */
void iap2_session_set_rate(iap2_session_t *session, int period_ms);

/** Call periodically (every 10–100 ms): sends 0xFFFB NMEA when authenticated, subscribed and due. */
void iap2_session_tick(iap2_session_t *session);

void iap2_session_status(iap2_session_t *session, iap2_session_status_t *out);

const char *iap2_message_name(uint16_t message_id);

#ifdef __cplusplus
}
#endif
