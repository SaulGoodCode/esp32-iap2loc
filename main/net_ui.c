#include "net_ui.h"

#include <string.h>

#include "app_iface.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs.h"

static const char *TAG = "net_ui";

#define FAV_MAX 8
#define FAV_NAME 24
#define NVS_NS "iap2loc"

typedef struct {
    char name[FAV_NAME];
    double lat, lon, alt;
} fav_t;

// Only ever touched by the single esp_http_server task, so no lock is needed.
static fav_t s_favs[FAV_MAX];
static int s_fav_count;

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

/* ---- favourites in NVS --------------------------------------------------------------- */

static void favs_load(void)
{
    s_fav_count = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_favs);
    if (nvs_get_blob(h, "favs", s_favs, &len) == ESP_OK) {
        s_fav_count = (int)(len / sizeof(fav_t));
        if (s_fav_count > FAV_MAX) {
            s_fav_count = FAV_MAX;
        }
    }
    nvs_close(h);
}

static void favs_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "cannot open NVS to save favourites");
        return;
    }
    nvs_set_blob(h, "favs", s_favs, (size_t)s_fav_count * sizeof(fav_t));
    nvs_commit(h);
    nvs_close(h);
}

/* ---- JSON helpers -------------------------------------------------------------------- */

// Reads the request body into a NUL-terminated buffer. Returns bytes read, or -1.
static int recv_body(httpd_req_t *req, char *buf, size_t cap)
{
    if (req->content_len >= cap) {
        return -1;
    }
    int total = 0;
    while (total < (int)req->content_len) {
        int r = httpd_req_recv(req, buf + total, req->content_len - total);
        if (r <= 0) {
            return -1;
        }
        total += r;
    }
    buf[total] = '\0';
    return total;
}

static bool json_num(const cJSON *o, const char *key, double *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsNumber(v)) {
        return false;
    }
    *out = v->valuedouble;
    return true;
}

/* ---- HTTP handlers ------------------------------------------------------------------- */

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // EMBED_FILES stores raw bytes with no trailing NUL, so the length is end - start.
    return httpd_resp_send(req, (const char *)index_html_start, index_html_end - index_html_start);
}

static esp_err_t h_state(httpd_req_t *req)
{
    double lat = 0, lon = 0, alt = 0;
    bool connected = false;
    unsigned fixes = 0;
    char phase[16] = "";
    app_get_status(&lat, &lon, &alt, &connected, phase, sizeof(phase), &fixes);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "connected", connected);
    cJSON_AddStringToObject(root, "phase", phase);
    cJSON_AddNumberToObject(root, "fixes", fixes);
    cJSON_AddNumberToObject(root, "lat", lat);
    cJSON_AddNumberToObject(root, "lon", lon);
    cJSON_AddNumberToObject(root, "alt", alt);

    char peer[18];
    bool has_peer = false;
    app_get_peer(peer, &has_peer);
    cJSON_AddStringToObject(root, "peer", peer);
    cJSON_AddBoolToObject(root, "has_peer", has_peer);

    app_scan_dev_t devs[16];
    bool scanning = false;
    int nd = app_scan_list(devs, 16, &scanning);
    cJSON_AddBoolToObject(root, "scanning", scanning);
    cJSON *list = cJSON_AddArrayToObject(root, "devices");
    for (int i = 0; i < nd; i++) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "mac", devs[i].mac);
        cJSON_AddStringToObject(d, "name", devs[i].name);
        cJSON_AddBoolToObject(d, "is_phone", devs[i].is_phone);
        cJSON_AddItemToArray(list, d);
    }

    cJSON *favs = cJSON_AddArrayToObject(root, "favs");
    for (int i = 0; i < s_fav_count; i++) {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "name", s_favs[i].name);
        cJSON_AddNumberToObject(f, "lat", s_favs[i].lat);
        cJSON_AddNumberToObject(f, "lon", s_favs[i].lon);
        cJSON_AddNumberToObject(f, "alt", s_favs[i].alt);
        cJSON_AddItemToArray(favs, f);
    }

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text == NULL) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t rc = httpd_resp_sendstr(req, text);
    cJSON_free(text);
    return rc;
}

