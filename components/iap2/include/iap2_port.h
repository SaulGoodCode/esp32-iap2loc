// Platform glue for the iAP2 core: logging, monotonic clock and a recursive mutex.
// On ESP-IDF (ESP_PLATFORM defined) it maps to esp_log / esp_timer / FreeRTOS.
// Elsewhere it builds a minimal host variant used by the unit tests in test/host.
#pragma once

#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#define IAP2_LOGE(tag, fmt, ...) ESP_LOGE(tag, fmt, ##__VA_ARGS__)
#define IAP2_LOGW(tag, fmt, ...) ESP_LOGW(tag, fmt, ##__VA_ARGS__)
#define IAP2_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#define IAP2_LOGD(tag, fmt, ...) ESP_LOGD(tag, fmt, ##__VA_ARGS__)
#else
#include <stdio.h>
#define IAP2_LOGE(tag, fmt, ...) printf("E %s: " fmt "\n", tag, ##__VA_ARGS__)
#define IAP2_LOGW(tag, fmt, ...) printf("W %s: " fmt "\n", tag, ##__VA_ARGS__)
#define IAP2_LOGI(tag, fmt, ...) printf("I %s: " fmt "\n", tag, ##__VA_ARGS__)
#define IAP2_LOGD(tag, fmt, ...) ((void)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** Milliseconds from an arbitrary monotonic origin. */
int64_t iap2_now_ms(void);

typedef struct iap2_mutex iap2_mutex_t;

/** Recursive: callbacks fired under the lock may call back into the link. */
iap2_mutex_t *iap2_mutex_create(void);
void iap2_mutex_lock(iap2_mutex_t *m);
void iap2_mutex_unlock(iap2_mutex_t *m);
void iap2_mutex_destroy(iap2_mutex_t *m);

#ifndef ESP_PLATFORM
/** Host builds only: the value iap2_now_ms() returns, driven by the tests. */
extern int64_t iap2_host_clock_ms;
#endif

#ifdef __cplusplus
}
#endif
