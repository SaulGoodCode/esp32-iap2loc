// Host unit tests for the iAP2 core (link layer + CSM codec). They play the iPhone side of the
// link byte by byte, so the protocol logic can be checked without an ESP32 or an iPhone.
//
//   cc -std=c11 -Wall -Wextra -Werror -I../../components/iap2/include test_iap2.c ../../components/iap2/iap2_*.c -o test_iap2
//   ./test_iap2
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <math.h>

#include "iap2_csm.h"
#include "iap2_identification.h"
#include "iap2_link.h"
#include "iap2_mfi.h"
#include "iap2_nmea.h"
#include "iap2_port.h"
#include "iap2_session.h"

static int g_failures;
static int g_checks;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        g_checks++;                                                                    \
        if (!(cond)) {                                                                 \
            g_failures++;                                                              \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
        }                                                                              \
    } while (0)

/* ---- fake transport + callbacks -------------------------------------------------------- */

#define MAX_WRITES 64

typedef struct {
    uint8_t data[1024];
    size_t len;
} write_t;

typedef struct {
    write_t writes[MAX_WRITES];
    int write_count;
    int ready_calls;
    int fail_calls;
    char fail_reason[128];
    int csm_count;
    uint16_t csm_ids[16];
    size_t csm_param_len[16];
} fake_t;

static fake_t F;

static int fake_write(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    if (F.write_count < MAX_WRITES && len <= sizeof(F.writes[0].data)) {
        memcpy(F.writes[F.write_count].data, data, len);
        F.writes[F.write_count].len = len;
    }
    F.write_count++;
    return 0;
}

static void fake_ready(void *ctx)
{
    (void)ctx;
    F.ready_calls++;
}

static iap2_session_t *g_session; /* when set, control messages are also routed to it */

static void fake_csm(void *ctx, uint16_t id, const uint8_t *params, size_t len)
{
    (void)ctx;
    if (F.csm_count < 16) {
        F.csm_ids[F.csm_count] = id;
        F.csm_param_len[F.csm_count] = len;
    }
    F.csm_count++;
    if (g_session) {
        iap2_session_on_csm(g_session, id, params, len);
    }
}

static void fake_fail(void *ctx, const char *reason)
{
    (void)ctx;
    F.fail_calls++;
    snprintf(F.fail_reason, sizeof(F.fail_reason), "%s", reason);
}

static iap2_link_t *new_link(void)
{
    memset(&F, 0, sizeof(F));
    iap2_host_clock_ms = 1000;
    iap2_link_cbs_t cbs = {
        .write = fake_write, .on_ready = fake_ready, .on_csm = fake_csm, .on_fail = fake_fail};
    return iap2_link_create(&cbs, true);
}

static const write_t *last_write(void)
{
    return F.write_count > 0 ? &F.writes[F.write_count - 1] : NULL;
}

/* ---- packet helpers (the "iPhone" side) ------------------------------------------------ */

static const uint8_t MARKER[6] = {0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10};

static uint8_t cks(const uint8_t *p, size_t n)
{
    unsigned s = 0;
    for (size_t i = 0; i < n; i++) {
        s += p[i];
    }
    return (uint8_t)(-(int)(s & 0xFF));
}

static size_t make_packet(uint8_t *out, uint8_t ctrl, uint8_t seq, uint8_t ack, uint8_t sess,
                          const uint8_t *payload, size_t plen)
{
    size_t len = plen ? plen + 10 : 9;
    out[0] = 0xFF;
    out[1] = 0x5A;
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    out[4] = ctrl;
    out[5] = seq;
    out[6] = ack;
    out[7] = sess;
    out[8] = cks(out, 8);
    if (plen) {
        memcpy(out + 9, payload, plen);
        out[len - 1] = cks(payload, plen);
    }
    return len;
}

static void feed_packet(iap2_link_t *l, uint8_t ctrl, uint8_t seq, uint8_t ack, uint8_t sess,
                        const uint8_t *payload, size_t plen)
{
    uint8_t buf[1100];
    size_t n = make_packet(buf, ctrl, seq, ack, sess, payload, plen);
    iap2_link_receive(l, buf, n);
}

static bool packet_ok(const write_t *w)
{
    if (w == NULL || w->len < 9 || w->data[0] != 0xFF || w->data[1] != 0x5A) {
        return false;
    }
    size_t len = ((size_t)w->data[2] << 8) | w->data[3];
    if (len != w->len || cks(w->data, 8) != w->data[8]) {
        return false;
    }
    if (len > 9 && cks(w->data + 9, len - 10) != w->data[len - 1]) {
        return false;
    }
    return true;
}

/* Peer SYN: maxOutstanding 2, maxLen 200, timeout 1000 ms, retries 3. */
static const uint8_t PEER_SYN[] = {1, 2, 0, 200, 0x03, 0xE8, 0, 100, 3, 3, 10, 0, 2};

/** Runs marker → SYN → peer SYN/ACK. The peer's first sequence number is `peer_seq`. */
static iap2_link_t *negotiated_link(uint8_t peer_seq)
{
    iap2_link_t *l = new_link();
    iap2_link_start(l);
    iap2_link_receive(l, MARKER, sizeof(MARKER));
    feed_packet(l, 0xC0, peer_seq, 0, 0, PEER_SYN, sizeof(PEER_SYN));
    return l;
}

