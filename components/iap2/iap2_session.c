#include "iap2_session.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "iap2_csm.h"
#include "iap2_nmea.h"
#include "iap2_port.h"

static const char *TAG = "iap2_session";

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// A displacement beyond this is treated as a jump, not jitter: the frame reports a cruise speed
// and a bearing so the receiver does not reject "teleport at 0 km/h". From LocationSession.cs.
#define JUMP_THRESHOLD_M 100.0
#define JUMP_SPEED_MPS 250.0

struct iap2_session {
    iap2_link_t *link;
    iap2_identity_t identity;
    uint8_t bt_mac[6];
    const uint8_t *cert;
    size_t cert_len;
    iap2_mfi_t *signer;

    // Target coordinate, shared/mutable so it can be changed while connected.
    bool has_target;
    double lat, lon, alt;

    // 0xFFFA subscription: which sentences and their periods (0 = use default_period_ms).
    bool sub_gga, sub_rmc;
    int period_gga_ms, period_rmc_ms;
    int default_period_ms;
    int64_t last_gga_ms, last_rmc_ms;
    bool has_last_gga, has_last_rmc;

    // Last position actually sent in an RMC, for jump detection.
    bool has_last_rmc_fix;
    double last_rmc_lat, last_rmc_lon;

    iap2_session_status_t status;
};

const char *iap2_message_name(uint16_t id)
{
    switch (id) {
    case IAP2_MSG_START_IDENTIFICATION:
        return "StartIdentification";
    case IAP2_MSG_IDENTIFICATION_INFORMATION:
        return "IdentificationInformation";
    case IAP2_MSG_IDENTIFICATION_ACCEPTED:
        return "IdentificationAccepted";
    case IAP2_MSG_IDENTIFICATION_REJECTED:
        return "IdentificationRejected";
    case IAP2_MSG_REQUEST_AUTH_CERTIFICATE:
        return "RequestAuthenticationCertificate";
    case IAP2_MSG_AUTH_CERTIFICATE:
        return "AuthenticationCertificate";
    case IAP2_MSG_REQUEST_AUTH_CHALLENGE_RESPONSE:
        return "RequestAuthenticationChallengeResponse";
    case IAP2_MSG_AUTH_CHALLENGE_RESPONSE:
        return "AuthenticationChallengeResponse";
    case IAP2_MSG_AUTH_FAILED:
        return "AuthenticationFailed";
    case IAP2_MSG_AUTH_SUCCEEDED:
        return "AuthenticationSucceeded";
    case IAP2_MSG_START_LOCATION_INFORMATION:
        return "StartLocationInformation";
    case IAP2_MSG_LOCATION_INFORMATION:
        return "LocationInformation";
    case IAP2_MSG_STOP_LOCATION_INFORMATION:
        return "StopLocationInformation";
    default:
        return "?";
    }
}

static void log_params(const uint8_t *params, size_t len)
{
    iap2_param_iter_t it;
    uint16_t id;
    const uint8_t *data;
    size_t data_len;
    iap2_param_iter_init(&it, params, len);
    while (iap2_param_next(&it, &id, &data, &data_len)) {
        IAP2_LOGI(TAG, "    param %u: %u byte(s)", id, (unsigned)data_len);
    }
}

static void log_rejection(const uint8_t *params, size_t len)
{
    iap2_param_iter_t it;
    uint16_t id;
    const uint8_t *data;
    size_t data_len;
    iap2_param_iter_init(&it, params, len);
    while (iap2_param_next(&it, &id, &data, &data_len)) {
        const char *hint = iap2_identification_reject_hint(id);
        IAP2_LOGE(TAG, "    offending param %u%s%s", id, hint ? ": " : "", hint ? hint : "");
    }
}

static void send_identification(iap2_session_t *s)
{
    iap2_buf_t buf;
    iap2_buf_init(&buf);
    if (!iap2_identification_build(&buf, &s->identity, s->bt_mac)) {
        IAP2_LOGE(TAG, "out of memory building IdentificationInformation");
    } else {
        IAP2_LOGI(TAG, "tx 0x1D01 IdentificationInformation (%u bytes) as \"%s\" serial %s, "
                       "BT %02X:%02X:%02X:%02X:%02X:%02X",
                  (unsigned)buf.len, s->identity.name, s->identity.serial, s->bt_mac[0], s->bt_mac[1],
                  s->bt_mac[2], s->bt_mac[3], s->bt_mac[4], s->bt_mac[5]);
        if (iap2_link_send_csm(s->link, IAP2_MSG_IDENTIFICATION_INFORMATION, buf.data, buf.len) != 0) {
            IAP2_LOGE(TAG, "could not queue IdentificationInformation");
        }
    }
    iap2_buf_free(&buf);
}

