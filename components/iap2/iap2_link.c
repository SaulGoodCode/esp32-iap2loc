// C port of iap2loc Protocol/Iap2Link.cs. Behaviour is kept byte-for-byte where possible;
// deliberate differences are marked "DIFF:".
#include "iap2_link.h"

#include <stdlib.h>
#include <string.h>

#include "iap2_csm.h"
#include "iap2_port.h"

static const char *TAG = "iap2_link";

#define CTRL_SYN 0x80
#define CTRL_ACK 0x40
#define CTRL_EAK 0x20 /* extended ack: payload lists the sequence numbers we are missing */
#define CTRL_RST 0x10

#define MAX_PENDING 64
#define MAX_QUEUE 64
#define MAX_OUT_OF_ORDER 64
/* The SYN below advertises a 65535-byte max packet, so the receive buffer may grow that far. */
#define MAX_RX_BUFFER (70 * 1024)

static const uint8_t MARKER[6] = {0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10};

/* version 1, maxOutstanding 4, maxPacketLength 65535, retransmitTimeout 4000 ms,
 * cumulativeAckTimeout 500 ms, maxRetransmissions 4, maxCumulativeAcks 3, then sessions
 * (id, type, version): 10 control v2, 11 external-accessory v1, 12 file-transfer v2. */
static const uint8_t SYNC_PAYLOAD[] = {
    1, 4, 255, 255, 15, 160, 1, 244, 4, 3, 10, 0, 2, 11, 2, 1, 12, 1, 2,
};

typedef struct {
    uint8_t seq;
    uint8_t session;
    uint8_t *data;
    uint16_t len;
    int64_t sent_at;
    int retries;
} pending_t;

typedef struct {
    uint8_t session;
    uint8_t *data;
    uint16_t len;
} queued_t;

typedef struct {
    bool used;
    uint8_t seq;
    uint8_t session;
    uint8_t *data;
    uint16_t len;
} out_of_order_t;

struct iap2_link {
    iap2_link_cbs_t cbs;
    bool initiate;
    iap2_mutex_t *mutex;

    uint8_t *rx;
    size_t rx_len;
    size_t rx_cap;
    uint8_t *csm;
    size_t csm_len;
    size_t csm_cap;

    iap2_link_state_t state;
    bool started;
    uint8_t seq;
    uint8_t ack;
    int max_outgoing;
    int max_length;
    int timeout_ms;
    int max_retries;
    int64_t started_at;
    int64_t last_marker_at;
    int64_t last_sync_at;

    pending_t pending[MAX_PENDING];
    int pending_count;
    queued_t queue[MAX_QUEUE];
    int queue_head;
    int queue_count;
    out_of_order_t ooo[MAX_OUT_OF_ORDER];
    int ooo_count;

    uint32_t bytes_in;
    uint32_t bytes_out;
    uint32_t csm_messages;
};

/* ---- helpers ------------------------------------------------------------------------- */

static uint8_t checksum(const uint8_t *data, size_t len)
{
    unsigned sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += data[i];
    }
    return (uint8_t)(-(int)(sum & 0xFF));
}

static bool checksum_is_zero(const uint8_t *data, size_t len)
{
    unsigned sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += data[i];
    }
    return (sum & 0xFF) == 0;
}

static bool grow(uint8_t **buf, size_t *cap, size_t need, size_t limit)
{
    if (need <= *cap) {
        return true;
    }
    if (need > limit) {
        return false;
    }
    size_t next = *cap ? *cap : 1024;
    while (next < need) {
        next *= 2;
    }
    if (next > limit) {
        next = limit;
    }
    uint8_t *p = realloc(*buf, next);
    if (p == NULL) {
        return false;
    }
    *buf = p;
    *cap = next;
    return true;
}

