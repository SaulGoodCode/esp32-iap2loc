// esp32-iap2loc skeleton: find the iPhone, look up its iAP2 RFCOMM channel over SDP, connect,
// and run the iAP2 link layer up to the point where the iPhone starts identification.
//
//   inquiry / bonded / configured MAC
//        → SDP search (00000000-deca-fade-deca-deafdecacafe)
//        → RFCOMM connect (pairs on first use)
//        → iAP2 detect marker → SYN/ACK → link ready → rx 0x1D00 StartIdentification
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "app_iface.h"
#include "bt_transport.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "iap2_link.h"
#include "iap2_mfi.h"
#include "iap2_session.h"
#include "net_ui.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "app";

typedef enum {
    ST_WAIT_BT,
    ST_INQUIRY,  // auto-connect inquiry: first matching phone is picked
    ST_SCAN,     // web-requested inquiry: just collect the device list, do not auto-connect
    ST_SDP,
    ST_CONNECTING,
    ST_RUNNING,
    ST_CLOSING,
    ST_BACKOFF,
} app_state_t;

static const char *state_name(app_state_t s)
{
    static const char *names[] = {"wait-bt", "inquiry", "scanning", "sdp",
                                  "connecting", "running", "closing", "backoff"};
    return names[s];
}

// What to do once a live connection has finished tearing down.
typedef enum { AFTER_NONE, AFTER_SCAN, AFTER_BEGIN } after_teardown_t;

#define SCAN_MAX 16

static struct {
    QueueHandle_t queue;
    app_state_t state;
    bool have_peer;
    esp_bd_addr_t peer;
    bool sdp_tried_le;
    int fd;
    uint32_t handle;
    iap2_link_t *link;
    iap2_session_t *session;
    volatile bool io_stop;
    int64_t retry_at;
    int64_t last_status_at;
    uint8_t own_mac[6];
    iap2_identity_t identity;
    const uint8_t *cert;
    size_t cert_len;
    iap2_mfi_t *signer;

    // Chosen peer (persisted). When set, it is used directly instead of inquiry/bond.
    bool has_peer_pref;
    esp_bd_addr_t peer_pref;
    after_teardown_t after_teardown;

    // Shared with the web task (app_iface), all under `lock`.
    SemaphoreHandle_t lock;
    double cur_lat, cur_lon, cur_alt; // active target
    bool target_dirty;                // web changed it; app task applies on its next loop
    bool pub_connected;               // published status snapshot
    unsigned pub_fixes;
    char pub_phase[16];
    app_scan_dev_t scan[SCAN_MAX];    // last inquiry's devices
    int scan_count;
    bool scanning;
} app = {.fd = -1};

#if IAP2_HAVE_IDENTITY
extern const uint8_t identity_pk8_start[] asm("_binary_identity_pk8_start");
extern const uint8_t identity_pk8_end[] asm("_binary_identity_pk8_end");
extern const uint8_t certificate_p7b_start[] asm("_binary_certificate_p7b_start");
extern const uint8_t certificate_p7b_end[] asm("_binary_certificate_p7b_end");
#endif

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ---- active target persistence + web-task interface ---------------------------------- */

static void save_cur(double lat, double lon, double alt)
{
    double v[3] = {lat, lon, alt};
    nvs_handle_t h;
    if (nvs_open("iap2loc", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "cur", v, sizeof(v));
        nvs_commit(h);
        nvs_close(h);
    }
}

static void load_cur(void)
{
    double v[3];
    size_t len = sizeof(v);
    nvs_handle_t h;
    if (nvs_open("iap2loc", NVS_READONLY, &h) == ESP_OK) {
        esp_err_t rc = nvs_get_blob(h, "cur", v, &len);
        nvs_close(h);
        if (rc == ESP_OK && len == sizeof(v)) {
            app.cur_lat = v[0];
            app.cur_lon = v[1];
            app.cur_alt = v[2];
            return;
        }
    }
    app.cur_lat = strtod(CONFIG_IAP2_TARGET_LAT, NULL);
    app.cur_lon = strtod(CONFIG_IAP2_TARGET_LON, NULL);
    app.cur_alt = (double)CONFIG_IAP2_TARGET_ALT;
}