static void csm_bytes(iap2_buf_t *out, uint16_t id, uint16_t param_id, size_t param_len)
{
    iap2_buf_t params;
    iap2_buf_init(&params);
    uint8_t *zeros = calloc(1, param_len ? param_len : 1);
    iap2_param(&params, param_id, zeros, param_len);
    free(zeros);
    iap2_buf_init(out);
    iap2_csm_encode(out, id, params.data, params.len);
    iap2_buf_free(&params);
}

/* ---- tests ---------------------------------------------------------------------------- */

static void test_detect_and_negotiate(void)
{
    puts("detect + negotiate");
    iap2_link_t *l = new_link();
    iap2_link_start(l);
    CHECK(F.write_count == 1);
    CHECK(F.writes[0].len == 6 && memcmp(F.writes[0].data, MARKER, 6) == 0);

    iap2_host_clock_ms += 500;
    iap2_link_tick(l);
    CHECK(F.write_count == 1); // not yet
    iap2_host_clock_ms += 600;
    iap2_link_tick(l);
    CHECK(F.write_count == 2); // marker repeated after 1 s

    iap2_link_receive(l, MARKER, 3); // split marker
    CHECK(iap2_link_state(l) == IAP2_LINK_DETECT);
    iap2_link_receive(l, MARKER + 3, 3);
    CHECK(iap2_link_state(l) == IAP2_LINK_NEGOTIATE);
    const write_t *syn = last_write();
    CHECK(packet_ok(syn));
    CHECK(syn->data[4] == 0x80);
    CHECK(syn->len == 19 + 10);
    CHECK(syn->data[9] == 1 && syn->data[10] == 4); // version 1, 4 outstanding

    int before = F.write_count;
    iap2_host_clock_ms += 501;
    iap2_link_tick(l);
    CHECK(F.write_count == before + 1); // SYN repeated
    CHECK(last_write()->data[4] == 0x80);

    feed_packet(l, 0xC0, 0x30, 0, 0, PEER_SYN, sizeof(PEER_SYN));
    CHECK(iap2_link_state(l) == IAP2_LINK_NORMAL);
    CHECK(F.ready_calls == 1);
    const write_t *ack = last_write();
    CHECK(packet_ok(ack) && ack->len == 9 && ack->data[4] == 0x40 && ack->data[6] == 0x30);

    iap2_link_stats_t st;
    iap2_link_stats(l, &st);
    CHECK(st.max_outgoing == 2 && st.max_length == 200 && st.timeout_ms == 1000 && st.max_retries == 3);
    iap2_link_destroy(l);
}

static void test_bad_marker_fails(void)
{
    puts("bad marker");
    iap2_link_t *l = new_link();
    iap2_link_start(l);
    const uint8_t junk[6] = {1, 2, 3, 4, 5, 6};
    iap2_link_receive(l, junk, 6);
    CHECK(iap2_link_state(l) == IAP2_LINK_DEAD);
    CHECK(F.fail_calls == 1);
    iap2_link_destroy(l);
}

static void test_detect_timeout(void)
{
    puts("detect timeout");
    iap2_link_t *l = new_link();
    iap2_link_start(l);
    iap2_host_clock_ms += 15001;
    iap2_link_tick(l);
    CHECK(iap2_link_state(l) == IAP2_LINK_DEAD);
    CHECK(strstr(F.fail_reason, "detect") != NULL);
    iap2_link_destroy(l);
}

static void test_receive_csm(void)
{
    puts("receive control message");
    iap2_link_t *l = negotiated_link(0x30);
    iap2_buf_t m;
    csm_bytes(&m, 0x1D00, 0, 0);
    feed_packet(l, 0x40, 0x31, 0, 10, m.data, m.len);
    CHECK(F.csm_count == 1 && F.csm_ids[0] == 0x1D00 && F.csm_param_len[0] == 4);
    CHECK(last_write()->data[4] == 0x40 && last_write()->data[6] == 0x31);
    iap2_buf_free(&m);

    // A message split across two link packets is delivered once, after the second half.
    csm_bytes(&m, 0xAA02, 0, 32);
    size_t half = m.len / 2;
    feed_packet(l, 0x40, 0x32, 0, 10, m.data, half);
    CHECK(F.csm_count == 1);
    feed_packet(l, 0x40, 0x33, 0, 10, m.data + half, m.len - half);
    CHECK(F.csm_count == 2 && F.csm_ids[1] == 0xAA02 && F.csm_param_len[1] == 36);
    iap2_buf_free(&m);

    // Other sessions are acknowledged but not delivered as CSM.
    const uint8_t ea[3] = {1, 2, 3};
    feed_packet(l, 0x40, 0x34, 0, 11, ea, 3);
    CHECK(F.csm_count == 2);
    CHECK(last_write()->data[6] == 0x34);
    iap2_link_destroy(l);
}