static void send_certificate(iap2_session_t *s)
{
    if (s->signer == NULL || s->cert == NULL || s->cert_len == 0) {
        IAP2_LOGW(TAG, "0xAA00 RequestAuthenticationCertificate, but no MFi identity is configured");
        return;
    }
    iap2_buf_t params;
    iap2_buf_init(&params);
    iap2_param(&params, 0, s->cert, s->cert_len);
    IAP2_LOGI(TAG, "tx 0xAA01 AuthenticationCertificate (%u bytes)", (unsigned)s->cert_len);
    if (params.oom || iap2_link_send_csm(s->link, IAP2_MSG_AUTH_CERTIFICATE, params.data, params.len) != 0) {
        IAP2_LOGE(TAG, "could not queue the certificate");
    }
    iap2_buf_free(&params);
}

static void answer_challenge(iap2_session_t *s, const uint8_t *params, size_t len)
{
    if (s->signer == NULL) {
        IAP2_LOGW(TAG, "0xAA02 challenge, but no MFi identity is configured");
        return;
    }
    const uint8_t *challenge;
    size_t challenge_len;
    if (!iap2_param_find(params, len, 0, &challenge, &challenge_len)) {
        IAP2_LOGE(TAG, "0xAA02 had no challenge in parameter 0");
        return;
    }
    uint8_t signature[64];
    if (iap2_mfi_sign(s->signer, challenge, challenge_len, signature) != 0) {
        IAP2_LOGE(TAG, "could not sign the authentication challenge");
        return;
    }
    iap2_buf_t out;
    iap2_buf_init(&out);
    iap2_param(&out, 0, signature, sizeof(signature));
    IAP2_LOGI(TAG, "tx 0xAA03 AuthenticationChallengeResponse (challenge %u B → signature 64 B)",
              (unsigned)challenge_len);
    if (out.oom || iap2_link_send_csm(s->link, IAP2_MSG_AUTH_CHALLENGE_RESPONSE, out.data, out.len) != 0) {
        IAP2_LOGE(TAG, "could not queue the signature");
    }
    iap2_buf_free(&out);
}

iap2_session_t *iap2_session_create(iap2_link_t *link, const iap2_identity_t *identity,
                                    const uint8_t bt_mac[6], const uint8_t *cert, size_t cert_len,
                                    iap2_mfi_t *signer)
{
    iap2_session_t *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    s->link = link;
    s->identity = *identity;
    memcpy(s->bt_mac, bt_mac, 6);
    s->cert = cert;
    s->cert_len = cert_len;
    s->signer = signer;
    s->default_period_ms = 1000;
    return s;
}

bool iap2_session_set_target(iap2_session_t *s, double lat, double lon, double alt)
{
    if (!isfinite(lat) || lat < -90.0 || lat > 90.0 || !isfinite(lon) || lon < -180.0 ||
        lon > 180.0 || !isfinite(alt)) {
        return false;
    }
    s->lat = lat;
    s->lon = lon;
    s->alt = alt;
    s->has_target = true;
    s->status.has_target = true;
    return true;
}

void iap2_session_set_rate(iap2_session_t *s, int period_ms)
{
    s->default_period_ms = period_ms < 10 ? 10 : period_ms;
}

