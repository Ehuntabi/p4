/* Produccion solar dia a dia. Ver solar_daily.h para el porque. */
#include "solar_daily.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <errno.h>
#include "esp_log.h"
#include "esp_attr.h"   /* EXT_RAM_BSS_ATTR */
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "camera.h"   /* camera_sd_bus_lock: serializar la SD con el GDMA de la camara */

static const char *TAG = "solar_daily";

#define DIR_SD       "/sdcard/solar"
#define CSV_SD       DIR_SD "/produccion.csv"
#define NVS_NS       "solardaily"
/* Por debajo de esto se considera que el panel NO esta produciendo (ruido de
 * amanecer/anochecer). Sube o baja este numero para afinar "horas de produccion". */
#define UMBRAL_W     5
/* Si entre dos muestras pasa mas de esto, no se integra: hubo un hueco (reinicio,
 * BLE caido) y sumarlo entero falsearia el total. */
#define HUECO_MAX_S  60

/* En PSRAM (09-dic-2026): 8 KB de RAM interna que no hacen falta ahi. */
static EXT_RAM_BSS_ATTR solar_day_t s_dias[SOLAR_DAILY_MAX_DAYS];   /* anillo de dias cerrados */
static int         s_n_dias = 0;                   /* cuantos hay (0..MAX) */
static solar_day_t s_hoy;
/* A9-05 (auditoria del 29-nov-2026): antes esto era UN hueco (s_pend +
 * s_pend_valid): un segundo dia sin SD pisaba al primero y ese dia se perdia
 * para siempre, y solar_daily_flush() no lo volcaba, asi que "Soltar tarjeta"
 * decia "Todo guardado" con el dia aun sin escribir y tras reiniciar
 * desaparecia. Ahora es una cola pequena persistida en NVS: init la relee al
 * arrancar, on_pv/flush la reintentan contra el CSV y cada cambio se
 * reescribe en NVS. */
#define SOLAR_PEND_MAX 16
static solar_day_t s_pend[SOLAR_PEND_MAX];
static int         s_pend_n = 0;
static int64_t     s_last_us = 0;                  /* ultima muestra de panel integrada */
static int64_t     s_last_bat_us = 0;              /* ultima muestra de shunt integrada */
static int64_t     s_last_save_us = 0;
static SemaphoreHandle_t s_mtx = NULL;
static bool        s_sd_ok = false;

#define LOCK()   do { if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY); } while (0)
#define UNLOCK() do { if (s_mtx) xSemaphoreGive(s_mtx); } while (0)

static bool anadir_csv(const solar_day_t *d);   /* definido mas abajo; lo usa reintentar_pend_locked */

static int32_t hoy_id(void)
{
    time_t t = time(NULL);
    if (t < 1704067200) return 0;          /* reloj aun sin hora: dia 0 */
    struct tm tm_l;
    localtime_r(&t, &tm_l);
    tm_l.tm_hour = 0; tm_l.tm_min = 0; tm_l.tm_sec = 0;
    return (int32_t)(mktime(&tm_l) / 86400);
}

static void guardar_hoy_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t err = nvs_set_blob(h, "hoy", &s_hoy, sizeof(s_hoy));
    if (err != ESP_OK) ESP_LOGW(TAG, "solar diario (set) no persistio: %s", esp_err_to_name(err));
    err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGW(TAG, "solar diario (commit) no persistio: %s", esp_err_to_name(err));
    nvs_close(h);
}

/* Blob NVS de la cola de pendientes (A9-05): n entradas validas + el vector. */
typedef struct {
    int32_t     n;
    solar_day_t v[SOLAR_PEND_MAX];
} solar_pend_nvs_t;

static void guardar_pend_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    solar_pend_nvs_t blob;
    blob.n = s_pend_n;
    for (int i = 0; i < s_pend_n; i++) blob.v[i] = s_pend[i];
    esp_err_t err = nvs_set_blob(h, "pend", &blob, sizeof(blob));
    if (err != ESP_OK) ESP_LOGW(TAG, "pendientes solar (set) no persistio: %s", esp_err_to_name(err));
    err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGW(TAG, "pendientes solar (commit) no persistio: %s", esp_err_to_name(err));
    nvs_close(h);
}

/* Reintenta escribir la cola de pendientes al CSV, en orden. Llamar con s_mtx
 * tomado (anadir_csv toma el cerrojo del bus). Devuelve true si quedo vacia. */