static void test_garbage_and_checksums(void)
{
    puts("garbage + checksum");
    iap2_link_t *l = negotiated_link(0x10);
    iap2_buf_t m;
    csm_bytes(&m, 0x1D00, 0, 0);

    uint8_t buf[64];
    size_t n = make_packet(buf, 0x40, 0x11, 0, 10, m.data, m.len);
    uint8_t stream[80] = {0x00, 0x12, 0xFF, 0x00};
    memcpy(stream + 4, buf, n);
    iap2_link_receive(l, stream, n + 4); // leading junk is skipped
    CHECK(F.csm_count == 1);

    n = make_packet(buf, 0x40, 0x12, 0, 10, m.data, m.len);
    buf[n - 1] ^= 0x01; // corrupt payload checksum
    iap2_link_receive(l, buf, n);
    CHECK(F.csm_count == 1);
    CHECK(iap2_link_state(l) == IAP2_LINK_NORMAL);
    iap2_buf_free(&m);
    iap2_link_destroy(l);
}

static void test_send_window_and_retransmit(void)
{
    puts("send window + retransmit");
    iap2_link_t *l = negotiated_link(0x30);
    int base = F.write_count;

    // 300-byte parameter → 310-byte CSM → chunks of 190 + 120 (peer max length 200).
    iap2_buf_t params;
    iap2_buf_init(&params);
    uint8_t blob[300] = {0};
    iap2_param(&params, 0, blob, sizeof(blob));
    CHECK(iap2_link_send_csm(l, 0xAA01, params.data, params.len) == 0);
    CHECK(F.write_count == base + 2);
    CHECK(packet_ok(&F.writes[base]) && F.writes[base].len == 200 && F.writes[base].data[5] == 1);
    CHECK(packet_ok(&F.writes[base + 1]) && F.writes[base + 1].len == 130 && F.writes[base + 1].data[5] == 2);
    CHECK(F.writes[base].data[7] == 10);

    // Window of 2 is full: the next message waits.
    CHECK(iap2_link_send_csm(l, 0xAA03, NULL, 0) == 0);
    CHECK(F.write_count == base + 2);

    // Peer acknowledges seq 1 → seq 3 goes out.
    feed_packet(l, 0x40, 0x30, 1, 0, NULL, 0);
    CHECK(F.write_count == base + 3);
    CHECK(F.writes[base + 2].data[5] == 3);

    // EAK asking for seq 2 → resent immediately.
    const uint8_t missing[1] = {2};
    feed_packet(l, 0x20, 0x30, 1, 0, missing, 1);
    CHECK(F.write_count == base + 4 && F.writes[base + 3].data[5] == 2);

    // Timeout retransmits both outstanding packets; after 3 retries the link dies.
    for (int i = 0; i < 3; i++) {
        iap2_host_clock_ms += 1001;
        iap2_link_tick(l);
    }
    CHECK(iap2_link_state(l) == IAP2_LINK_NORMAL);
    iap2_host_clock_ms += 1001;
    iap2_link_tick(l);
    CHECK(iap2_link_state(l) == IAP2_LINK_DEAD);
    CHECK(strstr(F.fail_reason, "acknowledge") != NULL);
    CHECK(iap2_link_send_csm(l, 0x1D01, NULL, 0) != 0);

    iap2_buf_free(&params);
    iap2_link_destroy(l);
}

static void test_out_of_order(void)
{
    puts("out of order");
    iap2_link_t *l = negotiated_link(0x40);
    iap2_buf_t a, b;
    csm_bytes(&a, 0x1D00, 0, 0);
    csm_bytes(&b, 0x1D02, 0, 0);

    feed_packet(l, 0x40, 0x42, 0, 10, b.data, b.len); // 0x41 missing
    CHECK(F.csm_count == 0);
    const write_t *eak = last_write();
    CHECK(packet_ok(eak) && eak->data[4] == 0x20 && eak->len == 11 && eak->data[9] == 0x41);

    feed_packet(l, 0x40, 0x41, 0, 10, a.data, a.len);
    CHECK(F.csm_count == 2 && F.csm_ids[0] == 0x1D00 && F.csm_ids[1] == 0x1D02);
    CHECK(last_write()->data[4] == 0x40 && last_write()->data[6] == 0x42);

    // Duplicate → re-acknowledged, not delivered again.
    int before = F.write_count;
    feed_packet(l, 0x40, 0x42, 0, 10, b.data, b.len);
    CHECK(F.csm_count == 2);
    CHECK(F.write_count == before + 1 && last_write()->data[6] == 0x42);

    iap2_buf_free(&a);
    iap2_buf_free(&b);
    iap2_link_destroy(l);
}

static void test_eak_wraparound(void)
{
    puts("EAK across sequence wrap");
    iap2_link_t *l = negotiated_link(254); // next expected 255
    iap2_buf_t m;
    csm_bytes(&m, 0x1D00, 0, 0);
    feed_packet(l, 0x40, 1, 0, 10, m.data, m.len); // 255 and 0 missing
    const write_t *eak = last_write();
    CHECK(packet_ok(eak) && eak->data[4] == 0x20 && eak->len == 12);
    CHECK(eak->data[9] == 255 && eak->data[10] == 0);
    iap2_buf_free(&m);
    iap2_link_destroy(l);
}

static void test_reset(void)
{
    puts("peer reset");
    iap2_link_t *l = negotiated_link(1);
    feed_packet(l, 0x10, 2, 0, 0, NULL, 0);
    CHECK(iap2_link_state(l) == IAP2_LINK_DEAD && F.fail_calls == 1);
    iap2_link_destroy(l);
}