static void parse_subscription(iap2_session_t *s, const uint8_t *params, size_t len)
{
    s->sub_gga = s->sub_rmc = false;
    s->period_gga_ms = s->period_rmc_ms = 0;
    s->has_last_gga = s->has_last_rmc = false;
    s->has_last_rmc_fix = false;

    iap2_param_iter_t it;
    uint16_t id;
    const uint8_t *data;
    size_t data_len;
    iap2_param_iter_init(&it, params, len);
    while (iap2_param_next(&it, &id, &data, &data_len)) {
        if (id == 1 && data_len == 0) {
            s->sub_gga = true;
        } else if (id == 2 && data_len == 0) {
            s->sub_rmc = true;
        } else if ((id == 0x8001 || id == 0x8002) && data_len == 4) {
            uint32_t ms = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                          ((uint32_t)data[2] << 8) | data[3];
            if (ms > 0 && ms <= 0x7FFFFFFF) {
                if (id == 0x8001) {
                    s->period_gga_ms = (int)ms;
                } else {
                    s->period_rmc_ms = (int)ms;
                }
            }
        }
    }
    IAP2_LOGI(TAG, "0xFFFA subscription: GGA=%s(%dms) RMC=%s(%dms)",
              (s->sub_gga || (!s->sub_gga && !s->sub_rmc)) ? "on" : "off",
              s->period_gga_ms > 0 ? s->period_gga_ms : s->default_period_ms,
              (s->sub_rmc || (!s->sub_gga && !s->sub_rmc)) ? "on" : "off",
              s->period_rmc_ms > 0 ? s->period_rmc_ms : s->default_period_ms);
}

// Great-circle distance (m) and initial bearing (deg) between two WGS-84 points.
static double haversine_m(double lat1, double lon1, double lat2, double lon2, double *bearing)
{
    const double R = 6371000.0;
    double p1 = lat1 * M_PI / 180.0, p2 = lat2 * M_PI / 180.0;
    double dp = p2 - p1, dl = (lon2 - lon1) * M_PI / 180.0;
    double a = sin(dp / 2) * sin(dp / 2) + cos(p1) * cos(p2) * sin(dl / 2) * sin(dl / 2);
    if (a < 0) {
        a = 0;
    } else if (a > 1) {
        a = 1;
    }
    if (bearing) {
        double b = atan2(sin(dl) * cos(p2), cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dl));
        *bearing = fmod(b * 180.0 / M_PI + 360.0, 360.0);
    }
    return R * 2 * atan2(sqrt(a), sqrt(1 - a));
}

void iap2_session_destroy(iap2_session_t *s)
{
    free(s);
}

void iap2_session_on_ready(iap2_session_t *s)
{
    s->status.link_ready = true;
    IAP2_LOGI(TAG, "iAP2 link negotiated — waiting for the iPhone to start identification");
}

void iap2_session_on_csm(iap2_session_t *s, uint16_t id, const uint8_t *params, size_t len)
{
    s->status.messages++;
    IAP2_LOGI(TAG, "rx 0x%04X %s (%u bytes of params)", id, iap2_message_name(id), (unsigned)len);
    log_params(params, len);

    switch (id) {
    case IAP2_MSG_START_IDENTIFICATION:
        s->status.identification_started = true;
        send_identification(s);
        break;

    case IAP2_MSG_IDENTIFICATION_ACCEPTED:
        s->status.identified = true;
        s->status.identification_rejected = false;
        IAP2_LOGI(TAG, "identification accepted — next the iPhone asks for the MFi certificate");
        break;

    case IAP2_MSG_IDENTIFICATION_REJECTED:
        s->status.identification_rejected = true;
        IAP2_LOGE(TAG, "identification rejected:");
        log_rejection(params, len);
        break;

    case IAP2_MSG_REQUEST_AUTH_CERTIFICATE:
        send_certificate(s);
        break;

    case IAP2_MSG_REQUEST_AUTH_CHALLENGE_RESPONSE:
        answer_challenge(s, params, len);
        break;

    case IAP2_MSG_AUTH_FAILED:
        IAP2_LOGE(TAG, "0xAA04 AuthenticationFailed: the iPhone rejected the certificate or the signature");
        break;

    case IAP2_MSG_AUTH_SUCCEEDED:
        s->status.authenticated = true;
        IAP2_LOGI(TAG, "0xAA05 AuthenticationSucceeded — next the iPhone subscribes to location (0xFFFA)");
        break;

    case IAP2_MSG_START_LOCATION_INFORMATION:
        parse_subscription(s, params, len);
        s->status.subscribed = true;
        if (!s->has_target) {
            IAP2_LOGW(TAG, "subscribed, but no target coordinate is set yet");
        }
        break;

    case IAP2_MSG_STOP_LOCATION_INFORMATION:
        s->status.subscribed = false;
        s->has_last_gga = s->has_last_rmc = false;
        IAP2_LOGI(TAG, "0xFFFC StopLocationInformation");
        break;

    default:
        break;
    }
}