bool app_set_target(double lat, double lon, double alt)
{
    if (!(lat >= -90.0 && lat <= 90.0) || !(lon >= -180.0 && lon <= 180.0)) {
        return false;
    }
    xSemaphoreTake(app.lock, portMAX_DELAY);
    app.cur_lat = lat;
    app.cur_lon = lon;
    app.cur_alt = alt;
    app.target_dirty = true;
    xSemaphoreGive(app.lock);
    return true;
}

void app_get_status(double *lat, double *lon, double *alt, bool *connected, char *phase,
                    size_t phase_cap, unsigned *fixes)
{
    xSemaphoreTake(app.lock, portMAX_DELAY);
    if (lat) {
        *lat = app.cur_lat;
    }
    if (lon) {
        *lon = app.cur_lon;
    }
    if (alt) {
        *alt = app.cur_alt;
    }
    if (connected) {
        *connected = app.pub_connected;
    }
    if (fixes) {
        *fixes = app.pub_fixes;
    }
    if (phase && phase_cap) {
        snprintf(phase, phase_cap, "%s", app.pub_phase);
    }
    xSemaphoreGive(app.lock);
}

/* ---- chosen peer persistence + web device selection ---------------------------------- */

static void save_peer(void)
{
    nvs_handle_t h;
    if (nvs_open("iap2loc", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (app.has_peer_pref) {
        nvs_set_blob(h, "peer", app.peer_pref, sizeof(app.peer_pref));
    } else {
        nvs_erase_key(h, "peer"); // ok if absent
    }
    nvs_commit(h);
    nvs_close(h);
}

static void load_peer(void)
{
    esp_bd_addr_t a;
    size_t len = sizeof(a);
    nvs_handle_t h;
    if (nvs_open("iap2loc", NVS_READONLY, &h) == ESP_OK) {
        esp_err_t rc = nvs_get_blob(h, "peer", a, &len);
        nvs_close(h);
        if (rc == ESP_OK && len == sizeof(a)) {
            memcpy(app.peer_pref, a, sizeof(a));
            app.has_peer_pref = true;
            return;
        }
    }
    // Fall back to the compile-time MAC, if any, as the initial preference.
    if (bt_addr_parse(CONFIG_IAP2_PEER_MAC, app.peer_pref)) {
        app.has_peer_pref = true;
    }
}

int app_scan_list(app_scan_dev_t *out, int max, bool *scanning)
{
    xSemaphoreTake(app.lock, portMAX_DELAY);
    int n = app.scan_count < max ? app.scan_count : max;
    for (int i = 0; i < n; i++) {
        out[i] = app.scan[i];
    }
    if (scanning) {
        *scanning = app.scanning;
    }
    xSemaphoreGive(app.lock);
    return n;
}

void app_request_scan(void)
{
    app_event_t ev = {.type = APP_EV_START_SCAN};
    xQueueSend(app.queue, &ev, pdMS_TO_TICKS(100));
}

void app_get_peer(char mac[18], bool *has_pref)
{
    xSemaphoreTake(app.lock, portMAX_DELAY);
    bool has = app.has_peer_pref;
    if (has) {
        bt_addr_str(app.peer_pref, mac);
    } else {
        mac[0] = '\0';
    }
    xSemaphoreGive(app.lock);
    if (has_pref) {
        *has_pref = has;
    }
}

bool app_set_peer(const char *mac)
{
    app_event_t ev = {.type = APP_EV_SET_PEER};
    if (mac != NULL && mac[0] != '\0') {
        if (!bt_addr_parse(mac, ev.addr)) {
            return false;
        }
        ev.has_addr = true;
    }
    xQueueSend(app.queue, &ev, pdMS_TO_TICKS(100));
    return true;
}

static void set_state(app_state_t s)
{
    if (app.state != s) {
        ESP_LOGI(TAG, "state %s → %s", state_name(app.state), state_name(s));
        app.state = s;
    }
}

static void backoff(int ms, const char *why)
{
    ESP_LOGW(TAG, "%s; retrying in %d ms", why, ms);
    app.retry_at = now_ms() + ms;
    set_state(ST_BACKOFF);
}

/* ---- link callbacks (run with the link mutex held, on the io task or the app task) ----- */

static int link_write(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    size_t off = 0;
    int stalls = 0;
    while (off < len) {
        ssize_t n = write(app.fd, data + off, len - off);
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            // TX buffer full (RFCOMM congestion): give the stack a moment, but not forever.
            if (++stalls > 500) {
                return -1;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        off += (size_t)n;
    }
    return 0;
}

static void link_ready(void *ctx)
{
    iap2_session_on_ready(app.session);
}

static void link_csm(void *ctx, uint16_t id, const uint8_t *params, size_t len)
{
    iap2_session_on_csm(app.session, id, params, len);
}

static void link_fail(void *ctx, const char *reason)
{
    ESP_LOGE(TAG, "iAP2 link failed: %s", reason);
    app_event_t ev = {.type = APP_EV_LINK_FAIL};
    xQueueSend(app.queue, &ev, 0);
}

/* ---- reader task --------------------------------------------------------------------- */

static void io_task(void *arg)
{
    iap2_link_t *link = arg;
    static uint8_t buf[1024];
    while (!app.io_stop) {
        ssize_t n = read(app.fd, buf, sizeof(buf));
        if (n < 0) {
            ESP_LOGI(TAG, "rfcomm read ended");
            break;
        }
        if (n == 0) {
            vTaskDelay(pdMS_TO_TICKS(5)); // VFS read is non-blocking; 0 means no data yet
            continue;
        }
        iap2_link_receive(link, buf, (size_t)n);
    }
    app_event_t ev = {.type = APP_EV_IO_EXIT};
    xQueueSend(app.queue, &ev, portMAX_DELAY);
    vTaskDelete(NULL);
}

/* ---- connection flow ----------------------------------------------------------------- */

static void start_sdp(bool little_endian)
{
    char a[18];
    if (CONFIG_IAP2_RFCOMM_CHANNEL > 0) {
        ESP_LOGI(TAG, "using configured RFCOMM channel %d on %s", CONFIG_IAP2_RFCOMM_CHANNEL,
                 bt_addr_str(app.peer, a));
        set_state(ST_CONNECTING);
        if (bt_transport_connect(app.peer, CONFIG_IAP2_RFCOMM_CHANNEL) != ESP_OK) {
            backoff(5000, "spp connect could not start");
        }
        return;
    }
    app.sdp_tried_le = little_endian;
    ESP_LOGI(TAG, "SDP search on %s (%s UUID)", bt_addr_str(app.peer, a), little_endian ? "LE" : "BE");
    set_state(ST_SDP);
    if (bt_transport_sdp_search(app.peer, little_endian) != ESP_OK) {
        backoff(5000, "sdp search could not start");
    }
}

static void begin(void)
{
    app.have_peer = false;

    // A peer chosen in the web console (or the config MAC) is used directly.
    if (app.has_peer_pref) {
        memcpy(app.peer, app.peer_pref, sizeof(app.peer));
        app.have_peer = true;
        char a[18];
        ESP_LOGI(TAG, "connecting to chosen peer %s", bt_addr_str(app.peer, a));
        start_sdp(false);
        return;
    }
    // Otherwise reconnect to a bonded device, else inquiry and auto-pick the first phone.
    if (bt_transport_first_bonded(app.peer)) {
        app.have_peer = true;
        ESP_LOGI(TAG, "connecting to bonded device");
        start_sdp(false);
        return;
    }
    ESP_LOGI(TAG, "no peer chosen: scanning. Open Settings → Bluetooth on the iPhone, or pick it in "
                  "the web console");
    set_state(ST_INQUIRY);
    if (bt_transport_start_inquiry() != ESP_OK) {
        backoff(3000, "inquiry could not start");
    }
}

static void start_scan_now(void)
{
    xSemaphoreTake(app.lock, portMAX_DELAY);
    app.scan_count = 0;
    app.scanning = true;
    xSemaphoreGive(app.lock);
    app.have_peer = false;
    set_state(ST_SCAN);
    ESP_LOGI(TAG, "web scan: inquiring for nearby devices");
    if (bt_transport_start_inquiry() != ESP_OK) {
        xSemaphoreTake(app.lock, portMAX_DELAY);
        app.scanning = false;
        xSemaphoreGive(app.lock);
        backoff(3000, "scan could not start");
    }
}

// Tear down a live connection, then run `next` once the reader task has exited.
static void teardown_then(after_teardown_t next)
{
    app.after_teardown = next;
    app.io_stop = true;
    set_state(ST_CLOSING);
    bt_transport_disconnect(app.handle);
}

static void teardown_link(void)
{
    if (app.session) {
        iap2_session_destroy(app.session);
        app.session = NULL;
    }
    if (app.link) {
        iap2_link_destroy(app.link);
        app.link = NULL;
    }
    if (app.fd >= 0) {
        close(app.fd);
        app.fd = -1;
    }
}

static void on_spp_open(const app_event_t *ev)
{
    if (ev->status != 0 || ev->fd < 0) {
        backoff(5000, "rfcomm connect failed (is the iPhone paired and its screen unlocked?)");
        return;
    }
    char a[18];
    ESP_LOGI(TAG, "rfcomm connected to %s (fd %d)", bt_addr_str(ev->addr, a), ev->fd);
    app.fd = ev->fd;
    app.handle = ev->handle;
    app.io_stop = false;

    iap2_link_cbs_t cbs = {
        .write = link_write,
        .on_ready = link_ready,
        .on_csm = link_csm,
        .on_fail = link_fail,
    };
    app.link = iap2_link_create(&cbs, true);
    app.session = app.link ? iap2_session_create(app.link, &app.identity, app.own_mac, app.cert,
                                                  app.cert_len, app.signer)
                           : NULL;
    if (app.link == NULL || app.session == NULL) {
        ESP_LOGE(TAG, "out of memory creating the link");
        teardown_link();
        bt_transport_disconnect(ev->handle);
        backoff(5000, "allocation failed");
        return;
    }

    xSemaphoreTake(app.lock, portMAX_DELAY);
    double lat = app.cur_lat, lon = app.cur_lon, alt = app.cur_alt;
    xSemaphoreGive(app.lock);
    if (!iap2_session_set_target(app.session, lat, lon, alt)) {
        ESP_LOGW(TAG, "stored target %.6f,%.6f out of range", lat, lon);
    } else {
        ESP_LOGI(TAG, "target %.6f, %.6f alt %.0fm", lat, lon, alt);
    }
    iap2_session_set_rate(app.session, CONFIG_IAP2_RATE_MS);

    set_state(ST_RUNNING);
    app.last_status_at = now_ms();
    iap2_link_start(app.link);
    if (xTaskCreate(io_task, "iap2_rx", 4096, app.link, 6, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start the reader task");
        teardown_link();
        bt_transport_disconnect(ev->handle);
        backoff(5000, "task creation failed");
    }
}

static void handle_event(const app_event_t *ev)
{
    char a[18];
    switch (ev->type) {
    case APP_EV_BT_READY:
        if (app.state == ST_WAIT_BT) {
            begin();
        }
        break;

    case APP_EV_SCAN_DEV: {
        // Record for the web list (dedupe by MAC).
        char mac[18];
        bt_addr_str(ev->addr, mac);
        xSemaphoreTake(app.lock, portMAX_DELAY);
        int at = -1;
        for (int i = 0; i < app.scan_count; i++) {
            if (strcmp(app.scan[i].mac, mac) == 0) {
                at = i;
                break;
            }
        }
        if (at < 0 && app.scan_count < SCAN_MAX) {
            at = app.scan_count++;
        }
        if (at >= 0) {
            snprintf(app.scan[at].mac, sizeof(app.scan[at].mac), "%s", mac);
            snprintf(app.scan[at].name, sizeof(app.scan[at].name), "%s", ev->name);
            app.scan[at].is_phone = ev->is_phone;
        }
        xSemaphoreGive(app.lock);

        // Auto-connect flow only: pick the first phone whose name matches the optional filter.
        if (app.state == ST_INQUIRY && !app.have_peer && ev->is_phone) {
            const char *wanted = CONFIG_IAP2_PEER_NAME;
            if (wanted[0] == '\0' || strstr(ev->name, wanted) != NULL) {
                memcpy(app.peer, ev->addr, sizeof(esp_bd_addr_t));
                app.have_peer = true;
                ESP_LOGI(TAG, "auto-picked %s \"%s\"", bt_addr_str(app.peer, a), ev->name);
                bt_transport_cancel_inquiry(); // continues on APP_EV_DISCOVERY_DONE
            }
        }
        break;
    }

    case APP_EV_DISCOVERY_DONE:
        if (app.state == ST_SCAN) {
            xSemaphoreTake(app.lock, portMAX_DELAY);
            app.scanning = false;
            xSemaphoreGive(app.lock);
            // Give the user a window to pick from the list before auto-reconnecting.
            backoff(app.has_peer_pref ? 500 : 8000, "scan done");
        } else if (app.state == ST_INQUIRY) {
            if (app.have_peer) {
                start_sdp(false);
            } else {
                backoff(3000, "no phone found");
            }
        }
        break;

    case APP_EV_START_SCAN:
        if (app.state == ST_RUNNING) {
            teardown_then(AFTER_SCAN);
        } else if (app.state == ST_SDP || app.state == ST_CONNECTING || app.state == ST_CLOSING) {
            ESP_LOGW(TAG, "busy (%s); ignoring scan request", state_name(app.state));
        } else {
            if (app.state == ST_INQUIRY) {
                bt_transport_cancel_inquiry();
            }
            start_scan_now();
        }
        break;

    case APP_EV_SET_PEER:
        xSemaphoreTake(app.lock, portMAX_DELAY);
        app.has_peer_pref = ev->has_addr;
        if (ev->has_addr) {
            memcpy(app.peer_pref, ev->addr, sizeof(app.peer_pref));
        }
        xSemaphoreGive(app.lock);
        save_peer();
        ESP_LOGI(TAG, "peer preference %s", ev->has_addr ? bt_addr_str(ev->addr, a) : "cleared (auto)");
        if (app.state == ST_RUNNING) {
            teardown_then(AFTER_BEGIN);
        } else if (app.state == ST_SDP || app.state == ST_CONNECTING || app.state == ST_CLOSING) {
            // In-flight attempt finishes or fails; the next begin() uses the new preference.
        } else {
            if (app.state == ST_INQUIRY || app.state == ST_SCAN) {
                bt_transport_cancel_inquiry();
            }
            begin();
        }
        break;

    case APP_EV_SDP_DONE:
        if (app.state != ST_SDP) {
            break;
        }
        if (ev->scn > 0) {
            ESP_LOGI(TAG, "iAP2 service on RFCOMM channel %d", ev->scn);
            set_state(ST_CONNECTING);
            if (bt_transport_connect(app.peer, ev->scn) != ESP_OK) {
                backoff(5000, "spp connect could not start");
            }
        } else if (!app.sdp_tried_le) {
            start_sdp(true);
        } else {
            backoff(5000, "iPhone did not publish the iAP2 service (status/record above)");
        }
        break;

    case APP_EV_SPP_OPEN:
        if (app.state == ST_CONNECTING) {
            on_spp_open(ev);
        }
        break;

    case APP_EV_SPP_CLOSE:
        if (app.state == ST_CONNECTING) {
            backoff(5000, "rfcomm closed before opening");
        } else if (app.state == ST_RUNNING || app.state == ST_CLOSING) {
            app.io_stop = true; // reader exits → APP_EV_IO_EXIT
            set_state(ST_CLOSING);
        }
        break;

    case APP_EV_LINK_FAIL:
        if (app.state == ST_RUNNING) {
            app.io_stop = true;
            set_state(ST_CLOSING);
            bt_transport_disconnect(app.handle);
        }
        break;

    case APP_EV_IO_EXIT: {
        teardown_link();
        after_teardown_t after = app.after_teardown;
        app.after_teardown = AFTER_NONE;
        if (after == AFTER_SCAN) {
            start_scan_now();
        } else if (after == AFTER_BEGIN) {
            begin();
        } else {
            backoff(3000, "connection ended");
        }
        break;
    }
    }
}

static void log_status(void)
{
    iap2_link_stats_t ls;
    iap2_session_status_t ss;
    iap2_link_stats(app.link, &ls);
    iap2_session_status(app.session, &ss);
    ESP_LOGI(TAG, "link=%s in=%lu out=%lu csm=%lu | ident=%s auth=%d sub=%d fixes=%lu",
             iap2_link_state_name(iap2_link_state(app.link)), (unsigned long)ls.bytes_in,
             (unsigned long)ls.bytes_out, (unsigned long)ls.csm_messages,
             ss.identified ? "ok" : ss.identification_rejected ? "rejected" : ss.identification_started ? "sent" : "-",
             ss.authenticated, ss.subscribed, (unsigned long)ss.location_reports);
}

// Apply a web-requested target change (if any) to the live session and persist it.
static void apply_pending_target(void)
{
    xSemaphoreTake(app.lock, portMAX_DELAY);
    bool dirty = app.target_dirty;
    double lat = app.cur_lat, lon = app.cur_lon, alt = app.cur_alt;
    app.target_dirty = false;
    xSemaphoreGive(app.lock);
    if (!dirty) {
        return;
    }
    if (app.session) {
        iap2_session_set_target(app.session, lat, lon, alt);
    }
    save_cur(lat, lon, alt);
    ESP_LOGI(TAG, "active target set to %.6f, %.6f (alt %.0fm)", lat, lon, alt);
}

// Publish a snapshot the web task can read without touching session state.
static void publish_status(void)
{
    bool connected = app.fd >= 0;
    unsigned fixes = 0;
    if (app.session) {
        iap2_session_status_t ss;
        iap2_session_status(app.session, &ss);
        fixes = ss.location_reports;
        connected = connected && ss.authenticated;
    }
    xSemaphoreTake(app.lock, portMAX_DELAY);
    app.pub_connected = connected;
    app.pub_fixes = fixes;
    snprintf(app.pub_phase, sizeof(app.pub_phase), "%s", state_name(app.state));
    xSemaphoreGive(app.lock);
}

static void app_task(void *arg)
{
    for (;;) {
        app_event_t ev;
        if (xQueueReceive(app.queue, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {
            handle_event(&ev);
        }
        apply_pending_target();
        publish_status();
        int64_t now = now_ms();
        if (app.state == ST_RUNNING && app.link) {
            iap2_link_tick(app.link);
            iap2_session_tick(app.session);
            if (now - app.last_status_at >= 5000) {
                app.last_status_at = now;
                log_status();
            }
        }
        if (app.state == ST_BACKOFF && now >= app.retry_at) {
            begin();
        }
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    app.lock = xSemaphoreCreateMutex();
    load_cur();
    load_peer();

    esp_read_mac(app.own_mac, ESP_MAC_BT);
    app.queue = xQueueCreate(16, sizeof(app_event_t));
    ESP_ERROR_CHECK(bt_transport_init(app.queue, CONFIG_IAP2_DEVICE_NAME));

    // After the radio is up, so esp_fill_random() draws from the hardware RNG.
    const uint8_t *serial_seed = NULL;
#if CONFIG_IAP2_ID_ROTATE_SERIAL
    uint8_t random6[6];
    esp_fill_random(random6, sizeof(random6));
    serial_seed = random6;
#endif
    iap2_identity_init(&app.identity, CONFIG_IAP2_ID_NAME_PREFIX, CONFIG_IAP2_ID_MODEL,
                       CONFIG_IAP2_ID_MANUFACTURER, serial_seed);
    ESP_LOGI(TAG, "accessory identity: \"%s\" serial %s", app.identity.name, app.identity.serial);

#if IAP2_HAVE_IDENTITY
    app.cert = certificate_p7b_start;
    app.cert_len = (size_t)(certificate_p7b_end - certificate_p7b_start);
    app.signer = iap2_mfi_create(identity_pk8_start, (size_t)(identity_pk8_end - identity_pk8_start));
    if (app.signer == NULL) {
        ESP_LOGE(TAG, "MFi identity present but unusable; authentication will fail (see errors above)");
        app.cert = NULL;
        app.cert_len = 0;
    }
#else
    ESP_LOGW(TAG, "no MFi identity embedded; the iPhone will drop the link at authentication");
#endif

#if CONFIG_IAP2_FORGET_BONDS_ON_BOOT
    ESP_LOGW(TAG, "forgetting all bonded devices");
    bt_transport_forget_all_bonds();
#endif

    xTaskCreate(app_task, "app", 6144, NULL, 5, NULL);

#if CONFIG_IAP2_WIFI_ENABLE
    // Wi-Fi coexists with Classic BT on the shared 2.4 GHz radio (software coexistence).
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_err_t wrc = net_ui_start(CONFIG_IAP2_WIFI_SSID, CONFIG_IAP2_WIFI_PASS, CONFIG_IAP2_WIFI_CHANNEL);
    if (wrc != ESP_OK) {
        ESP_LOGE(TAG, "web console failed to start: %s", esp_err_to_name(wrc));
    }
#else
    ESP_LOGI(TAG, "Wi-Fi console disabled; target is the menuconfig value or the last saved one");
#endif
}