static void test_csm_codec(void)
{
    puts("csm codec");
    iap2_buf_t p;
    iap2_buf_init(&p);
    iap2_param_str(&p, 0, "esp");
    iap2_param_u16(&p, 1, 0x1234);
    size_t g = iap2_group_begin(&p, 17);
    iap2_param_u8(&p, 0, 7);
    iap2_param_void(&p, 1);
    iap2_group_end(&p, g);
    iap2_param_u8(&p, 1, 0x55); // duplicate id: later wins

    // str: 4+4, u16: 4+2, group: 4 + (4+1) + 4, u8: 4+1
    CHECK(p.len == 8 + 6 + 13 + 5);
    CHECK(iap2_params_valid(p.data, p.len));

    const uint8_t *d;
    size_t n;
    CHECK(iap2_param_find(p.data, p.len, 0, &d, &n) && n == 4 && memcmp(d, "esp", 4) == 0);
    CHECK(iap2_param_find(p.data, p.len, 1, &d, &n) && n == 1 && d[0] == 0x55);
    CHECK(iap2_param_find(p.data, p.len, 17, &d, &n) && n == 9);
    CHECK(iap2_params_valid(d, n));
    CHECK(!iap2_param_find(p.data, p.len, 99, &d, &n));

    iap2_buf_t m;
    iap2_buf_init(&m);
    CHECK(iap2_csm_encode(&m, 0x1D01, p.data, p.len));
    CHECK(m.len == p.len + 6 && m.data[0] == 0x40 && m.data[1] == 0x40);
    CHECK(((m.data[2] << 8) | m.data[3]) == (int)m.len);
    CHECK(m.data[4] == 0x1D && m.data[5] == 0x01);

    const uint8_t bad[] = {0x00, 0x09, 0x00, 0x01, 0xAA}; // claims 9 bytes, has 5
    CHECK(!iap2_params_valid(bad, sizeof(bad)));

    iap2_buf_free(&m);
    iap2_buf_free(&p);
}

/* 0x1D01 parameters produced by an independent Python port of catgo's Wire.identification()
 * for serial seed 12 34 56 78 9A BC and Bluetooth address 24:0A:C4:11:22:33. */
static const uint8_t GOLDEN_IDENTIFICATION[] = {
    0x00, 0x12, 0x00, 0x00, 0x69, 0x41, 0x50, 0x32, 0x20, 0x4C, 0x6F, 0x63, 0x20, 0x39, 0x41, 0x42,
    0x43, 0x00, 0x00, 0x0B, 0x00, 0x01, 0x4C, 0x6F, 0x63, 0x31, 0x2C, 0x31, 0x00, 0x00, 0x10, 0x00,
    0x02, 0x63, 0x61, 0x72, 0x70, 0x6C, 0x61, 0x79, 0x2D, 0x6C, 0x6F, 0x63, 0x00, 0x00, 0x13, 0x00,
    0x03, 0x4C, 0x43, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x41, 0x42, 0x43, 0x00,
    0x00, 0x0A, 0x00, 0x04, 0x30, 0x2E, 0x31, 0x2E, 0x30, 0x00, 0x00, 0x08, 0x00, 0x05, 0x31, 0x2E,
    0x30, 0x00, 0x00, 0x0A, 0x00, 0x06, 0xAA, 0x01, 0xAA, 0x03, 0xFF, 0xFB, 0x00, 0x10, 0x00, 0x07,
    0xAA, 0x00, 0xAA, 0x02, 0xAA, 0x04, 0xAA, 0x05, 0xFF, 0xFA, 0xFF, 0xFC, 0x00, 0x05, 0x00, 0x08,
    0x00, 0x00, 0x06, 0x00, 0x09, 0x00, 0x14, 0x00, 0x07, 0x00, 0x0C, 0x65, 0x6E, 0x00, 0x00, 0x07,
    0x00, 0x0D, 0x65, 0x6E, 0x00, 0x00, 0x2E, 0x00, 0x11, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x09, 0x00, 0x01, 0x62, 0x6C, 0x75, 0x65, 0x00, 0x00, 0x04, 0x00, 0x02, 0x00, 0x0A, 0x00, 0x03,
    0x24, 0x0A, 0xC4, 0x11, 0x22, 0x33, 0x00, 0x09, 0x00, 0x04, 0x62, 0x6C, 0x75, 0x65, 0x00, 0x00,
    0x04, 0x00, 0x05, 0x00, 0x24, 0x00, 0x16, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x00,
    0x01, 0x69, 0x41, 0x50, 0x32, 0x20, 0x4C, 0x6F, 0x63, 0x20, 0x39, 0x41, 0x42, 0x43, 0x00, 0x00,
    0x04, 0x00, 0x11, 0x00, 0x04, 0x00, 0x12,
};

static const uint8_t SEED[6] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
static const uint8_t MAC[6] = {0x24, 0x0A, 0xC4, 0x11, 0x22, 0x33};