static esp_err_t h_apply(httpd_req_t *req)
{
    char body[256];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    }
    cJSON *o = cJSON_Parse(body);
    double lat, lon, alt = 0;
    bool ok = o && json_num(o, "lat", &lat) && json_num(o, "lon", &lon);
    if (ok) {
        json_num(o, "alt", &alt);
        ok = app_set_target(lat, lon, alt);
    }
    cJSON_Delete(o);
    if (!ok) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid coordinate");
    }
    ESP_LOGI(TAG, "web applied target %.6f, %.6f", lat, lon);
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t h_fav_add(httpd_req_t *req)
{
    char body[256];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    }
    cJSON *o = cJSON_Parse(body);
    const cJSON *name = o ? cJSON_GetObjectItemCaseSensitive(o, "name") : NULL;
    double lat, lon, alt = 0;
    bool ok = cJSON_IsString(name) && name->valuestring[0] && json_num(o, "lat", &lat) &&
              json_num(o, "lon", &lon) && lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180;
    if (ok) {
        json_num(o, "alt", &alt);
        if (s_fav_count >= FAV_MAX) {
            ok = false;
        } else {
            fav_t *f = &s_favs[s_fav_count++];
            memset(f, 0, sizeof(*f));
            snprintf(f->name, sizeof(f->name), "%s", name->valuestring);
            f->lat = lat;
            f->lon = lon;
            f->alt = alt;
            favs_save();
        }
    }
    cJSON_Delete(o);
    return ok ? httpd_resp_sendstr(req, "ok")
              : httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "full or invalid");
}

static esp_err_t h_fav_del(httpd_req_t *req)
{
    char body[128];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    }
    cJSON *o = cJSON_Parse(body);
    double idx;
    bool ok = o && json_num(o, "index", &idx) && idx >= 0 && idx < s_fav_count;
    if (ok) {
        int i = (int)idx;
        memmove(&s_favs[i], &s_favs[i + 1], (size_t)(s_fav_count - i - 1) * sizeof(fav_t));
        s_fav_count--;
        favs_save();
    }
    cJSON_Delete(o);
    return ok ? httpd_resp_sendstr(req, "ok")
              : httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad index");
}

static esp_err_t h_scan(httpd_req_t *req)
{
    app_request_scan();
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t h_peer(httpd_req_t *req)
{
    char body[128];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    }
    cJSON *o = cJSON_Parse(body);
    const cJSON *mac = o ? cJSON_GetObjectItemCaseSensitive(o, "mac") : NULL;
    // A string MAC chooses it; null or "" clears back to auto.
    const char *s = cJSON_IsString(mac) ? mac->valuestring : "";
    bool ok = app_set_peer(s);
    cJSON_Delete(o);
    if (!ok) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad MAC");
    }
    ESP_LOGI(TAG, "web set peer: %s", s[0] ? s : "(auto)");
    return httpd_resp_sendstr(req, "ok");
}

/* ---- Wi-Fi SoftAP -------------------------------------------------------------------- */

static esp_err_t wifi_softap(const char *ssid, const char *password, int channel)
{
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wc = {0};
    snprintf((char *)wc.ap.ssid, sizeof(wc.ap.ssid), "%s", ssid);
    wc.ap.ssid_len = (uint8_t)strlen((char *)wc.ap.ssid);
    wc.ap.channel = (uint8_t)channel;
    wc.ap.max_connection = 4;
    wc.ap.beacon_interval = 100;
    if (password && strlen(password) >= 8) {
        snprintf((char *)wc.ap.password, sizeof(wc.ap.password), "%s", password);
        wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        wc.ap.authmode = WIFI_AUTH_OPEN; // password too short → open network
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "SoftAP \"%s\" (%s) on channel %d, console at http://192.168.4.1/", ssid,
             wc.ap.authmode == WIFI_AUTH_OPEN ? "open" : "WPA2", channel);
    return ESP_OK;
}

esp_err_t net_ui_start(const char *ssid, const char *password, int channel)
{
    favs_load();
    ESP_ERROR_CHECK(wifi_softap(ssid, password, channel));

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144; // cJSON + NVS need more than the 4 KB default
    config.lru_purge_enable = true;
    httpd_handle_t server = NULL;
    esp_err_t rc = httpd_start(&server, &config);
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(rc));
        return rc;
    }

    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = h_index},
        {.uri = "/api/state", .method = HTTP_GET, .handler = h_state},
        {.uri = "/api/apply", .method = HTTP_POST, .handler = h_apply},
        {.uri = "/api/fav/add", .method = HTTP_POST, .handler = h_fav_add},
        {.uri = "/api/fav/del", .method = HTTP_POST, .handler = h_fav_del},
        {.uri = "/api/scan", .method = HTTP_POST, .handler = h_scan},
        {.uri = "/api/peer", .method = HTTP_POST, .handler = h_peer},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &routes[i]));
    }
    return ESP_OK;
}
