// Bluetooth Classic plumbing: GAP (pairing, inquiry), SDP lookup of the iPhone's iAP2 service,
// and an SPP (RFCOMM) client connection in VFS mode. Every Bluedroid callback is turned into an
// app_event_t posted on the queue given to bt_transport_init(), so all decisions happen on the
// app task.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_bt_defs.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#define BT_NAME_LEN 32

typedef enum {
    APP_EV_BT_READY,       // SPP initialised, VFS registered
    APP_EV_SCAN_DEV,       // inquiry found a device: addr, name, is_phone
    APP_EV_DISCOVERY_DONE, // inquiry stopped
    APP_EV_SDP_DONE,       // SDP search finished: status, scn (<= 0 when the service was not found)
    APP_EV_SPP_OPEN,       // RFCOMM open: status (0 = ok), fd, handle
    APP_EV_SPP_CLOSE,      // RFCOMM closed
    APP_EV_IO_EXIT,        // reader task ended and closed the fd
    APP_EV_LINK_FAIL,      // iAP2 link reported a failure
    APP_EV_START_SCAN,     // web asked to scan for devices
    APP_EV_SET_PEER,       // web chose a peer: addr + has_addr (false = clear → auto)
} app_event_type_t;

typedef struct {
    app_event_type_t type;
    esp_bd_addr_t addr;
    int status;
    int scn;
    int fd;
    uint32_t handle;
    char name[BT_NAME_LEN]; // APP_EV_SCAN_DEV
    bool is_phone;          // APP_EV_SCAN_DEV
    bool has_addr;          // APP_EV_SET_PEER
} app_event_t;

/** The iAP2 service UUID the iPhone publishes over SDP: 00000000-deca-fade-deca-deafdecacafe. */
extern const uint8_t IAP2_SERVICE_UUID_BE[16];

esp_err_t bt_transport_init(QueueHandle_t events, const char *device_name);

/** Inquiry for ~10 s; posts APP_EV_SCAN_DEV for every device found, then APP_EV_DISCOVERY_DONE. */
esp_err_t bt_transport_start_inquiry(void);
esp_err_t bt_transport_cancel_inquiry(void);

/** First bonded device, if any. */
bool bt_transport_first_bonded(esp_bd_addr_t out);

/** SDP search for the iAP2 UUID. `little_endian` byte-swaps the UUID as a fallback. */
esp_err_t bt_transport_sdp_search(const esp_bd_addr_t addr, bool little_endian);

esp_err_t bt_transport_connect(const esp_bd_addr_t addr, int scn);
esp_err_t bt_transport_disconnect(uint32_t handle);

/** Bluedroid's bonding key store. */
void bt_transport_forget_all_bonds(void);

const char *bt_addr_str(const esp_bd_addr_t addr, char out[18]);
bool bt_addr_parse(const char *text, esp_bd_addr_t out);