static void test_identity(void)
{
    puts("identity defaults + rotation");
    iap2_identity_t id;
    iap2_identity_init(&id, NULL, NULL, NULL, SEED);
    CHECK(strcmp(id.serial, "LC123456789ABC") == 0);
    CHECK(strcmp(id.name, "iAP2 Loc 9ABC") == 0);
    CHECK(strcmp(id.model, "Loc1,1") == 0 && strcmp(id.manufacturer, "carplay-loc") == 0);
    CHECK(strcmp(id.firmware, "0.1.0") == 0 && strcmp(id.hardware, "1.0") == 0);

    iap2_identity_init(&id, "", "", "", NULL);
    CHECK(strcmp(id.serial, "LOC000000001") == 0 && strcmp(id.name, "iAP2 Loc") == 0);

    iap2_identity_init(&id, "My GPS", "M1", "acme", SEED);
    CHECK(strcmp(id.name, "My GPS 9ABC") == 0 && strcmp(id.model, "M1") == 0);
}

static void test_identification_golden(void)
{
    puts("identification bytes match the reference");
    iap2_identity_t id;
    iap2_identity_init(&id, NULL, NULL, NULL, SEED);
    iap2_buf_t b;
    iap2_buf_init(&b);
    CHECK(iap2_identification_build(&b, &id, MAC));
    CHECK(b.len == sizeof(GOLDEN_IDENTIFICATION));
    CHECK(b.len == sizeof(GOLDEN_IDENTIFICATION) && memcmp(b.data, GOLDEN_IDENTIFICATION, b.len) == 0);
    if (b.len == sizeof(GOLDEN_IDENTIFICATION)) {
        for (size_t i = 0; i < b.len; i++) {
            if (b.data[i] != GOLDEN_IDENTIFICATION[i]) {
                printf("  first difference at byte %zu: 0x%02X vs 0x%02X\n", i, b.data[i],
                       GOLDEN_IDENTIFICATION[i]);
                break;
            }
        }
    }
    CHECK(iap2_params_valid(b.data, b.len));
    const uint8_t *d;
    size_t n;
    CHECK(iap2_param_find(b.data, b.len, 17, &d, &n) && iap2_params_valid(d, n));
    const uint8_t *mac;
    size_t mac_len;
    CHECK(iap2_param_find(d, n, 3, &mac, &mac_len) && mac_len == 6 && memcmp(mac, MAC, 6) == 0);
    CHECK(iap2_identification_reject_hint(17) != NULL && iap2_identification_reject_hint(3) == NULL);

    // Rebuilding into the same buffer resets it.
    CHECK(iap2_identification_build(&b, &id, MAC) && b.len == sizeof(GOLDEN_IDENTIFICATION));
    iap2_buf_free(&b);
}

static void test_session_answers_start_identification(void)
{
    puts("session answers 0x1D00 over the link");
    iap2_link_t *l = negotiated_link(0x20);
    iap2_identity_t id;
    iap2_identity_init(&id, NULL, NULL, NULL, SEED);
    g_session = iap2_session_create(l, &id, MAC, NULL, 0, NULL);
    iap2_session_on_ready(g_session);
    int base = F.write_count;

    iap2_buf_t m;
    csm_bytes(&m, 0x1D00, 0, 0);
    feed_packet(l, 0x40, 0x21, 0, 10, m.data, m.len);
    iap2_buf_free(&m);

    // Expect: our ACK for 0x21, then the 221-byte CSM split as 190 + 31 (peer max length 200).
    uint8_t joined[512];
    size_t joined_len = 0;
    int data_packets = 0;
    for (int i = base; i < F.write_count; i++) {
        const write_t *w = &F.writes[i];
        CHECK(packet_ok(w));
        if (w->len > 9 && w->data[7] == 10) {
            memcpy(joined + joined_len, w->data + 9, w->len - 10);
            joined_len += w->len - 10;
            data_packets++;
        }
    }
    CHECK(data_packets == 2);
    CHECK(joined_len == 6 + sizeof(GOLDEN_IDENTIFICATION));
    CHECK(joined[0] == 0x40 && joined[1] == 0x40 && joined[4] == 0x1D && joined[5] == 0x01);
    CHECK(((joined[2] << 8) | joined[3]) == (int)joined_len);
    CHECK(joined_len == 6 + sizeof(GOLDEN_IDENTIFICATION) &&
          memcmp(joined + 6, GOLDEN_IDENTIFICATION, sizeof(GOLDEN_IDENTIFICATION)) == 0);

    iap2_session_status_t st;
    iap2_session_status(g_session, &st);
    CHECK(st.identification_started && !st.identified);

    // Peer acks both, then accepts.
    feed_packet(l, 0x40, 0x21, 2, 0, NULL, 0);
    iap2_buf_init(&m);
    iap2_csm_encode(&m, 0x1D02, NULL, 0);
    feed_packet(l, 0x40, 0x22, 2, 10, m.data, m.len);
    iap2_buf_free(&m);
    iap2_session_status(g_session, &st);
    CHECK(st.identified && !st.identification_rejected);

    iap2_session_destroy(g_session);
    g_session = NULL;
    iap2_link_destroy(l);
}