static void fill_time(iap2_nmea_fix_t *f)
{
    // Single session task, so gmtime's static buffer is safe here. Without NTP the ESP32 clock
    // starts at the 1970 epoch, so the timestamp ticks from 00:00:00 — iOS keys on the coordinate.
    time_t t = time(NULL);
    struct tm *tm = gmtime(&t);
    f->hour = tm->tm_hour;
    f->minute = tm->tm_min;
    f->sec = tm->tm_sec;
    f->day = tm->tm_mday;
    f->month = tm->tm_mon + 1;
    f->year2 = (tm->tm_year + 1900) % 100;
}

void iap2_session_tick(iap2_session_t *s)
{
    if (!s->status.authenticated || !s->status.subscribed || !s->has_target) {
        return;
    }
    if (iap2_link_state(s->link) != IAP2_LINK_NORMAL) {
        return;
    }

    // No sentences named in 0xFFFA means "both", matching LocationSession.cs.
    bool want_gga = s->sub_gga || (!s->sub_gga && !s->sub_rmc);
    bool want_rmc = s->sub_rmc || (!s->sub_gga && !s->sub_rmc);
    int pg = s->period_gga_ms > 0 ? s->period_gga_ms : s->default_period_ms;
    int pr = s->period_rmc_ms > 0 ? s->period_rmc_ms : s->default_period_ms;

    int64_t now = iap2_now_ms();
    bool due_gga = want_gga && (!s->has_last_gga || now - s->last_gga_ms >= pg);
    bool due_rmc = want_rmc && (!s->has_last_rmc || now - s->last_rmc_ms >= pr);
    if (!due_gga && !due_rmc) {
        return;
    }

    // Motion only appears in RMC; GGA ignores it. A jump since the last RMC gets a cruise speed.
    double speed = 0.0, bearing = NAN;
    if (s->has_last_rmc_fix) {
        double b;
        double dist = haversine_m(s->last_rmc_lat, s->last_rmc_lon, s->lat, s->lon, &b);
        if (dist >= JUMP_THRESHOLD_M) {
            speed = JUMP_SPEED_MPS;
            bearing = b;
            IAP2_LOGI(TAG, "target jumped %.1f km → one frame at %.0f m/s bearing %.0f", dist / 1000.0,
                      speed, bearing);
        }
    }

    iap2_nmea_fix_t f = {
        .lat = s->lat,
        .lon = s->lon,
        .alt = s->alt,
        .quality = 1,
        .satellites = 8,
        .accuracy_m = 0,
        .speed_mps = speed,
        .bearing_deg = bearing,
    };
    fill_time(&f);

    char line[160];
    iap2_buf_t params;
    iap2_buf_init(&params);
    if (due_gga) {
        int n = iap2_nmea_gga(&f, line, sizeof(line));
        if (n > 0) {
            iap2_param(&params, 0, line, (size_t)n + 1); // include the trailing NUL
        }
    }
    if (due_rmc) {
        int n = iap2_nmea_rmc(&f, line, sizeof(line));
        if (n > 0) {
            iap2_param(&params, 0, line, (size_t)n + 1);
        }
    }

    if (params.len > 0 && !params.oom &&
        iap2_link_send_csm(s->link, IAP2_MSG_LOCATION_INFORMATION, params.data, params.len) == 0) {
        if (due_gga) {
            s->last_gga_ms = now;
            s->has_last_gga = true;
        }
        if (due_rmc) {
            s->last_rmc_ms = now;
            s->has_last_rmc = true;
            s->has_last_rmc_fix = true;
            s->last_rmc_lat = s->lat;
            s->last_rmc_lon = s->lon;
        }
        s->status.location_reports++;
        if (s->status.location_reports == 1 || s->status.location_reports % 30 == 0) {
            IAP2_LOGI(TAG, "tx 0xFFFB #%lu for %.6f,%.6f", (unsigned long)s->status.location_reports,
                      s->lat, s->lon);
        }
    }
    iap2_buf_free(&params);
}

void iap2_session_status(iap2_session_t *s, iap2_session_status_t *out)
{
    *out = s->status;
}
