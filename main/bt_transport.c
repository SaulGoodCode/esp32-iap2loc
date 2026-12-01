#include "bt_transport.h"

#include <stdio.h>
#include <string.h>

#include "esp_bt.h"
#include "esp_mac.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "esp_sdp_api.h"
#include "esp_spp_api.h"
#include "sdkconfig.h"

static const char *TAG = "bt";

const uint8_t IAP2_SERVICE_UUID_BE[16] = {
    0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xfe,
};

static QueueHandle_t s_events;

static void post(const app_event_t *ev)
{
    if (xQueueSend(s_events, ev, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGE(TAG, "event queue full, dropped event %d", ev->type);
    }
}

const char *bt_addr_str(const esp_bd_addr_t a, char out[18])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[0], a[1], a[2], a[3], a[4], a[5]);
    return out;
}

bool bt_addr_parse(const char *text, esp_bd_addr_t out)
{
    unsigned v[6];
    if (text == NULL || sscanf(text, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (v[i] > 0xFF) {
            return false;
        }
        out[i] = (uint8_t)v[i];
    }
    return true;
}

/* ---- GAP ----------------------------------------------------------------------------- */

static void handle_inquiry_result(esp_bt_gap_cb_param_t *param)
{
    uint32_t cod = 0;
    char name[ESP_BT_GAP_MAX_BDNAME_LEN + 1] = {0};

    for (int i = 0; i < param->disc_res.num_prop; i++) {
        esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
        if (p->type == ESP_BT_GAP_DEV_PROP_COD) {
            cod = *(uint32_t *)p->val;
        } else if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME && name[0] == 0) {
            int len = p->len < ESP_BT_GAP_MAX_BDNAME_LEN ? p->len : ESP_BT_GAP_MAX_BDNAME_LEN;
            memcpy(name, p->val, len);
            name[len] = 0;
        } else if (p->type == ESP_BT_GAP_DEV_PROP_EIR && name[0] == 0) {
            uint8_t len = 0;
            uint8_t *eir_name = esp_bt_gap_resolve_eir_data(p->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
            if (eir_name == NULL) {
                eir_name = esp_bt_gap_resolve_eir_data(p->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
            }
            if (eir_name != NULL) {
                len = len < ESP_BT_GAP_MAX_BDNAME_LEN ? len : ESP_BT_GAP_MAX_BDNAME_LEN;
                memcpy(name, eir_name, len);
                name[len] = 0;
            }
        }
    }

    char addr[18];
    bool phone = esp_bt_gap_get_cod_major_dev(cod) == ESP_BT_COD_MAJOR_DEV_PHONE;
    ESP_LOGI(TAG, "inquiry: %s cod=0x%06lx%s name=\"%s\"", bt_addr_str(param->disc_res.bda, addr),
             (unsigned long)cod, phone ? " (phone)" : "", name);

    // Report every device; the app task records them for the web UI and decides what to connect to.
    app_event_t ev = {.type = APP_EV_SCAN_DEV, .is_phone = phone};
    memcpy(ev.addr, param->disc_res.bda, sizeof(esp_bd_addr_t));
    size_t nl = strnlen(name, sizeof(ev.name) - 1); // name may be up to 248 bytes; keep 31 + NUL
    memcpy(ev.name, name, nl);
    post(&ev);
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    char addr[18];
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT:
        handle_inquiry_result(param);
        break;

    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            app_event_t ev = {.type = APP_EV_DISCOVERY_DONE};
            post(&ev);
        }
        break;

    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "paired with %s (%s)", param->auth_cmpl.device_name,
                     bt_addr_str(param->auth_cmpl.bda, addr));
        } else {
            ESP_LOGE(TAG, "pairing failed, status %d", param->auth_cmpl.stat);
        }
        break;

    case ESP_BT_GAP_CFM_REQ_EVT:
        // Numeric comparison: the iPhone shows the same number and asks the user to confirm.
        ESP_LOGW(TAG, "pairing code %06lu — confirm the same number on the iPhone",
                 (unsigned long)param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;

    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGW(TAG, "passkey %06lu", (unsigned long)param->key_notif.passkey);
        break;

    case ESP_BT_GAP_PIN_REQ_EVT: {
        // Legacy pairing fallback; iPhones use SSP, so this should not normally happen.
        esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
        esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
        break;
    }

    case ESP_BT_GAP_MODE_CHG_EVT:
        ESP_LOGD(TAG, "power mode %d", param->mode_chg.mode);
        break;

    default:
        ESP_LOGD(TAG, "gap event %d", event);
        break;
    }
}