static void test_session_rejection(void)
{
    puts("session logs a rejection");
    iap2_link_t *l = negotiated_link(0x50);
    iap2_identity_t id;
    iap2_identity_init(&id, NULL, NULL, NULL, SEED);
    g_session = iap2_session_create(l, &id, MAC, NULL, 0, NULL);

    iap2_buf_t p, m;
    iap2_buf_init(&p);
    iap2_param_void(&p, 17);
    iap2_param_void(&p, 6);
    iap2_buf_init(&m);
    iap2_csm_encode(&m, 0x1D03, p.data, p.len);
    feed_packet(l, 0x40, 0x51, 0, 10, m.data, m.len);
    iap2_session_status_t st;
    iap2_session_status(g_session, &st);
    CHECK(st.identification_rejected && !st.identified);
    CHECK(iap2_link_state(l) == IAP2_LINK_NORMAL);

    iap2_buf_free(&p);
    iap2_buf_free(&m);
    iap2_session_destroy(g_session);
    g_session = NULL;
    iap2_link_destroy(l);
}

static void test_mfi_low_s(void)
{
    puts("MFi low-S packing");
    // r is a fixed 0x00..0x1F; it must pass through to out[0..31] untouched.
    uint8_t r[32];
    for (int i = 0; i < 32; i++) {
        r[i] = (uint8_t)i;
    }
    struct {
        const char *name;
        uint8_t s_in[32];
        uint8_t s_out[32];
    } cases[] = {
        {"below_half", {0x7F,0xFF,0xFF,0xFF,0x80,0x00,0x00,0x00,0x7F,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xDE,0x73,0x7D,0x56,0xD3,0x8B,0xCF,0x42,0x79,0xDC,0xE5,0x61,0x7E,0x31,0x92,0xA7},
                       {0x7F,0xFF,0xFF,0xFF,0x80,0x00,0x00,0x00,0x7F,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xDE,0x73,0x7D,0x56,0xD3,0x8B,0xCF,0x42,0x79,0xDC,0xE5,0x61,0x7E,0x31,0x92,0xA7}},
        {"at_half",    {0x7F,0xFF,0xFF,0xFF,0x80,0x00,0x00,0x00,0x7F,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xDE,0x73,0x7D,0x56,0xD3,0x8B,0xCF,0x42,0x79,0xDC,0xE5,0x61,0x7E,0x31,0x92,0xA8},
                       {0x7F,0xFF,0xFF,0xFF,0x80,0x00,0x00,0x00,0x7F,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xDE,0x73,0x7D,0x56,0xD3,0x8B,0xCF,0x42,0x79,0xDC,0xE5,0x61,0x7E,0x31,0x92,0xA8}},
        {"above_half", {0x7F,0xFF,0xFF,0xFF,0x80,0x00,0x00,0x00,0x7F,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xDE,0x73,0x7D,0x56,0xD3,0x8B,0xCF,0x42,0x79,0xDC,0xE5,0x61,0x7E,0x31,0x92,0xA9},
                       {0x7F,0xFF,0xFF,0xFF,0x80,0x00,0x00,0x00,0x7F,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xDE,0x73,0x7D,0x56,0xD3,0x8B,0xCF,0x42,0x79,0xDC,0xE5,0x61,0x7E,0x31,0x92,0xA8}},
        {"max_minus1", {0xFF,0xFF,0xFF,0xFF,0x00,0x00,0x00,0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xBC,0xE6,0xFA,0xAD,0xA7,0x17,0x9E,0x84,0xF3,0xB9,0xCA,0xC2,0xFC,0x63,0x25,0x50},
                       {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01}},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t out[64];
        iap2_mfi_pack_low_s(r, cases[i].s_in, out);
        CHECK(memcmp(out, r, 32) == 0);
        if (memcmp(out + 32, cases[i].s_out, 32) != 0) {
            printf("  FAIL low-S case %s\n", cases[i].name);
            g_failures++;
        }
        g_checks++;
    }
}

#ifdef IAP2_HAVE_MBEDTLS
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/pk.h"

/* End-to-end: generate a throwaway P-256 key (never the user's), wrap it as PKCS#8 DER, sign a
 * challenge through iap2_mfi, and verify the 64-byte r||s with mbedtls — confirming the signature
 * is valid and low-S. Runs only where mbedtls links on the host. */
static void test_mfi_sign_roundtrip(void)
{
    puts("MFi sign + verify round trip");
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_pk_context pk;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_pk_init(&pk);
    const char *pers = "iap2-test";
    CHECK(mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, (const unsigned char *)pers,
                                strlen(pers)) == 0);
    CHECK(mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) == 0);
    CHECK(mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(pk), mbedtls_ctr_drbg_random,
                              &drbg) == 0);

    uint8_t der[256];
    int n = mbedtls_pk_write_key_der(&pk, der, sizeof(der));
    CHECK(n > 0);
    const uint8_t *key = der + sizeof(der) - n; // write_key_der fills from the end

    iap2_mfi_t *m = iap2_mfi_create(key, (size_t)n);
    CHECK(m != NULL);

    uint8_t challenge[32];
    for (int i = 0; i < 32; i++) {
        challenge[i] = (uint8_t)(0xA0 + i);
    }
    uint8_t sig[64];
    CHECK(m && iap2_mfi_sign(m, challenge, sizeof(challenge), sig) == 0);
    CHECK(iap2_mfi_sign(m, challenge, 20, sig) != 0); // wrong length rejected

    // Rebuild r,s as mpi and verify against the public key.
    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    CHECK(mbedtls_mpi_read_binary(&r, sig, 32) == 0);
    CHECK(mbedtls_mpi_read_binary(&s, sig + 32, 32) == 0);
    mbedtls_ecp_group grp;
    mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&Q);
    CHECK(mbedtls_ecp_export(mbedtls_pk_ec(pk), &grp, NULL, &Q) == 0);
    CHECK(mbedtls_ecdsa_verify(&grp, challenge, sizeof(challenge), &Q, &r, &s) == 0);

    // Low-S: s must be <= n/2.
    mbedtls_mpi half;
    mbedtls_mpi_init(&half);
    CHECK(mbedtls_mpi_copy(&half, &grp.N) == 0);
    CHECK(mbedtls_mpi_shift_r(&half, 1) == 0);
    CHECK(mbedtls_mpi_cmp_mpi(&s, &half) <= 0);

    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&half);
    mbedtls_ecp_group_free(&grp);
    mbedtls_ecp_point_free(&Q);
    iap2_mfi_destroy(m);
    mbedtls_pk_free(&pk);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
}
#endif

