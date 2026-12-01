// iAP2 link layer: detect marker, SYN negotiation, sequence/acknowledge, retransmission and
// control-session framing. A C port of iap2loc Protocol/Iap2Link.cs (GPL-3.0).
//
// Threading: every public function takes the link's recursive mutex. Callbacks fire with the
// mutex held, so they may call iap2_link_send_*() but must not block for long and must not
// destroy the link.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IAP2_SESSION_CONTROL 10

typedef enum {
    IAP2_LINK_DETECT,
    IAP2_LINK_NEGOTIATE,
    IAP2_LINK_NORMAL,
    IAP2_LINK_DEAD,
} iap2_link_state_t;

typedef struct {
    /** Writes raw bytes to the transport. Returns 0 on success. */
    int (*write)(void *ctx, const uint8_t *data, size_t len);
    /** The link finished negotiation; control messages can now flow. */
    void (*on_ready)(void *ctx);
    /** A complete control-session message. `params` is valid only during the call. */
    void (*on_csm)(void *ctx, uint16_t message_id, const uint8_t *params, size_t params_len);
    /** The link died; it stays in IAP2_LINK_DEAD and should be destroyed by the owner. */
    void (*on_fail)(void *ctx, const char *reason);
    void *ctx;
} iap2_link_cbs_t;

typedef struct iap2_link iap2_link_t;

/** `initiate`: send the detect marker first (true for an accessory talking to an iPhone). */
iap2_link_t *iap2_link_create(const iap2_link_cbs_t *cbs, bool initiate);
void iap2_link_destroy(iap2_link_t *link);

void iap2_link_start(iap2_link_t *link);

/** Feed bytes read from the transport. */
void iap2_link_receive(iap2_link_t *link, const uint8_t *data, size_t len);

/** Drive timers (marker repeat, SYN repeat, retransmission). Call every 10–100 ms. */
void iap2_link_tick(iap2_link_t *link);

/** Queue `data` on `session`, chunked to the negotiated packet size. Returns 0 on success. */
int iap2_link_send_raw(iap2_link_t *link, const uint8_t *data, size_t len, uint8_t session);

/** Encode and queue a control-session message. Returns 0 on success. */
int iap2_link_send_csm(iap2_link_t *link, uint16_t message_id, const uint8_t *params, size_t params_len);

iap2_link_state_t iap2_link_state(iap2_link_t *link);

typedef struct {
    uint32_t bytes_in;
    uint32_t bytes_out;
    uint32_t csm_messages;
    int max_outgoing;
    int max_length;
    int timeout_ms;
    int max_retries;
} iap2_link_stats_t;

void iap2_link_stats(iap2_link_t *link, iap2_link_stats_t *out);

const char *iap2_link_state_name(iap2_link_state_t state);

#ifdef __cplusplus
}
#endif