static void fail(iap2_link_t *l, const char *reason)
{
    if (l->state == IAP2_LINK_DEAD) {
        return;
    }
    l->state = IAP2_LINK_DEAD;
    IAP2_LOGW(TAG, "link failed: %s", reason);
    if (l->cbs.on_fail) {
        l->cbs.on_fail(l->cbs.ctx, reason);
    }
}

static void write_raw(iap2_link_t *l, const uint8_t *data, size_t len)
{
    if (l->cbs.write(l->cbs.ctx, data, len) != 0) {
        fail(l, "transport write failed");
        return;
    }
    l->bytes_out += (uint32_t)len;
}

static void write_packet(iap2_link_t *l, uint8_t control, uint8_t seq, uint8_t ack, uint8_t session,
                         const uint8_t *payload, size_t payload_len, bool has_payload)
{
    size_t length = has_payload ? payload_len + 10 : 9;
    uint8_t stack[64];
    uint8_t *packet = length <= sizeof(stack) ? stack : malloc(length);
    if (packet == NULL) {
        fail(l, "out of memory building a packet");
        return;
    }
    packet[0] = 0xFF;
    packet[1] = 0x5A;
    packet[2] = (uint8_t)(length >> 8);
    packet[3] = (uint8_t)length;
    packet[4] = control;
    packet[5] = seq;
    packet[6] = ack;
    packet[7] = session;
    packet[8] = checksum(packet, 8);
    if (has_payload) {
        if (payload_len) {
            memcpy(packet + 9, payload, payload_len);
        }
        packet[length - 1] = checksum(payload, payload_len);
    }
    IAP2_LOGD(TAG, "tx ctrl=0x%02X seq=%u ack=%u sid=%u len=%u", control, seq, ack, session,
              (unsigned)payload_len);
    write_raw(l, packet, length);
    if (packet != stack) {
        free(packet);
    }
}

static void send_ack(iap2_link_t *l)
{
    write_packet(l, CTRL_ACK, l->seq, l->ack, 0, NULL, 0, false);
}

static void send_sync(iap2_link_t *l)
{
    l->last_sync_at = iap2_now_ms();
    write_packet(l, CTRL_SYN, l->seq, l->ack, 0, SYNC_PAYLOAD, sizeof(SYNC_PAYLOAD), true);
}

static void consume_rx(iap2_link_t *l, size_t count)
{
    memmove(l->rx, l->rx + count, l->rx_len - count);
    l->rx_len -= count;
}

/* ---- outgoing ------------------------------------------------------------------------ */

static void flush(iap2_link_t *l)
{
    if (l->state != IAP2_LINK_NORMAL) {
        return;
    }
    while (l->queue_count > 0 && l->pending_count < l->max_outgoing && l->pending_count < MAX_PENDING) {
        queued_t item = l->queue[l->queue_head];
        l->queue_head = (l->queue_head + 1) % MAX_QUEUE;
        l->queue_count--;

        l->seq = (uint8_t)(l->seq + 1);
        pending_t *p = &l->pending[l->pending_count++];
        p->seq = l->seq;
        p->session = item.session;
        p->data = item.data;
        p->len = item.len;
        p->sent_at = iap2_now_ms();
        p->retries = 0;
        write_packet(l, CTRL_ACK, p->seq, l->ack, p->session, p->data, p->len, true);
        if (l->state == IAP2_LINK_DEAD) {
            return;
        }
    }
}

static void complete_pending(iap2_link_t *l, uint8_t acknowledge)
{
    int kept = 0;
    for (int i = 0; i < l->pending_count; i++) {
        pending_t *p = &l->pending[i];
        if (((uint8_t)(acknowledge - p->seq)) < 128) {
            free(p->data);
        } else {
            l->pending[kept++] = *p;
        }
    }
    l->pending_count = kept;
}

/* ---- incoming ------------------------------------------------------------------------ */