static iap2_nmea_fix_t shanghai_fix(void)
{
    return (iap2_nmea_fix_t){.lat = 31.2304,
                             .lon = 121.4737,
                             .alt = 0,
                             .quality = 1,
                             .satellites = 8,
                             .accuracy_m = 0,
                             .speed_mps = 0,
                             .bearing_deg = NAN,
                             .hour = 12,
                             .minute = 34,
                             .sec = 56,
                             .day = 2,
                             .month = 1,
                             .year2 = 23};
}

static void test_nmea_golden(void)
{
    puts("NMEA GGA/RMC match the reference");
    iap2_nmea_fix_t f = shanghai_fix();
    char out[160];
    int n = iap2_nmea_gga(&f, out, sizeof(out));
    CHECK(n > 0);
    CHECK(strcmp(out, "$GPGGA,123456.00,3113.8240,N,12128.4220,E,1,08,1.0,0.0,M,0.0,M,,*50\r\n") == 0);
    CHECK(n == (int)strlen(out));
    n = iap2_nmea_rmc(&f, out, sizeof(out));
    CHECK(n > 0);
    CHECK(strcmp(out, "$GPRMC,123456.00,A,3113.8240,N,12128.4220,E,0.00,,020123,,*2A\r\n") == 0);

    // South / west: hemispheres flip and longitude keeps three degree digits.
    f.lat = -33.8688;
    f.lon = -151.2093;
    CHECK(iap2_nmea_gga(&f, out, sizeof(out)) > 0);
    CHECK(strstr(out, ",3352.1280,S,") != NULL && strstr(out, ",15112.5580,W,") != NULL);

    // Motion only shows in RMC: knots with two decimals, course empty when bearing is NAN.
    f = shanghai_fix();
    f.speed_mps = 10.0; // 10 m/s = 19.4384 kn
    f.bearing_deg = 90.0;
    CHECK(iap2_nmea_rmc(&f, out, sizeof(out)) > 0);
    CHECK(strstr(out, ",19.44,90.00,020123,,") != NULL);
    f.bearing_deg = NAN;
    CHECK(iap2_nmea_rmc(&f, out, sizeof(out)) > 0);
    CHECK(strstr(out, ",19.44,,020123,,") != NULL); // empty course field

    // Out-of-range coordinates are rejected.
    f.lat = 91.0;
    CHECK(iap2_nmea_gga(&f, out, sizeof(out)) == -1);
    CHECK(iap2_nmea_rmc(&f, out, sizeof(out)) == -1);
}

// Joins the control-session (id 10) payloads across writes[from..to) into out; returns length.
static size_t join_session10(int from, int to, uint8_t *out)
{
    size_t n = 0;
    for (int i = from; i < to; i++) {
        const write_t *w = &F.writes[i];
        if (w->len > 9 && w->data[7] == 10) {
            memcpy(out + n, w->data + 9, w->len - 10);
            n += w->len - 10;
        }
    }
    return n;
}

// Parses one CSM out of writes[from..to); checks it is message `want_id` and returns the number of
// id-0 parameters whose payload is a NUL-terminated "$GP..\r\n" NMEA sentence.
static int sent_nmea_count(int from, int to, uint16_t want_id)
{
    uint8_t buf[512];
    size_t n = join_session10(from, to, buf);
    if (n < 6 || buf[0] != 0x40 || buf[1] != 0x40) {
        return -1;
    }
    size_t len = ((size_t)buf[2] << 8) | buf[3];
    uint16_t id = (uint16_t)((buf[4] << 8) | buf[5]);
    if (len != n || id != want_id) {
        return -1;
    }
    int count = 0;
    iap2_param_iter_t it;
    uint16_t pid;
    const uint8_t *data;
    size_t dlen;
    iap2_param_iter_init(&it, buf + 6, len - 6);
    while (iap2_param_next(&it, &pid, &data, &dlen)) {
        if (pid == 0 && dlen >= 7 && data[0] == '$' && data[1] == 'G' && data[dlen - 1] == 0 &&
            data[dlen - 3] == '\r' && data[dlen - 2] == '\n') {
            count++;
        }
    }
    return it.error ? -1 : count;
}

