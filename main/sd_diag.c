#include "sd_diag.h"
#include "log_capture/log_capture.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#define SD_DIAG_NS            "sd_diag"
#define SD_DIAG_KEY           "ultimo"
#define SD_DIAG_VERSION       1u

/* Las lineas que se guardan del ring: 5 x 95 + 5 saltos = 480; el buffer es
 * 512 para que sobre el NUL. */
#define SD_DIAG_TEXTO_LINEAS  5
#define SD_DIAG_TEXTO_LARGO   95
#define SD_DIAG_DETALLE       512

#define SD_DIAG_CAUSA_NO_MONTADA  0x01u
#define SD_DIAG_CAUSA_DATALOGGER  0x02u
#define SD_DIAG_CAUSA_VIAJE       0x04u

typedef struct {
    uint32_t version;
    uint32_t episodios;
    uint64_t epoch_fallo;
    uint64_t uptime_s_fallo;
    uint64_t epoch_recuperado;
    uint64_t uptime_s_recuperado;
    uint8_t  causa;
    uint8_t  recuperado;
    uint8_t  estado_sd;
    uint8_t  reservado;
    int32_t  fallos_datalogger;
    uint32_t fallos_viaje;
    char     detalle[SD_DIAG_DETALLE];
} sd_diag_registro_t;

static const char *TAG = "sd_diag";

/* Buzon de un solo registro: el timer de LVGL deja el ultimo estado y avisa;
 * la tarea lo escribe. Asi nunca se mete NVS en LVGL y, si llegan dos
 * transiciones seguidas, se guarda la ultima (no se pisa con una vieja).
 * (Auditoria SD del 20-dic-2026, C10.) */
static SemaphoreHandle_t s_pend_mutex = NULL;
static TaskHandle_t s_tarea = NULL;
static bool s_pendiente_valido = false;
static sd_diag_registro_t s_pendiente;
static bool s_inited = false;
static bool s_actual_valido = false;
static bool s_rojo = false;             /* estado del icono en la ultima observacion */
static bool s_episodio_guardado = false; /* ya se ha anotado un episodio en este arranque */
static sd_diag_registro_t s_actual;

static void sd_diag_guardar_nvs(const sd_diag_registro_t *r)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(SD_DIAG_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, SD_DIAG_KEY, r, sizeof(*r));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no he podido guardar el ultimo fallo en NVS: %s",
                 esp_err_to_name(err));
    }
}

/* La escritura NVS va en una tarea aparte: el observer corre en el timer de
 * LVGL y no debe meter flash en el render. */
static void sd_diag_tarea(void *arg)
{
    (void)arg;
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            sd_diag_registro_t r;
            xSemaphoreTake(s_pend_mutex, portMAX_DELAY);
            if (!s_pendiente_valido) {
                xSemaphoreGive(s_pend_mutex);
                break;
            }
            r = s_pendiente;
            s_pendiente_valido = false;
            xSemaphoreGive(s_pend_mutex);
            sd_diag_guardar_nvs(&r);
            /* Vuelve a mirar el buzon: si mientras escribia llego otro estado,
             * se guarda el ultimo sin esperar otra notificacion. */
        }
    }
}

