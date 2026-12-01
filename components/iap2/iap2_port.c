#include "iap2_port.h"

#include <stdlib.h>

#ifdef ESP_PLATFORM

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

struct iap2_mutex {
    SemaphoreHandle_t handle;
};

int64_t iap2_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

iap2_mutex_t *iap2_mutex_create(void)
{
    iap2_mutex_t *m = calloc(1, sizeof(*m));
    if (m == NULL) {
        return NULL;
    }
    m->handle = xSemaphoreCreateRecursiveMutex();
    if (m->handle == NULL) {
        free(m);
        return NULL;
    }
    return m;
}

void iap2_mutex_lock(iap2_mutex_t *m)
{
    xSemaphoreTakeRecursive(m->handle, portMAX_DELAY);
}

void iap2_mutex_unlock(iap2_mutex_t *m)
{
    xSemaphoreGiveRecursive(m->handle);
}

void iap2_mutex_destroy(iap2_mutex_t *m)
{
    if (m != NULL) {
        vSemaphoreDelete(m->handle);
        free(m);
    }
}

#else /* host build: single-threaded tests with a manual clock */

struct iap2_mutex {
    int depth;
};

int64_t iap2_host_clock_ms = 0;

int64_t iap2_now_ms(void)
{
    return iap2_host_clock_ms;
}

iap2_mutex_t *iap2_mutex_create(void)
{
    return calloc(1, sizeof(iap2_mutex_t));
}

void iap2_mutex_lock(iap2_mutex_t *m)
{
    m->depth++;
}

void iap2_mutex_unlock(iap2_mutex_t *m)
{
    m->depth--;
}

void iap2_mutex_destroy(iap2_mutex_t *m)
{
    free(m);
}

#endif