static bool reintentar_pend_locked(void)
{
    bool cambio = false;
    while (s_pend_n > 0) {
        if (!anadir_csv(&s_pend[0])) break;   /* la SD sigue sin querer: mas tarde */
        memmove(&s_pend[0], &s_pend[1], sizeof(s_pend[0]) * (size_t)(s_pend_n - 1));
        s_pend_n--;
        cambio = true;
    }
    if (cambio) guardar_pend_nvs();   /* lo que ya salio deja de ser pendiente */
    return s_pend_n == 0;
}

/* Anade el dia cerrado al CSV. Una linea por dia, se abre y cierra en el acto
 * (escritura corta, como el datalogger, para no chocar con la camara en el bus).
 *
 * Cerrojo de bus camara<->SD: escribir con el GDMA de la camara activo atasca el
 * SDMMC con las interrupciones bloqueadas -> INT WDT -> reinicio. Timeout corto
 * porque esto corre en la task de NimBLE con el lock de LVGL cogido; si el bus
 * esta ocupado se devuelve false y el llamante lo deja pendiente para la
 * siguiente muestra (misma politica que el datalogger). */
static bool anadir_csv(const solar_day_t *d)
{
    if (!s_sd_ok) return false;
    if (!camera_sd_bus_lock(200)) return false;
    struct stat st;
    /* Solo ENOENT o fichero vacio implican cabecera (I5, auditoria SD del
     * 20-dic-2026): un EIO no debe meter una cabecera en medio del CSV. */
    errno = 0;
    const bool existe = (stat(CSV_SD, &st) == 0);
    if (!existe && errno != ENOENT) {
        camera_sd_bus_unlock();
        ESP_LOGW(TAG, "stat %s fallo (%s): no escribo ahora", CSV_SD, strerror(errno));
        return false;
    }
    bool cabecera = (!existe || st.st_size == 0);
    FILE *f = fopen(CSV_SD, "a");
    if (!f) {
        camera_sd_bus_unlock();
        ESP_LOGW(TAG, "no se puede escribir %s", CSV_SD);
        return false;
    }
    if (cabecera) fprintf(f, "fecha,kwh,horas,pico_w,kwh_consumo\n");
    time_t t = (time_t)d->day_id * 86400;
    struct tm tm_l;
    localtime_r(&t, &tm_l);
    fprintf(f, "%04d-%02d-%02d,%.3f,%.2f,%ld,%.3f\n",
            tm_l.tm_year + 1900, tm_l.tm_mon + 1, tm_l.tm_mday,
            d->kwh, d->horas, (long)d->pico_w, d->kwh_consumo);
    /* fclose() devuelve error si el ultimo volcado a la SD falla: sin mirarlo,
     * el dia se daba por guardado y no quedaba ni rastro (auditoria 23-sep). */
    bool ok = (fclose(f) == 0);
    camera_sd_bus_unlock();
    if (!ok) ESP_LOGW(TAG, "no he podido cerrar el CSV solar del dia %ld", (long)d->day_id);
    return ok;
}

/* Cierra un dia: lo mete en el anillo de historico y lo anade al CSV (o lo
 * deja pendiente si la SD esta ocupada). Comun a los dos sitios donde un dia
 * puede terminar: el cambio de dia en caliente (solar_daily_on_pv) y el que
 * ya habia cambiado ANTES de arrancar (solar_daily_init, ver el comentario
 * de alli). */