static void deliver(iap2_link_t *l, uint8_t session, const uint8_t *payload, size_t len)
{
    if (session != IAP2_SESSION_CONTROL) {
        IAP2_LOGD(TAG, "ignoring %u bytes on session %u", (unsigned)len, session);
        return;
    }
    if (!grow(&l->csm, &l->csm_cap, l->csm_len + len, MAX_RX_BUFFER)) {
        fail(l, "control session buffer overflow");
        return;
    }
    memcpy(l->csm + l->csm_len, payload, len);
    l->csm_len += len;

    while (l->state != IAP2_LINK_DEAD && l->csm_len >= 6) {
        if (l->csm[0] != 0x40 || l->csm[1] != 0x40) {
            fail(l, "control session lost the 0x4040 marker");
            return;
        }
        size_t length = ((size_t)l->csm[2] << 8) | l->csm[3];
        if (length < 6) {
            fail(l, "invalid control message length");
            return;
        }
        if (l->csm_len < length) {
            return;
        }
        uint16_t message_id = (uint16_t)((l->csm[4] << 8) | l->csm[5]);
        if (!iap2_params_valid(l->csm + 6, length - 6)) {
            fail(l, "invalid control parameters");
            return;
        }
        l->csm_messages++;
        IAP2_LOGD(TAG, "rx csm 0x%04X (%u bytes)", message_id, (unsigned)length);
        if (l->cbs.on_csm) {
            l->cbs.on_csm(l->cbs.ctx, message_id, l->csm + 6, length - 6);
        }
        memmove(l->csm, l->csm + length, l->csm_len - length);
        l->csm_len -= length;
    }
}

static out_of_order_t *ooo_find(iap2_link_t *l, uint8_t seq)
{
    for (int i = 0; i < MAX_OUT_OF_ORDER; i++) {
        if (l->ooo[i].used && l->ooo[i].seq == seq) {
            return &l->ooo[i];
        }
    }
    return NULL;
}

static void accept_sequence(iap2_link_t *l, uint8_t seq, uint8_t session, const uint8_t *payload, size_t len)
{
    uint8_t distance = (uint8_t)(seq - l->ack);
    if (distance == 1) {
        l->ack = seq;
        deliver(l, session, payload, len);
        out_of_order_t *next;
        while (l->state != IAP2_LINK_DEAD && (next = ooo_find(l, (uint8_t)(l->ack + 1))) != NULL) {
            l->ack = (uint8_t)(l->ack + 1);
            uint8_t *data = next->data;
            uint16_t data_len = next->len;
            uint8_t data_session = next->session;
            next->used = false;
            next->data = NULL;
            l->ooo_count--;
            deliver(l, data_session, data, data_len);
            free(data);
        }
        if (l->state != IAP2_LINK_DEAD) {
            send_ack(l);
        }
    } else if (distance > 1 && distance < 128 && l->ooo_count < MAX_OUT_OF_ORDER) {
        out_of_order_t *slot = ooo_find(l, seq);
        if (slot == NULL) {
            for (int i = 0; i < MAX_OUT_OF_ORDER; i++) {
                if (!l->ooo[i].used) {
                    slot = &l->ooo[i];
                    slot->used = true;
                    l->ooo_count++;
                    break;
                }
            }
        } else {
            free(slot->data);
        }
        if (slot == NULL) {
            return; // cannot happen while ooo_count < MAX_OUT_OF_ORDER
        }
        slot->data = malloc(len ? len : 1);
        if (slot->data == NULL) {
            fail(l, "out of memory buffering an out-of-order packet");
            return;
        }
        memcpy(slot->data, payload, len);
        slot->len = (uint16_t)len;
        slot->seq = seq;
        slot->session = session;

        // DIFF: the C# loop counts with an int and never terminates when the gap wraps past 255.
        uint8_t missing[128];
        size_t count = 0;
        for (uint8_t expected = (uint8_t)(l->ack + 1); expected != seq && count < sizeof(missing); expected++) {
            missing[count++] = expected;
        }
        write_packet(l, CTRL_EAK, l->seq, l->ack, 0, missing, count, true);
    } else if (distance == 0 || distance >= 128) {
        // DIFF: a duplicate means the peer missed our ACK; re-acknowledge instead of staying silent.
        send_ack(l);
    }
}

