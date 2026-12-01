// SoftAP + HTTP control console: a Wi-Fi hotspot serving a one-page UI to set the target
// coordinate and manage a short list of saved favourites (persisted in NVS).
#pragma once

#include "esp_err.h"

/** Brings up the SoftAP and the HTTP server. Call after nvs, netif and the default event loop. */
esp_err_t net_ui_start(const char *ssid, const char *password, int channel);