static void cerrar_dia(const solar_day_t *d)
{
    /* ARB-A2-N3 (auditoria del 07-dic-2026): antes salia con "kwh <= 0" y un
     * dia de produccion CERO se tiraba ENTERO, tambien su consumo medido del
     * BMV y su pico: desaparecia del anillo y no llegaba a produccion.csv. La
     * produccion solo entra si el SmartSolar habla por BLE, asi que un dia sin
     * ese enlace (o con la placa apagada parte del dia) se perdia sin rastro.
     * Ahora se guarda el dia si hubo CUALQUIER medida (consumo o pico), y solo
     * se descarta el dia del todo vacio, que no aporta nada al anillo ni a las
     * medias. Sin fecha (day_id <= 0) no entra nunca: un dia inventado
     * descolocaria el historico. */
    if (d->day_id <= 0) return;
    if (d->kwh <= 0.0f && d->kwh_consumo <= 0.0f && d->pico_w <= 0) return;
    if (s_n_dias < SOLAR_DAILY_MAX_DAYS) {
        s_dias[s_n_dias++] = *d;
    } else {
        memmove(&s_dias[0], &s_dias[1], sizeof(s_dias[0]) * (SOLAR_DAILY_MAX_DAYS - 1));
        s_dias[SOLAR_DAILY_MAX_DAYS - 1] = *d;
    }
    if (!anadir_csv(d)) {
        /* A9-05 (auditoria del 29-nov-2026): cola en vez de hueco -- un segundo
         * dia sin SD ya no pisa al primero -- y persistida en NVS para que un
         * reinicio no la pierda (init la relee y la reintenta). */
        if (s_pend_n < SOLAR_PEND_MAX) {
            s_pend[s_pend_n++] = *d;
            ESP_LOGW(TAG, "tarjeta ocupada: el dia queda pendiente de escribir (%d en cola)",
                     s_pend_n);
        } else {
            /* Cola llena = %d dias seguidos sin SD. Se tira el mas antiguo y se
             * dice bien alto: mejor perder el mas viejo que el de hoy. */
            ESP_LOGW(TAG, "cola de pendientes llena: descartado el dia %ld (el mas antiguo)",
                     (long)s_pend[0].day_id);
            memmove(&s_pend[0], &s_pend[1], sizeof(s_pend[0]) * (SOLAR_PEND_MAX - 1));
            s_pend[SOLAR_PEND_MAX - 1] = *d;
        }
        guardar_pend_nvs();
    }
    ESP_LOGI(TAG, "dia cerrado: %.2f kWh producidos en %.1f h (pico %ld W), "
             "%.2f kWh consumidos",
             d->kwh, d->horas, (long)d->pico_w, d->kwh_consumo);
}

static void cargar_csv(void)
{
    FILE *f = fopen(CSV_SD, "r");
    if (!f) return;
    char linea[96];
    if (!fgets(linea, sizeof(linea), f)) { fclose(f); return; }   /* cabecera */
    while (fgets(linea, sizeof(linea), f)) {
        int y, m, d;
        float kwh, horas, consumo = 0.0f;
        long pico;
        /* 6 campos = formato viejo (sin consumo); 7 = con consumo. */
        const int campos = sscanf(linea, "%d-%d-%d,%f,%f,%ld,%f",
                                  &y, &m, &d, &kwh, &horas, &pico, &consumo);
        if (campos < 6) continue;
        struct tm tm_l = {0};
        tm_l.tm_year = y - 1900; tm_l.tm_mon = m - 1; tm_l.tm_mday = d;
        solar_day_t sd = {
            .day_id = (int32_t)(mktime(&tm_l) / 86400),
            .kwh = kwh, .horas = horas, .pico_w = (int32_t)pico,
            .kwh_consumo = consumo,
        };
        if (s_n_dias < SOLAR_DAILY_MAX_DAYS) {
            s_dias[s_n_dias++] = sd;
        } else {   /* anillo: tira el mas antiguo */
            memmove(&s_dias[0], &s_dias[1], sizeof(s_dias[0]) * (SOLAR_DAILY_MAX_DAYS - 1));
            s_dias[SOLAR_DAILY_MAX_DAYS - 1] = sd;
        }
    }
    fclose(f);
    ESP_LOGI(TAG, "historico cargado: %d dias", s_n_dias);
}