esp_err_t bt_transport_start_inquiry(void)
{
    // 0x08 * 1.28 s ≈ 10 s; unlimited responses.
    return esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 0x08, 0);
}

esp_err_t bt_transport_cancel_inquiry(void)
{
    return esp_bt_gap_cancel_discovery();
}

bool bt_transport_first_bonded(esp_bd_addr_t out)
{
    int count = esp_bt_gap_get_bond_device_num();
    if (count <= 0) {
        return false;
    }
    esp_bd_addr_t list[8];
    int n = count < 8 ? count : 8;
    if (esp_bt_gap_get_bond_device_list(&n, list) != ESP_OK || n <= 0) {
        return false;
    }
    memcpy(out, list[0], sizeof(esp_bd_addr_t));
    return true;
}

void bt_transport_forget_all_bonds(void)
{
    esp_bd_addr_t list[8];
    int n = 8;
    if (esp_bt_gap_get_bond_device_list(&n, list) == ESP_OK) {
        for (int i = 0; i < n; i++) {
            esp_bt_gap_remove_bond_device(list[i]);
        }
    }
}

/* ---- SDP ----------------------------------------------------------------------------- */

static void sdp_cb(esp_sdp_cb_event_t event, esp_sdp_cb_param_t *param)
{
    switch (event) {
    case ESP_SDP_INIT_EVT:
        ESP_LOGI(TAG, "sdp init status %d", param->init.status);
        break;

    case ESP_SDP_SEARCH_COMP_EVT: {
        app_event_t ev = {.type = APP_EV_SDP_DONE, .status = param->search.status, .scn = -1};
        memcpy(ev.addr, param->search.remote_addr, sizeof(esp_bd_addr_t));
        ESP_LOGI(TAG, "sdp search status %d, %d record(s)", param->search.status, param->search.record_count);
        for (int i = 0; i < param->search.record_count; i++) {
            esp_bluetooth_sdp_hdr_overlay_t *hdr = &param->search.records[i].hdr;
            ESP_LOGI(TAG, "  record %d: type %d, rfcomm %d, l2cap psm %d, name \"%.*s\"", i, hdr->type,
                     (int)hdr->rfcomm_channel_number, (int)hdr->l2cap_psm, (int)hdr->service_name_length,
                     hdr->service_name ? hdr->service_name : "");
            if (ev.scn <= 0 && hdr->rfcomm_channel_number > 0) {
                ev.scn = (int)hdr->rfcomm_channel_number;
            }
        }
        post(&ev);
        break;
    }

    default:
        break;
    }
}

esp_err_t bt_transport_sdp_search(const esp_bd_addr_t addr, bool little_endian)
{
    esp_bt_uuid_t uuid = {.len = ESP_UUID_LEN_128};
    for (int i = 0; i < 16; i++) {
        uuid.uuid.uuid128[i] = little_endian ? IAP2_SERVICE_UUID_BE[15 - i] : IAP2_SERVICE_UUID_BE[i];
    }
    esp_bd_addr_t a;
    memcpy(a, addr, sizeof(a));
    return esp_sdp_search_record(a, uuid);
}

/* ---- SPP ----------------------------------------------------------------------------- */

