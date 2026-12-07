#include "gas_frigo.h"
#include "gas_frigo_logica.h"

#include <string.h>
#include <time.h>
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "GAS_FRIGO";
static const char *NVS_NS  = "gas_frigo";
static const char *NVS_KEY = "datos";

#define GAS_SAVE_MS     (10 * 60 * 1000)   /* NVS cada 10 min */
#define GAS_GAP_MAX_MS  (120 * 1000)       /* un hueco mayor no se cuenta */

typedef struct {
    gas_dia_t hoy;
    uint8_t   n;
    gas_dia_t dias[GAS_FRIGO_DIAS];        /* completados, del mas nuevo al mas viejo */
} gas_nvs_t;

static gas_nvs_t s;
static uint64_t  s_hoy_ms;                 /* quemador hoy, en ms (precision) */
static gas_detector_t s_det;
static int64_t   s_ultimo_us;
static int64_t   s_ultimo_guardado_us;
static SemaphoreHandle_t s_mtx;
static bool      s_iniciado;
static bool      s_primer = true;
static bool      s_hay_sonda;              /* alguna T_Aletas valida vista */

/* YYYYMMDD de la hora local, o 0 si el reloj no esta en hora. */
static uint32_t fecha_local(time_t t)
{
    if (t < 1700000000LL) return 0;
    struct tm tm_l;
    if (!localtime_r(&t, &tm_l)) return 0;
    return (uint32_t)(tm_l.tm_year + 1900) * 10000u +
           (uint32_t)(tm_l.tm_mon + 1) * 100u + (uint32_t)tm_l.tm_mday;
}

static bool fecha_a_epoch(uint32_t fecha, time_t *out)
{
    if (fecha < 20010101u || !out) return false;
    struct tm tm_l;
    memset(&tm_l, 0, sizeof tm_l);
    tm_l.tm_year = (int)(fecha / 10000u) - 1900;
    tm_l.tm_mon  = (int)((fecha / 100u) % 100u) - 1;
    tm_l.tm_mday = (int)(fecha % 100u);
    tm_l.tm_hour = 12;                     /* mediodia: evita cambios de dia tontos */
    tm_l.tm_isdst = -1;
    time_t t = mktime(&tm_l);
    if (t < 1700000000LL) return false;
    *out = t;
    return true;
}

static void guardar_locked(void)
{
    if (s.hoy.fecha) s.hoy.on_seg = (uint32_t)(s_hoy_ms / 1000u);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t e = nvs_set_blob(h, NVS_KEY, &s, sizeof s);
    if (e == ESP_OK) e = nvs_commit(h);
    if (e != ESP_OK) ESP_LOGW(TAG, "no se ha guardado el gas: %s", esp_err_to_name(e));
    nvs_close(h);
}

/* Pasa el dia en curso al historial y empieza el nuevo. */
static void cerrar_dia_locked(uint32_t fecha_nueva)
{
    if (s.hoy.fecha) {
        s.hoy.on_seg = (uint32_t)(s_hoy_ms / 1000u);
        for (int i = GAS_FRIGO_DIAS - 1; i > 0; i--) s.dias[i] = s.dias[i - 1];
        s.dias[0] = s.hoy;
        if (s.n < GAS_FRIGO_DIAS) s.n++;
    }
    memset(&s.hoy, 0, sizeof s.hoy);
    s.hoy.fecha = fecha_nueva;
    s_hoy_ms = 0;
    /* Tambien tira el tramo ON sin cerrar: al cambiar de dia no hay bajada que
     * lo confirme y no se puede sumar a medias (A8-N1). */
    gas_detector_init(&s_det, 0.0f);
}

static void sumar_exterior_locked(float t_exterior)
{
    if (!(t_exterior >= -60.0f && t_exterior <= 80.0f)) return;
    s.hoy.ext_sum_dec += (int32_t)(t_exterior * 10.0f + (t_exterior >= 0 ? 0.5f : -0.5f));
    if (s.hoy.ext_n < 65535) s.hoy.ext_n++;
}

void gas_frigo_init(void)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY);

    memset(&s, 0, sizeof s);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof s;
        gas_nvs_t tmp;
        if (nvs_get_blob(h, NVS_KEY, &tmp, &len) == ESP_OK && len == sizeof tmp &&
            tmp.n <= GAS_FRIGO_DIAS) {
            memcpy(&s, &tmp, sizeof s);
        }
        nvs_close(h);
    }

    uint32_t hoy = fecha_local(time(NULL));
    if (hoy == 0 && s.hoy.fecha != 0) {
        /* Aun sin hora (arranque antes de que el reloj se ponga en hora): se
         * conserva el dia guardado y su cuenta en vez de cerrarlo como si
         * fuera otro dia. Cuando llegue la hora se decide en update(). */
        s_hoy_ms = (uint64_t)s.hoy.on_seg * 1000u;
    } else if (s.hoy.fecha != hoy) {
        /* Primera vez, o el dia guardado no es hoy: el de ayer pasa al
         * historial y se empieza el de hoy. */
        cerrar_dia_locked(hoy);
    } else {
        s_hoy_ms = (uint64_t)s.hoy.on_seg * 1000u;
    }
    gas_detector_init(&s_det, 0.0f);
    s_ultimo_us = 0;
    s_ultimo_guardado_us = esp_timer_get_time();
    s_primer = true;
    s_iniciado = true;
    if (s_mtx) xSemaphoreGive(s_mtx);
}