static void handle_packet(iap2_link_t *l, const uint8_t *packet, size_t length)
{
    if (!checksum_is_zero(packet, 9)) {
        IAP2_LOGD(TAG, "header checksum mismatch, dropped");
        return;
    }
    int payload_len = (int)length - 10;
    if (payload_len > 0 && !checksum_is_zero(packet + 9, (size_t)payload_len + 1)) {
        IAP2_LOGD(TAG, "payload checksum mismatch, dropped");
        return;
    }

    uint8_t control = packet[4];
    uint8_t seq = packet[5];
    uint8_t acknowledge = packet[6];
    uint8_t session = packet[7];
    const uint8_t *payload = payload_len > 0 ? packet + 9 : NULL;
    size_t plen = payload_len > 0 ? (size_t)payload_len : 0;

    IAP2_LOGD(TAG, "rx ctrl=0x%02X seq=%u ack=%u sid=%u len=%u", control, seq, acknowledge, session,
              (unsigned)plen);

    if (control & CTRL_RST) {
        fail(l, "the device reset the iAP2 link");
        return;
    }

    if (control & CTRL_SYN) {
        if (payload == NULL || plen < 10 || payload[0] != 1) {
            fail(l, "invalid iAP2 sync parameters");
            return;
        }
        int outgoing = payload[1];
        l->max_outgoing = outgoing < 1 ? 1 : (outgoing > MAX_PENDING ? MAX_PENDING : outgoing);
        int max_len = (payload[2] << 8) | payload[3];
        l->max_length = max_len < 64 ? 64 : max_len;
        int timeout = (payload[4] << 8) | payload[5];
        l->timeout_ms = timeout < 50 ? 50 : timeout;
        if (plen > 8) {
            l->max_retries = payload[8] < 1 ? 1 : payload[8];
        }
        l->ack = seq;
        send_ack(l);
        IAP2_LOGI(TAG, "peer SYN: outstanding=%d max_len=%d timeout=%dms retries=%d", l->max_outgoing,
                  l->max_length, l->timeout_ms, l->max_retries);
        if (l->state == IAP2_LINK_DEAD) {
            return;
        }
    }

    if (control & CTRL_ACK) {
        complete_pending(l, acknowledge);
        if (l->state == IAP2_LINK_NEGOTIATE) {
            l->state = IAP2_LINK_NORMAL;
            IAP2_LOGI(TAG, "link ready");
            if (l->cbs.on_ready) {
                l->cbs.on_ready(l->cbs.ctx);
            }
        }
        flush(l);
        if (l->state == IAP2_LINK_DEAD) {
            return;
        }
    }

    if ((control & CTRL_EAK) && payload != NULL) {
        for (size_t i = 0; i < plen; i++) {
            for (int j = 0; j < l->pending_count; j++) {
                pending_t *p = &l->pending[j];
                if (p->seq == payload[i]) {
                    write_packet(l, CTRL_ACK, p->seq, l->ack, p->session, p->data, p->len, true);
                    break;
                }
            }
        }
        return;
    }

    if ((control & (uint8_t)~CTRL_ACK) == 0 && payload != NULL) {
        accept_sequence(l, seq, session, payload, plen);
    }
}