void solar_daily_init(void)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();

    memset(&s_hoy, 0, sizeof(s_hoy));
    s_hoy.day_id = hoy_id();

    LOCK();
    /* Crear el directorio y leer el historico tambien con el cerrojo del bus, como
     * el resto de accesos a la tarjeta. Aqui la camara aun no ha arrancado, asi que
     * el cerrojo concede sin esperar; se toma igual por si cambia el orden de init. */
    if (camera_sd_bus_lock(3000)) {
        struct stat st;
        if (stat(DIR_SD, &st) != 0) {
            s_sd_ok = (mkdir(DIR_SD, 0777) == 0);
        } else {
            s_sd_ok = true;
        }
        cargar_csv();
        camera_sd_bus_unlock();
    }
    if (!s_sd_ok) ESP_LOGW(TAG, "sin SD: solo se guarda el dia en curso (NVS)");
    /* Dia en curso desde NVS (sobrevive a un reinicio a media tarde). */
    nvs_handle_t h;
    bool cerrado_pre_init = false;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        /* A9-05: releer la cola de pendientes persistida (dias que no llegaron
         * al CSV). Va ANTES de manejar "hoy": si el cierre del dia guardado
         * (mas abajo) encola un dia nuevo, se anade a la cola ya cargada. Se
         * reintenta contra la SD al final, ya sin el cerrojo del bus. */
        solar_pend_nvs_t pend;
        size_t len = sizeof(pend);
        if (nvs_get_blob(h, "pend", &pend, &len) == ESP_OK && len == sizeof(pend) &&
            pend.n >= 0 && pend.n <= SOLAR_PEND_MAX) {
            s_pend_n = (int)pend.n;
            for (int i = 0; i < s_pend_n; i++) s_pend[i] = pend.v[i];
            ESP_LOGW(TAG, "cola de pendientes recuperada de NVS: %d dias", s_pend_n);
        }
        solar_day_t guardado;
        len = sizeof(guardado);
        if (nvs_get_blob(h, "hoy", &guardado, &len) == ESP_OK && len == sizeof(guardado)) {
            if (guardado.day_id == s_hoy.day_id) {
                s_hoy = guardado;
                ESP_LOGI(TAG, "dia en curso recuperado: %.2f kWh", s_hoy.kwh);
            } else if (guardado.day_id > 0 && guardado.day_id < s_hoy.day_id) {
                /* El dia guardado ya no es hoy: el reinicio paso por medianoche
                 * (o el reloj no estaba sincronizado cuando se guardo por
                 * ultima vez). Antes esto se tiraba sin mas -- el kWh de ese
                 * dia entero desaparecia del historico sin avisar. Cerrarlo
                 * de verdad en vez de descartarlo. Detectado auditando el
                 * 08-sep-2026. */
                ESP_LOGW(TAG, "dia guardado (%ld) distinto de hoy (%ld): cerrando antes de arrancar",
                         (long)guardado.day_id, (long)s_hoy.day_id);
                cerrar_dia(&guardado);
                cerrado_pre_init = true;
            }
        }
        nvs_close(h);
    }
    if (cerrado_pre_init) {
        /* Persistir YA el "hoy" recien reseteado, sobrescribiendo el blob
         * viejo: si no, hasta el primer guardado periodico (5 min, ver
         * solar_daily_on_pv) un segundo reinicio releeria el MISMO dia
         * viejo de NVS y lo volveria a cerrar -> doble contabilizado en
         * el historico/CSV. Se hace fuera del handle READONLY de arriba
         * porque guardar_hoy_nvs() necesita abrir en READWRITE. */
        guardar_hoy_nvs();
    }
    /* A9-05: reintentar contra el CSV los dias pendientes de arranques
     * anteriores. Fuera del cerrojo del bus (ya se solto arriba). */
    if (s_pend_n > 0) reintentar_pend_locked();
    UNLOCK();
}

/* Cambio de dia: cierra el que acaba y arranca el nuevo. Llamar SIEMPRE con
 * s_mtx tomado.
 *
 * Antes esto vivia solo dentro de solar_daily_on_pv(): si el MPPT estaba
 * muerto/apagado (de noche es lo normal) pero el BMV seguia emitiendo,
 * solar_daily_on_battery() acumulaba el consumo de madrugada en s_hoy sin
 * que nadie evaluara hoy_id() -- el consumo entraba en el dia de AYER de
 * forma indefinida, y el blob "hoy" (el que enseñan el JSON/UI) se quedaba
 * congelado en la fecha vieja hasta que el panel volviera a producir.
 * Factorizado para que ambos caminos (pv y bateria) lo evaluen por igual.
 * Detectado por el usuario el 09-sep-2026. */
static void check_day_rollover_locked(void)
{
    const int32_t id = hoy_id();
    if (id == s_hoy.day_id) return;
    cerrar_dia(&s_hoy);
    memset(&s_hoy, 0, sizeof(s_hoy));
    s_hoy.day_id = id;
    s_last_us = 0;
    s_last_bat_us = 0;
    /* A9-06 (auditoria del 29-nov-2026): el "hoy" nuevo se guarda en NVS YA, no
     * en el siguiente guardado periodico (hasta 5 min). Un reinicio en esa
     * ventana releia el dia VIEJO de NVS y lo volvia a cerrar -> segunda fila
     * del mismo dia en produccion.csv con valores distintos. */
    guardar_hoy_nvs();
}