void gas_frigo_update(float t_aletas, float t_exterior, bool electrico)
{
    if (!s_iniciado) gas_frigo_init();
    int64_t ahora = esp_timer_get_time();
    int64_t dt_ms = (s_ultimo_us > 0) ? (ahora - s_ultimo_us) / 1000 : 0;
    s_ultimo_us = ahora;
    if (dt_ms < 0 || dt_ms > GAS_GAP_MAX_MS) dt_ms = 0;   /* hueco: no se inventa */

    if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY);
    uint32_t hoy = fecha_local(time(NULL));
    if (hoy != 0 && hoy != s.hoy.fecha) {
        cerrar_dia_locked(hoy);
        guardar_locked();
        s_ultimo_guardado_us = ahora;
        s_primer = true;
    }
    if (s_primer) {
        /* Primer sample tras arrancar o cambiar de dia: se arranca desde la
         * temperatura actual, no desde 0 (que daria ON falso por estar ya
         * caliente). */
        gas_detector_init(&s_det, t_aletas);
        s_primer = false;
    }
    if (t_aletas >= -120.0f && t_aletas <= 125.0f) s_hay_sonda = true;
    /* El detector solo CONFIRMA un tramo cuando lo cierra una bajada real; lo
     * que devuelve aqui es el estado instantaneo. Se suma lo confirmado, no lo
     * que lleva encendido: con la nevera apagada el ambiente tambien sube (y
     * alguna vez baja), y antes eso sumaba gas falso (A8-N1, 07-dic-2026). */
    gas_detector_paso(&s_det, t_aletas, (uint32_t)dt_ms, electrico);
    s_hoy_ms += gas_detector_confirmado_ms(&s_det);
    sumar_exterior_locked(t_exterior);
    if (ahora - s_ultimo_guardado_us >= (int64_t)GAS_SAVE_MS * 1000) {
        guardar_locked();
        s_ultimo_guardado_us = ahora;
    }
    if (s_mtx) xSemaphoreGive(s_mtx);
}

static float gramos_de(uint32_t on_seg)
{
    return (float)on_seg * (GAS_FRIGO_GH / 3600.0f);
}

void gas_frigo_resumen(gas_frigo_resumen_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!s_mtx) gas_frigo_init();
    if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY);
    uint32_t hoy = s.hoy.fecha;
    uint32_t on_hoy = (uint32_t)(s_hoy_ms / 1000u);
    out->hoy_g = gramos_de(on_hoy);
    out->hoy_h = (float)on_hoy / 3600.0f;
    out->hay_hoy = (hoy != 0);
    out->hay_sonda = s_hay_sonda;
    if (s.hoy.ext_n) {
        out->ext_media = (float)s.hoy.ext_sum_dec / (float)s.hoy.ext_n / 10.0f;
        out->hay_ext = true;
    }
    time_t ahora = time(NULL);
    uint32_t ayer = fecha_local(ahora - 86400);
    for (int i = 0; i < s.n; i++) {
        if (ayer && s.dias[i].fecha == ayer) {
            out->ayer_g = gramos_de(s.dias[i].on_seg);
            out->hay_ayer = true;
            break;
        }
    }
    /* Semana: los dias del historial cuya fecha cae en los ultimos 7 dias
     * naturales (hoy incluido). */
    time_t t_hoy = 0;
    if (!fecha_a_epoch(hoy, &t_hoy)) {
        for (int i = 0; i < s.n; i++) out->semana_g += gramos_de(s.dias[i].on_seg);
        out->semana_g += out->hoy_g;
    } else {
        out->semana_g += out->hoy_g;
        for (int i = 0; i < s.n; i++) {
            time_t td;
            if (!fecha_a_epoch(s.dias[i].fecha, &td)) continue;
            double dias = difftime(t_hoy, td) / 86400.0;
            if (dias >= 0.0 && dias < 7.0) out->semana_g += gramos_de(s.dias[i].on_seg);
        }
    }
    /* Hay algo que enseñar si se ha visto la sonda o si ya hay cuenta de
     * quemador (la de hoy o la de algun dia guardado): asi un dia sin sonda
     * no borra de la pantalla el historico que si existe. */
    bool algun_dia = out->hoy_g > 0.0f;
    for (int i = 0; !algun_dia && i < s.n; i++) {
        if (s.dias[i].on_seg) algun_dia = true;
    }
    out->hay_datos = out->hay_hoy && (out->hay_sonda || algun_dia);
    if (s_mtx) xSemaphoreGive(s_mtx);
}

bool gas_frigo_dia(uint32_t fecha, gas_dia_t *out)
{
    if (!out || !fecha) return false;
    if (!s_mtx) gas_frigo_init();
    bool ok = false;
    if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (fecha == s.hoy.fecha) {
        *out = s.hoy;
        out->on_seg = (uint32_t)(s_hoy_ms / 1000u);
        ok = true;
    } else {
        for (int i = 0; i < s.n; i++) {
            if (s.dias[i].fecha == fecha) { *out = s.dias[i]; ok = true; break; }
        }
    }
    if (s_mtx) xSemaphoreGive(s_mtx);
    return ok;
}