static void process(iap2_link_t *l)
{
    if (l->state == IAP2_LINK_DETECT) {
        if (l->rx_len < sizeof(MARKER)) {
            return;
        }
        if (memcmp(l->rx, MARKER, sizeof(MARKER)) != 0) {
            fail(l, "the device did not answer the iAP2 detect marker");
            return;
        }
        consume_rx(l, sizeof(MARKER));
        if (!l->initiate) {
            write_raw(l, MARKER, sizeof(MARKER));
        }
        l->state = IAP2_LINK_NEGOTIATE;
        l->started_at = iap2_now_ms();
        IAP2_LOGI(TAG, "marker exchanged, negotiating");
        send_sync(l);
    }

    while (l->state != IAP2_LINK_DEAD && l->rx_len >= 9) {
        if (l->rx_len >= sizeof(MARKER) && memcmp(l->rx, MARKER, sizeof(MARKER)) == 0) {
            consume_rx(l, sizeof(MARKER));
            continue;
        }
        if (l->rx[0] != 0xFF || l->rx[1] != 0x5A) {
            consume_rx(l, 1);
            continue;
        }
        size_t length = ((size_t)l->rx[2] << 8) | l->rx[3];
        if (length < 9) {
            fail(l, "invalid iAP2 packet length");
            return;
        }
        if (l->rx_len < length) {
            return;
        }
        // handle_packet never touches rx, so the packet can be read in place and consumed after.
        handle_packet(l, l->rx, length);
        consume_rx(l, length);
    }
}

/* ---- public API ---------------------------------------------------------------------- */

iap2_link_t *iap2_link_create(const iap2_link_cbs_t *cbs, bool initiate)
{
    if (cbs == NULL || cbs->write == NULL) {
        return NULL;
    }
    iap2_link_t *l = calloc(1, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }
    l->mutex = iap2_mutex_create();
    if (l->mutex == NULL) {
        free(l);
        return NULL;
    }
    l->cbs = *cbs;
    l->initiate = initiate;
    l->state = IAP2_LINK_DETECT;
    l->max_outgoing = 4;
    l->max_length = 4000;
    l->timeout_ms = 500;
    l->max_retries = 4;
    return l;
}

void iap2_link_destroy(iap2_link_t *l)
{
    if (l == NULL) {
        return;
    }
    for (int i = 0; i < l->pending_count; i++) {
        free(l->pending[i].data);
    }
    for (int i = 0; i < l->queue_count; i++) {
        free(l->queue[(l->queue_head + i) % MAX_QUEUE].data);
    }
    for (int i = 0; i < MAX_OUT_OF_ORDER; i++) {
        free(l->ooo[i].data);
    }
    free(l->rx);
    free(l->csm);
    iap2_mutex_destroy(l->mutex);
    free(l);
}

void iap2_link_start(iap2_link_t *l)
{
    iap2_mutex_lock(l->mutex);
    l->started = true;
    l->started_at = iap2_now_ms();
    if (l->initiate) {
        write_raw(l, MARKER, sizeof(MARKER));
        l->last_marker_at = l->started_at;
    }
    iap2_mutex_unlock(l->mutex);
}

void iap2_link_receive(iap2_link_t *l, const uint8_t *data, size_t len)
{
    iap2_mutex_lock(l->mutex);
    if (l->state != IAP2_LINK_DEAD && len > 0) {
        l->bytes_in += (uint32_t)len;
        if (!grow(&l->rx, &l->rx_cap, l->rx_len + len, MAX_RX_BUFFER)) {
            fail(l, "receive buffer overflow");
        } else {
            memcpy(l->rx + l->rx_len, data, len);
            l->rx_len += len;
            process(l);
        }
    }
    iap2_mutex_unlock(l->mutex);
}