static void sd_diag_encolar(const sd_diag_registro_t *r)
{
    if (!s_pend_mutex || !s_tarea) {
        ESP_LOGW(TAG, "sin tarea sd_diag: no guardo el fallo en NVS");
        return;
    }
    if (xSemaphoreTake(s_pend_mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
        ESP_LOGW(TAG, "buzon sd_diag ocupado: no guardo este cambio");
        return;
    }
    s_pendiente = *r;
    s_pendiente_valido = true;
    xSemaphoreGive(s_pend_mutex);
    xTaskNotifyGive(s_tarea);
}

static void sd_diag_fecha(uint64_t epoch, uint64_t uptime_s, bool utc,
                          char *out, size_t out_len)
{
    time_t t = (time_t)epoch;
    struct tm tm;
    bool ok = false;
    if (epoch >= 1577836800ULL) {   /* 2020-01-01: reloj con fecha razonable */
        if (utc) ok = (gmtime_r(&t, &tm) != NULL);
        else     ok = (localtime_r(&t, &tm) != NULL);
    }
    if (ok) {
        snprintf(out, out_len, "%02d/%02d %02d:%02d",
                 tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min);
    } else {
        snprintf(out, out_len, "arranque+%llus", (unsigned long long)uptime_s);
    }
}

static void sd_diag_causa_txt(const sd_diag_registro_t *r, char *out, size_t out_len)
{
    size_t used = 0;
    out[0] = 0;
    if (r->causa & SD_DIAG_CAUSA_NO_MONTADA) {
        int n = snprintf(out + used, out_len - used, "%sno montada",
                         used ? "+" : "");
        if (n > 0) used = (size_t)n < out_len - used ? used + (size_t)n : out_len - 1;
    }
    if (r->causa & SD_DIAG_CAUSA_DATALOGGER) {
        int n = snprintf(out + used, out_len - used, "%sdatalogger x%d",
                         used ? "+" : "", (int)r->fallos_datalogger);
        if (n > 0) used = (size_t)n < out_len - used ? used + (size_t)n : out_len - 1;
    }
    if (r->causa & SD_DIAG_CAUSA_VIAJE) {
        int n = snprintf(out + used, out_len - used, "%sviaje x%u",
                         used ? "+" : "", (unsigned)r->fallos_viaje);
        if (n > 0) used = (size_t)n < out_len - used ? used + (size_t)n : out_len - 1;
    }
    if (used == 0) snprintf(out, out_len, "desconocida");
}

static void sd_diag_log_guardado(const sd_diag_registro_t *r)
{
    char cuando[32], causas[96], rec[32];
    sd_diag_fecha(r->epoch_fallo, r->uptime_s_fallo, true, cuando, sizeof(cuando));
    sd_diag_causa_txt(r, causas, sizeof(causas));
    if (r->recuperado) {
        char rcuando[32];
        sd_diag_fecha(r->epoch_recuperado, r->uptime_s_recuperado, true,
                      rcuando, sizeof(rcuando));
        snprintf(rec, sizeof(rec), "recuperado %s UTC", rcuando);
    } else {
        snprintf(rec, sizeof(rec), "SIN recuperar");
    }
    ESP_LOGW(TAG, "ULTIMO FALLO SD: %s UTC; %s; dl=%d viaje=%u; "
                  "episodios=%u; %s",
             cuando, causas, (int)r->fallos_datalogger, (unsigned)r->fallos_viaje,
             (unsigned)r->episodios, rec);
    if (r->detalle[0]) {
        char copia[SD_DIAG_DETALLE];
        snprintf(copia, sizeof(copia), "%s", r->detalle);
        char *save = NULL;
        char *linea = strtok_r(copia, "\n", &save);
        for (int i = 0; linea && i < SD_DIAG_TEXTO_LINEAS; ++i) {
            ESP_LOGW(TAG, "  detalle SD: %s", linea);
            linea = strtok_r(NULL, "\n", &save);
        }
    }
}

void sd_diag_init(void)
{
    if (s_inited) return;
    s_inited = true;
    s_rojo = false;
    s_episodio_guardado = false;
    s_actual_valido = false;

    nvs_handle_t h;
    if (nvs_open(SD_DIAG_NS, NVS_READONLY, &h) == ESP_OK) {
        sd_diag_registro_t r = {0};
        size_t len = sizeof(r);
        esp_err_t err = nvs_get_blob(h, SD_DIAG_KEY, &r, &len);
        nvs_close(h);
        if (err == ESP_OK && len == sizeof(r) && r.version == SD_DIAG_VERSION) {
            s_actual = r;
            s_actual_valido = true;
            sd_diag_log_guardado(&r);
        } else if (err == ESP_OK) {
            ESP_LOGW(TAG, "registro SD en NVS con formato desconocido "
                          "(len=%u, version=%u): se ignora",
                     (unsigned)len, (unsigned)r.version);
        }
    }

    s_pend_mutex = xSemaphoreCreateMutex();
    if (s_pend_mutex) {
        if (xTaskCreate(sd_diag_tarea, "sd_diag", 6144, NULL, 2, &s_tarea) != pdPASS) {
            s_tarea = NULL;
            vSemaphoreDelete(s_pend_mutex);
            s_pend_mutex = NULL;
            ESP_LOGW(TAG, "no he podido crear la tarea sd_diag: no se guardara en NVS");
        }
    } else {
        ESP_LOGW(TAG, "sin memoria para el buzon sd_diag: no se guardara en NVS");
    }
}

static uint8_t sd_diag_causa(datalogger_sd_estado_t estado_sd, uint32_t fallos_viaje)
{
    uint8_t causa = 0;
    if (estado_sd == DL_SD_NO_MONTADA) causa |= SD_DIAG_CAUSA_NO_MONTADA;
    if (estado_sd == DL_SD_FALLOS)     causa |= SD_DIAG_CAUSA_DATALOGGER;
    if (fallos_viaje > 0)              causa |= SD_DIAG_CAUSA_VIAJE;
    return causa;
}

static void sd_diag_nuevo_registro(uint8_t causa, datalogger_sd_estado_t estado_sd,
                                   int fallos_datalogger, uint32_t fallos_viaje)
{
    sd_diag_registro_t r;
    memset(&r, 0, sizeof(r));
    r.version = SD_DIAG_VERSION;
    r.episodios = (s_actual_valido ? s_actual.episodios : 0u) + 1u;
    r.epoch_fallo = (uint64_t)time(NULL);
    r.uptime_s_fallo = (uint64_t)(esp_timer_get_time() / 1000000LL);
    r.causa = causa;
    r.estado_sd = (uint8_t)estado_sd;
    r.fallos_datalogger = fallos_datalogger;
    r.fallos_viaje = fallos_viaje;
    log_capture_ultimos_errores(r.detalle, sizeof(r.detalle), SD_DIAG_TEXTO_LINEAS);
    s_actual = r;
    s_actual_valido = true;
    sd_diag_encolar(&r);
    ESP_LOGW(TAG, "FALLO SD anotado en NVS: causa=0x%02x dl=%d viaje=%u",
             (unsigned)causa, fallos_datalogger, (unsigned)fallos_viaje);
}

static void sd_diag_actualizar_causa(uint8_t causa, datalogger_sd_estado_t estado_sd,
                                     int fallos_datalogger, uint32_t fallos_viaje)
{
    if (!s_actual_valido) return;
    uint8_t nuevas = (uint8_t)(causa & ~s_actual.causa);
    if (!nuevas) return;
    s_actual.causa |= nuevas;
    s_actual.estado_sd = (uint8_t)estado_sd;
    /* Solo se actualizan los contadores de las causas nuevas: si el datalogger
     * ya estaba en el episodio y se suma un fallo de viaje, no se pisa su
     * contador con un 0 que ahora mismo no aplica. */
    if (nuevas & SD_DIAG_CAUSA_DATALOGGER) s_actual.fallos_datalogger = fallos_datalogger;
    if (nuevas & SD_DIAG_CAUSA_VIAJE) s_actual.fallos_viaje = fallos_viaje;
    log_capture_ultimos_errores(s_actual.detalle, sizeof(s_actual.detalle),
                                SD_DIAG_TEXTO_LINEAS);
    sd_diag_encolar(&s_actual);
    ESP_LOGW(TAG, "SD: nueva causa en el mismo fallo (0x%02x), registro actualizado",
             (unsigned)nuevas);
}

static void sd_diag_marcar_recuperado(const char *motivo)
{
    if (!s_actual_valido) return;
    s_actual.recuperado = 1;
    s_actual.epoch_recuperado = (uint64_t)time(NULL);
    s_actual.uptime_s_recuperado =
        (uint64_t)(esp_timer_get_time() / 1000000LL);
    sd_diag_encolar(&s_actual);
    ESP_LOGI(TAG, "SD recuperada (%s); registro NVS actualizado", motivo);
}

void sd_diag_observar(datalogger_sd_estado_t estado_sd,
                      int fallos_datalogger,
                      uint32_t fallos_viaje)
{
    if (!s_inited) return;
    /* La UI arranca antes de que datalogger_init() monte la SD: hasta que ese
     * intento termina, DL_SD_NO_MONTADA significa "aun no", no "fallo". */
    if (!datalogger_sd_init_done()) return;

    const uint8_t causa = sd_diag_causa(estado_sd, fallos_viaje);
    const bool rojo = (causa != 0);
    const bool sd_ok = (estado_sd == DL_SD_OK && fallos_viaje == 0);

    if (rojo) {
        if (!s_rojo) {
            /* Entrada en rojo. Se guarda UN episodio por arranque (el primero)
             * para no castigar la NVS si el icono parpadea; si mas tarde
             * aparece una causa nueva, se guarda tambien esa. */
            s_rojo = true;
            bool guardar = !s_episodio_guardado;
            if (!guardar && s_actual_valido && (causa & ~s_actual.causa)) {
                guardar = true;
            }
            if (guardar) {
                if (!s_episodio_guardado
                    && causa == SD_DIAG_CAUSA_NO_MONTADA
                    && s_actual_valido && s_actual.causa != 0
                    && !s_actual.recuperado) {
                    /* No montar al arrancar es un estado visible en la pantalla
                     * (y puede ser consecuencia del fallo anterior). No se pisa
                     * el ultimo fallo con detalle por un NO_MONTADA de arranque:
                     * se conserva para cuando la tarjeta vuelva. */
                    s_episodio_guardado = true;
                    ESP_LOGW(TAG, "SD no monto al arrancar; conservo el ultimo "
                                  "fallo con detalle (0x%02x)",
                             (unsigned)s_actual.causa);
                } else {
                    sd_diag_nuevo_registro(causa, estado_sd,
                                           fallos_datalogger, fallos_viaje);
                    s_episodio_guardado = true;
                }
            }
        } else {
            /* Sigue en rojo: si se suma otra causa al mismo episodio, se
             * apunta. Si la causa ya estaba, no se escribe nada. */
            sd_diag_actualizar_causa(causa, estado_sd,
                                     fallos_datalogger, fallos_viaje);
        }
    } else {
        if (s_rojo) {
            s_rojo = false;
            if (s_episodio_guardado && s_actual_valido && !s_actual.recuperado
                && sd_ok) {
                sd_diag_marcar_recuperado("vuelve a escribir");
            }
        } else if (s_actual_valido && !s_actual.recuperado && sd_ok) {
            /* El registro venia de un arranque anterior que se corto estando
             * en rojo; ahora la SD monta y escribe: se marca la recuperacion. */
            sd_diag_marcar_recuperado("SD OK al arrancar");
        }
    }
}

TaskHandle_t sd_diag_task_handle(void)
{
    return s_tarea;
}

bool sd_diag_resumen(char *out, size_t out_len)
{
    if (!out || out_len == 0 || !s_actual_valido) return false;
    char cuando[32], causas[96];
    sd_diag_fecha(s_actual.epoch_fallo, s_actual.uptime_s_fallo, false,
                  cuando, sizeof(cuando));
    sd_diag_causa_txt(&s_actual, causas, sizeof(causas));
    snprintf(out, out_len, "Últ. fallo SD: %s (%s) %s",
             cuando, causas,
             s_actual.recuperado ? "recuperado" : "SIN recuperar");
    return true;
}