static void test_session_streaming(void)
{
    puts("session streams 0xFFFB when authenticated, subscribed, due");
    iap2_link_t *l = negotiated_link(0x60);
    iap2_identity_t id;
    iap2_identity_init(&id, NULL, NULL, NULL, SEED);
    g_session = iap2_session_create(l, &id, MAC, NULL, 0, NULL);
    iap2_session_set_rate(g_session, 1000);

    // Not authenticated / no target yet: tick sends nothing.
    int base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(F.write_count == base);

    // Authenticate and subscribe to both sentences (no explicit periods).
    iap2_buf_t m, p;
    iap2_buf_init(&m);
    iap2_csm_encode(&m, 0xAA05, NULL, 0);
    feed_packet(l, 0x40, 0x61, 0, 10, m.data, m.len);
    iap2_buf_free(&m);
    iap2_buf_init(&p);
    iap2_param_void(&p, 1); // GGA
    iap2_param_void(&p, 2); // RMC
    iap2_buf_init(&m);
    iap2_csm_encode(&m, 0xFFFA, p.data, p.len);
    feed_packet(l, 0x40, 0x62, 0, 10, m.data, m.len);
    iap2_buf_free(&m);
    iap2_buf_free(&p);

    iap2_session_status_t st;
    iap2_session_status(g_session, &st);
    CHECK(st.authenticated && st.subscribed);

    // Still no target: nothing streams.
    base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(F.write_count == base);

    CHECK(iap2_session_set_target(g_session, 31.2304, 121.4737, 0));
    CHECK(!iap2_session_set_target(g_session, 999, 0, 0)); // rejected, target unchanged

    // First tick after subscribe: both sentences are due → one 0xFFFB with 2 sentences.
    iap2_host_clock_ms += 10;
    base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(sent_nmea_count(base, F.write_count, 0xFFFB) == 2);
    iap2_session_status(g_session, &st);
    CHECK(st.location_reports == 1);

    // Too soon (period 1000 ms): nothing new.
    iap2_host_clock_ms += 500;
    base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(F.write_count == base);

    // Peer acks so the window stays open, then the period elapses: a second report.
    feed_packet(l, 0x40, 0x62, 2, 0, NULL, 0);
    iap2_host_clock_ms += 600; // 1100 ms since the first report
    base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(sent_nmea_count(base, F.write_count, 0xFFFB) == 2);

    // Stop subscription: streaming halts.
    iap2_buf_init(&m);
    iap2_csm_encode(&m, 0xFFFC, NULL, 0);
    feed_packet(l, 0x40, 0x63, 2, 10, m.data, m.len);
    iap2_buf_free(&m);
    iap2_session_status(g_session, &st);
    CHECK(!st.subscribed);
    iap2_host_clock_ms += 2000;
    base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(F.write_count == base);

    iap2_session_destroy(g_session);
    g_session = NULL;
    iap2_link_destroy(l);
}

static void test_session_rmc_only(void)
{
    puts("session honours a GGA-only subscription period");
    iap2_link_t *l = negotiated_link(0x10);
    iap2_identity_t id;
    iap2_identity_init(&id, NULL, NULL, NULL, SEED);
    g_session = iap2_session_create(l, &id, MAC, NULL, 0, NULL);
    CHECK(iap2_session_set_target(g_session, 1.0, 2.0, 0));

    iap2_buf_t m, p;
    iap2_buf_init(&m);
    iap2_csm_encode(&m, 0xAA05, NULL, 0);
    feed_packet(l, 0x40, 0x11, 0, 10, m.data, m.len);
    iap2_buf_free(&m);

    // Subscribe to GGA only, with a 2000 ms period for it.
    iap2_buf_init(&p);
    iap2_param_void(&p, 1);
    uint8_t ms2000[4] = {0, 0, 0x07, 0xD0}; // 2000
    iap2_param(&p, 0x8001, ms2000, 4);
    iap2_buf_init(&m);
    iap2_csm_encode(&m, 0xFFFA, p.data, p.len);
    feed_packet(l, 0x40, 0x12, 0, 10, m.data, m.len);
    iap2_buf_free(&m);
    iap2_buf_free(&p);

    iap2_host_clock_ms += 10;
    int base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(sent_nmea_count(base, F.write_count, 0xFFFB) == 1); // GGA only

    // 1000 ms is below the 2000 ms GGA period: nothing.
    feed_packet(l, 0x40, 0x12, 1, 0, NULL, 0);
    iap2_host_clock_ms += 1000;
    base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(F.write_count == base);

    // Past 2000 ms: one more GGA.
    iap2_host_clock_ms += 1100;
    base = F.write_count;
    iap2_session_tick(g_session);
    CHECK(sent_nmea_count(base, F.write_count, 0xFFFB) == 1);

    iap2_session_destroy(g_session);
    g_session = NULL;
    iap2_link_destroy(l);
}

int main(void)
{
    test_detect_and_negotiate();
    test_bad_marker_fails();
    test_detect_timeout();
    test_receive_csm();
    test_garbage_and_checksums();
    test_send_window_and_retransmit();
    test_out_of_order();
    test_eak_wraparound();
    test_reset();
    test_csm_codec();
    test_identity();
    test_identification_golden();
    test_session_answers_start_identification();
    test_session_rejection();
    test_mfi_low_s();
#ifdef IAP2_HAVE_MBEDTLS
    test_mfi_sign_roundtrip();
#endif
    test_nmea_golden();
    test_session_streaming();
    test_session_rmc_only();
    printf("%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
