/* senso4s_estado.c — ver senso4s_estado.h */
#include "senso4s_estado.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "senso4s";

static SemaphoreHandle_t s_mtx;
static bool s_seen;
static uint32_t s_last_ms;
static senso4s_adv_t s_adv;

void senso4s_estado_init(void)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
}

static uint32_t ahora_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000LL);
}

static void formato_mac(const uint8_t mac[6], char out[18])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool senso4s_estado_aplicar(const senso4s_adv_t *adv)
{
    if (!adv) return false;
    if (!s_mtx) senso4s_estado_init();
    if (!s_mtx) return false;

    bool cambio = false;
    char mac[18];
    formato_mac(adv->mac, mac);

    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        cambio = !s_seen ||
                 s_adv.is_plus != adv->is_plus ||
                 s_adv.level_pct != adv->level_pct ||
                 s_adv.battery_pct != adv->battery_pct ||
                 s_adv.usage_mode != adv->usage_mode ||
                 s_adv.anomalies != adv->anomalies ||
                 s_adv.error_code != adv->error_code ||
                 memcmp(s_adv.mac, adv->mac, sizeof(s_adv.mac)) != 0;
        s_seen = true;
        s_last_ms = ahora_ms();
        s_adv = *adv;
        xSemaphoreGive(s_mtx);
    }

    if (cambio) {
        ESP_LOGI(TAG, "Senso4s%s MAC=%s nivel=%d%% bateria=%u%% modo=%u "
                      "alertas=0x%02X error=0x%02X",
                 adv->is_plus ? " Plus" : "", mac, adv->level_pct,
                 (unsigned)adv->battery_pct, (unsigned)adv->usage_mode,
                 (unsigned)adv->anomalies, (unsigned)adv->error_code);
    }
    return cambio;
}

void senso4s_estado_get(senso4s_estado_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->level_pct = -1;
    if (!s_mtx) senso4s_estado_init();
    if (!s_mtx) return;

    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_seen) {
            const uint32_t ms = ahora_ms() - s_last_ms;
            out->seen = true;
            out->age_s = ms / 1000u;
            out->fresh = ms < SENSO4S_FRESCO_MS;
            formato_mac(s_adv.mac, out->mac);
            out->plus = s_adv.is_plus;
            out->level_pct = s_adv.level_pct;
            out->battery_pct = s_adv.battery_pct;
            out->usage_mode = s_adv.usage_mode;
            out->anomalies = s_adv.anomalies;
            out->error_code = s_adv.error_code;
        }
        xSemaphoreGive(s_mtx);
    }
}