static void spp_cb(esp_spp_cb_event_t event, esp_spp_cb_param_t *param)
{
    switch (event) {
    case ESP_SPP_INIT_EVT:
        if (param->init.status == ESP_SPP_SUCCESS) {
            esp_spp_vfs_register();
        } else {
            ESP_LOGE(TAG, "spp init failed: %d", param->init.status);
        }
        break;

    case ESP_SPP_VFS_REGISTER_EVT:
        if (param->vfs_register.status == ESP_SPP_SUCCESS) {
            app_event_t ev = {.type = APP_EV_BT_READY};
            post(&ev);
        } else {
            ESP_LOGE(TAG, "spp vfs register failed: %d", param->vfs_register.status);
        }
        break;

    case ESP_SPP_OPEN_EVT: {
        app_event_t ev = {
            .type = APP_EV_SPP_OPEN,
            .status = param->open.status,
            .fd = param->open.fd,
            .handle = param->open.handle,
        };
        memcpy(ev.addr, param->open.rem_bda, sizeof(esp_bd_addr_t));
        post(&ev);
        break;
    }

    case ESP_SPP_CL_INIT_EVT:
        if (param->cl_init.status != ESP_SPP_SUCCESS) {
            ESP_LOGE(TAG, "spp client init failed: %d", param->cl_init.status);
            app_event_t ev = {.type = APP_EV_SPP_OPEN, .status = param->cl_init.status, .fd = -1};
            post(&ev);
        }
        break;

    case ESP_SPP_CLOSE_EVT: {
        ESP_LOGI(TAG, "spp closed (status %d, handle %lu)", param->close.status,
                 (unsigned long)param->close.handle);
        app_event_t ev = {.type = APP_EV_SPP_CLOSE, .handle = param->close.handle};
        post(&ev);
        break;
    }

    default:
        ESP_LOGD(TAG, "spp event %d", event);
        break;
    }
}

esp_err_t bt_transport_connect(const esp_bd_addr_t addr, int scn)
{
    esp_bd_addr_t a;
    memcpy(a, addr, sizeof(a));
    // Authenticate + encrypt: the first connection triggers SSP pairing with the iPhone.
    return esp_spp_connect(ESP_SPP_SEC_AUTHENTICATE | ESP_SPP_SEC_ENCRYPT, ESP_SPP_ROLE_MASTER, (uint8_t)scn, a);
}

esp_err_t bt_transport_disconnect(uint32_t handle)
{
    return esp_spp_disconnect(handle);
}

/* ---- init ---------------------------------------------------------------------------- */

esp_err_t bt_transport_init(QueueHandle_t events, const char *device_name)
{
    s_events = events;

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bd_cfg.ssp_en = true;
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bd_cfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    ESP_ERROR_CHECK(esp_bt_gap_register_callback(gap_cb));
    ESP_ERROR_CHECK(esp_bt_gap_set_device_name(device_name));

    // DisplayYesNo → numeric comparison, so pairing shows a number on both sides.
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO;
    ESP_ERROR_CHECK(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap)));

    ESP_ERROR_CHECK(esp_sdp_register_callback(sdp_cb));
    ESP_ERROR_CHECK(esp_sdp_init());

    ESP_ERROR_CHECK(esp_spp_register_callback(spp_cb));
    esp_spp_cfg_t spp_cfg = {
        .mode = ESP_SPP_MODE_VFS,
        .enable_l2cap_ertm = true,
        .tx_buffer_size = ESP_SPP_MAX_TX_BUFFER_SIZE,
    };
    ESP_ERROR_CHECK(esp_spp_enhanced_init(&spp_cfg));

    ESP_ERROR_CHECK(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE));

    uint8_t own[6];
    char addr[18];
    esp_read_mac(own, ESP_MAC_BT);
    ESP_LOGI(TAG, "bluetooth up as \"%s\" (%s)", device_name, bt_addr_str(own, addr));
    return ESP_OK;
}