void iap2_link_tick(iap2_link_t *l)
{
    iap2_mutex_lock(l->mutex);
    if (!l->started || l->state == IAP2_LINK_DEAD) {
        iap2_mutex_unlock(l->mutex);
        return;
    }
    int64_t now = iap2_now_ms();
    switch (l->state) {
    case IAP2_LINK_DETECT:
        if (now - l->started_at > 15000) {
            fail(l, "iAP2 detect timed out");
        } else if (l->initiate && now - l->last_marker_at > 1000) {
            write_raw(l, MARKER, sizeof(MARKER));
            l->last_marker_at = now;
        }
        break;

    case IAP2_LINK_NEGOTIATE:
        if (now - l->started_at > 20000) {
            fail(l, "iAP2 negotiation timed out");
        } else if (now - l->last_sync_at > 500) {
            send_sync(l);
        }
        break;

    case IAP2_LINK_NORMAL:
        for (int i = 0; i < l->pending_count && l->state != IAP2_LINK_DEAD; i++) {
            pending_t *p = &l->pending[i];
            if (now - p->sent_at < l->timeout_ms) {
                continue;
            }
            if (++p->retries > l->max_retries) {
                fail(l, "iAP2 acknowledge timed out");
                break;
            }
            p->sent_at = now;
            IAP2_LOGD(TAG, "retransmit seq=%u (try %d)", p->seq, p->retries);
            write_packet(l, CTRL_ACK, p->seq, l->ack, p->session, p->data, p->len, true);
        }
        break;

    case IAP2_LINK_DEAD:
        break;
    }
    iap2_mutex_unlock(l->mutex);
}

int iap2_link_send_raw(iap2_link_t *l, const uint8_t *data, size_t len, uint8_t session)
{
    int result = 0;
    iap2_mutex_lock(l->mutex);
    if (l->state == IAP2_LINK_DEAD) {
        result = -1;
        goto out;
    }
    size_t chunk = l->max_length - 10 > 64 ? (size_t)(l->max_length - 10) : 64;
    size_t chunks = len == 0 ? 0 : (len + chunk - 1) / chunk;
    if ((size_t)l->queue_count + chunks > MAX_QUEUE) {
        IAP2_LOGW(TAG, "send queue full, dropping %u bytes", (unsigned)len);
        result = -2;
        goto out;
    }
    for (size_t offset = 0; offset < len; offset += chunk) {
        size_t size = len - offset < chunk ? len - offset : chunk;
        uint8_t *copy = malloc(size);
        if (copy == NULL) {
            result = -3;
            goto out;
        }
        memcpy(copy, data + offset, size);
        queued_t *q = &l->queue[(l->queue_head + l->queue_count) % MAX_QUEUE];
        q->session = session;
        q->data = copy;
        q->len = (uint16_t)size;
        l->queue_count++;
    }
    flush(l);
out:
    iap2_mutex_unlock(l->mutex);
    return result;
}

int iap2_link_send_csm(iap2_link_t *l, uint16_t message_id, const uint8_t *params, size_t params_len)
{
    iap2_buf_t buf;
    iap2_buf_init(&buf);
    int result = -3;
    if (iap2_csm_encode(&buf, message_id, params, params_len)) {
        result = iap2_link_send_raw(l, buf.data, buf.len, IAP2_SESSION_CONTROL);
    }
    iap2_buf_free(&buf);
    return result;
}

iap2_link_state_t iap2_link_state(iap2_link_t *l)
{
    iap2_mutex_lock(l->mutex);
    iap2_link_state_t s = l->state;
    iap2_mutex_unlock(l->mutex);
    return s;
}

void iap2_link_stats(iap2_link_t *l, iap2_link_stats_t *out)
{
    iap2_mutex_lock(l->mutex);
    out->bytes_in = l->bytes_in;
    out->bytes_out = l->bytes_out;
    out->csm_messages = l->csm_messages;
    out->max_outgoing = l->max_outgoing;
    out->max_length = l->max_length;
    out->timeout_ms = l->timeout_ms;
    out->max_retries = l->max_retries;
    iap2_mutex_unlock(l->mutex);
}

const char *iap2_link_state_name(iap2_link_state_t state)
{
    switch (state) {
    case IAP2_LINK_DETECT:
        return "detect";
    case IAP2_LINK_NEGOTIATE:
        return "negotiate";
    case IAP2_LINK_NORMAL:
        return "normal";
    case IAP2_LINK_DEAD:
        return "dead";
    }
    return "?";
}