void solar_daily_on_pv(int32_t watts)
{
    if (watts < 0 || !s_mtx) return;
    const int64_t ahora = esp_timer_get_time();

    LOCK();
    /* Mientras "Soltar tarjeta" volca y desmonta no se acumula produccion
     * nueva: se quedaria en s_hoy sin volcar (C5 residual, auditoria 20-dic). */
    if (sd_quiesciendo()) { UNLOCK(); return; }
    /* Dias cerrados que no se pudieron escribir en su momento (bus SD ocupado):
     * el MPPT sigue emitiendo tambien de noche, asi que el reintento entra a los
     * pocos segundos. A9-05: ahora es la cola entera, en orden. */
    if (s_pend_n > 0) reintentar_pend_locked();

    check_day_rollover_locked();

    if (s_last_us > 0) {
        const double dt_s = (double)(ahora - s_last_us) / 1e6;
        if (dt_s > 0.0 && dt_s <= HUECO_MAX_S) {
            s_hoy.kwh += (float)((double)watts * dt_s / 3600.0 / 1000.0);
            if (watts > UMBRAL_W) s_hoy.horas += (float)(dt_s / 3600.0);
        }
    }
    s_last_us = ahora;
    if (watts > s_hoy.pico_w) s_hoy.pico_w = watts;

    /* Persistir el dia en curso cada 5 min (barato: 20 bytes en NVS). */
    if (ahora - s_last_save_us > 300LL * 1000000LL) {
        s_last_save_us = ahora;
        guardar_hoy_nvs();
    }
    UNLOCK();
}

void solar_daily_on_battery(int32_t milli_amps, int32_t centi_volts)
{
    /* Solo descarga: corriente negativa = sale de la bateria. */
    if (milli_amps >= 0 || centi_volts <= 0 || !s_mtx) return;
    const int64_t ahora = esp_timer_get_time();

    LOCK();
    if (sd_quiesciendo()) { UNLOCK(); return; }
    check_day_rollover_locked();
    if (s_last_bat_us > 0) {
        const double dt_s = (double)(ahora - s_last_bat_us) / 1e6;
        if (dt_s > 0.0 && dt_s <= HUECO_MAX_S) {
            const double w = ((double)(-milli_amps) / 1000.0) * ((double)centi_volts / 100.0);
            s_hoy.kwh_consumo += (float)(w * dt_s / 3600.0 / 1000.0);
        }
    }
    s_last_bat_us = ahora;
    UNLOCK();
}

void solar_daily_get_today(solar_day_t *out)
{
    if (!out) return;
    LOCK();
    *out = s_hoy;
    UNLOCK();
}

int solar_daily_get_days(solar_day_t *out, int max)
{
    if (!out || max <= 0) return 0;
    LOCK();
    const int n = (s_n_dias < max) ? s_n_dias : max;
    memcpy(out, &s_dias[s_n_dias - n], sizeof(solar_day_t) * (size_t)n);
    UNLOCK();
    return n;
}

float solar_daily_avg(int dias)
{
    if (dias <= 0) return 0.0f;
    LOCK();
    const int n = (s_n_dias < dias) ? s_n_dias : dias;
    float suma = 0.0f;
    for (int i = s_n_dias - n; i < s_n_dias; i++) suma += s_dias[i].kwh;
    const float media = (n > 0) ? suma / (float)n : 0.0f;
    UNLOCK();
    return media;
}

float solar_daily_avg_consumo(int dias)
{
    if (dias <= 0) return 0.0f;
    LOCK();
    const int n = (s_n_dias < dias) ? s_n_dias : dias;
    float suma = 0.0f;
    for (int i = s_n_dias - n; i < s_n_dias; i++) suma += s_dias[i].kwh_consumo;
    const float media = (n > 0) ? suma / (float)n : 0.0f;
    UNLOCK();
    return media;
}

bool solar_daily_flush(void)
{
    if (!s_mtx) return false;
    LOCK();
    guardar_hoy_nvs();
    /* A9-05 (auditoria del 29-nov-2026): antes este flush solo guardaba NVS,
     * asi que "Soltar tarjeta" (trip_manager.c) decia "Todo guardado" con dias
     * cerrados aun sin escribir en el CSV. Ahora tambien se intenta vaciar la
     * cola de pendientes contra la SD y se devuelve si quedo vacia
     * (auditoria SD del 20-dic-2026, C5). */
    bool ok = true;
    if (s_pend_n > 0) ok = reintentar_pend_locked();
    UNLOCK();
    return ok;
}
