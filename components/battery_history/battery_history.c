#include "battery_history.h"
#include "camera.h"   /* camera_sd_bus_lock/unlock: evitar contencion SD<->camara */
#include "sd_safe.h"  /* stat/fopen/mkdir sueltos con el cerrojo incluido */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"  /* EXT_RAM_BSS_ATTR: snapshot solo-CPU en PSRAM */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <time.h>
#include <sys/stat.h>
#include <stdio.h>
#include <errno.h>

static bool bh_flush_to_sd_impl(void);
static bool bh_flush_to_sd_dated(time_t file_date);
static void bh_reset_for_new_day(time_t yest);
static const char *TAG = "bathist";
#define BH_LOG_DIR "/sdcard/bateria"
/* 10 min y no 1 (24-ago-2026). Este era el que mas escribia de todo el aparato:
 * muestrea cada 10 s, asi que en cada vuelco SIEMPRE tenia algo pendiente y
 * abria el fichero 1.440 veces al dia, el 77% del total. Los demas escritores
 * salen sin escribir cuando no hay nada nuevo, este no.
 *
 * No es cuestion de desgaste -- el volumen es ridiculo -- sino de exposicion:
 * cada apertura es una ventana en la que un corte de corriente pilla la FAT a
 * medias. A 10 min hay diez veces menos ventanas, y ademas queda con el mismo
 * criterio que el ne185_vlog, que ya volcaba cada 10.
 *
 * El TOPE esta en el snapshot: BH_FLUSH_SNAPSHOT_MAX (128) puntos por fuente y
 * vuelco, que a 10 s de muestreo son 21 minutos. A 10 min se usan 60, la mitad,
 * y eso deja sitio para UN vuelco saltado -- que pasa de verdad: si la camara
 * tiene el bus, aqui se espera 200 ms y si no se consigue se deja para la
 * proxima. A 15 min (90 puntos) un solo salto ya desbordaria el tope: no se
 * pierde nada, pero el historico se queda atras y tarda varios ciclos en
 * ponerse al dia. Por eso se para en 10 y no se sigue subiendo: el grueso ya
 * esta cogido (de 1 a 5 min se quitaron 1.150 aperturas al dia; de 5 a 10, 144
 * mas) y lo que queda no compensa gastar RAM INTERNA -- la escasa, no la
 * PSRAM -- en doblar ese buffer, que hoy son 14 KB.
 *
 * Lo que se paga: un corte brusco se lleva hasta 10 min de historico en vez de
 * 1. El grafico de 24 h vive en RAM y se pierde igual de todos modos. */
#define BH_FLUSH_INTERVAL_MS 600000

typedef struct {
    bh_point_t points[BH_POINTS];
    size_t     write_idx;
    bool       wrapped;
    /* Acumulador del intervalo activo (entre dos sample_timer ticks) */
    int64_t    acc_sum_ma;
    uint32_t   acc_count;
    int32_t    acc_max_ma;
    int32_t    acc_min_ma;
    int32_t    last_milli;
    /* Acumulador de tension (centivoltios). Cuenta aparte porque no todas las
     * muestras de corriente traen tension (centi_volts > 0). */
    int64_t    acc_sum_cv;
    uint32_t   acc_count_cv;
    int32_t    last_centi_volts;
    /* Acumulador de potencia del panel (W). Igual que la tension: cuenta aparte
     * porque solo la aporta el cargador solar. */
    int64_t    acc_sum_pv;
    uint32_t   acc_count_pv;
    int32_t    last_pv_watts;
    bool       has_latest;
} bh_buffer_t;

/* Alojado en PSRAM en init(). Son ~945 KB (8640 puntos x 28 bytes x 4 fuentes),
 * ni de lejos caben en la RAM interna.
 * OJO: aqui ponia 552 KB, que era el tamano de cuando el punto tenia 16 bytes;
 * al anadirle centi_volts y pv_watts crecio y el comentario se quedo con la
 * cifra vieja (visto el 24-ago-2026). */
static bh_buffer_t *s_bufs = NULL;
/* Mutex para proteger s_bufs entre el sample_timer (esp_timer task) y los
 * accesos desde LVGL task (update_latest, get_series, flush). */
static SemaphoreHandle_t s_bufs_mutex = NULL;
#define BH_LOCK()   do { if (s_bufs_mutex) xSemaphoreTake(s_bufs_mutex, portMAX_DELAY); } while (0)
#define BH_UNLOCK() do { if (s_bufs_mutex) xSemaphoreGive(s_bufs_mutex); } while (0)
static esp_timer_handle_t s_sample_timer = NULL;
static esp_timer_handle_t s_bh_flush_timer = NULL;
static bool s_bh_dir_ok = false;
/* Serializa flushes concurrentes (el timer periodico vs el boton Reiniciar de
 * settings_panel)
 * para que solo uno use el snapshot estatico s_flush_snapshot[] a la vez
 * (mismo patron que s_flush_mutex de datalogger.c). */
static SemaphoreHandle_t s_flush_mutex = NULL;

/* Filtro anti-duplicados: solo se escriben puntos con ts > este umbral.
 * En fichero scope (no static dentro de la funcion) para que sea reutilizable
 * y reseteable cuando time() pasa a estar sincronizado. */
static int32_t s_last_flushed_ts[BH_SRC_COUNT] = {0};

/* Dia local actual (anio*366+yday) para detectar el cambio de dia natural y
 * cerrar el dia en SD + reiniciar el ring. -1 = aun sin hora sincronizada. */
static int s_last_local_day = -1;

/* Tarea dedicada para toda la I/O de SD de este componente (flush periodico Y
 * cierre de dia natural): fopen/fprintf/fclose no tienen timeout propio, y la
 * tarea de esp_timer es compartida por todo el firmware. Detectado auditando
 * el 07-sep-2026 -- ver el comentario de bh_flush_task mas abajo. */
static TaskHandle_t s_bh_flush_task_handle = NULL;
static time_t       s_pending_rollover_yest = 0;   /* 0 = nada pendiente, protegido con BH_LOCK */
static battery_history_heartbeat_cb_t s_hb_cb = NULL;   /* ver battery_history_set_heartbeat_cb */

void battery_history_set_heartbeat_cb(battery_history_heartbeat_cb_t cb) { s_hb_cb = cb; }

/* Snapshot por flush para evitar mantener BH_LOCK durante la I/O a SD.
 *
 * 128 puntos por fuente son 21 min a 10 s de muestreo. Con el vuelco cada 10 min
 * lo normal son 60, o sea la mitad: queda sitio para UN vuelco saltado (pasa
 * cuando la camara tiene cogido el bus de la SD). Si se sube mas el intervalo,
 * este es el numero que hay que mirar ANTES: desbordarlo no pierde datos, pero
 * el historico se queda atras y tarda varios ciclos en ponerse al dia. */
#define BH_FLUSH_SNAPSHOT_MAX  128
typedef struct {
    bh_point_t pts[BH_FLUSH_SNAPSHOT_MAX];
    size_t     n;
} bh_flush_slot_t;
/* Solo lo toca la tarea de volcado de la bateria (bh_flush_task): no es DMA ni
 * se usa en interrupciones. En PSRAM (14-dic-2026) libera 14,3 KB de RAM
 * interna; el driver SD ya copia a su temporal interno DMA. */
static EXT_RAM_BSS_ATTR bh_flush_slot_t s_flush_snapshot[BH_SRC_COUNT];

static const char *s_source_names[BH_SRC_COUNT] = {
    "BatteryMonitor",
    "SolarCharger",
    "OrionTR",
    "ACCharger",
};

const char *battery_history_source_name(bh_source_t src)
{
    if (src >= BH_SRC_COUNT) return "?";
    return s_source_names[src];
}

static int32_t now_seconds(void)
{
    time_t t = time(NULL);
    /* Si time() todavia no esta sincronizado (epoch < 2024-01-01) usar uptime */
    if (t < 1704067200) {
        return (int32_t)(esp_timer_get_time() / 1000000);
    }
    return (int32_t)t;
}

static void buffer_push(bh_buffer_t *b, int32_t ts, int32_t avg, int32_t mx,
                        int32_t mn, int32_t cv, int32_t pv, bool valid)
{
    b->points[b->write_idx].ts = ts;
    b->points[b->write_idx].milli_amps = avg;
    b->points[b->write_idx].milli_amps_max = mx;
    b->points[b->write_idx].milli_amps_min = mn;
    b->points[b->write_idx].centi_volts = cv;
    b->points[b->write_idx].pv_watts = pv;
    b->points[b->write_idx].valid = valid;
    b->write_idx = (b->write_idx + 1) % BH_POINTS;
    if (b->write_idx == 0) b->wrapped = true;
}

void battery_history_update_pv(int32_t watts)
{
    if (!s_bufs || watts < 0) return;
    BH_LOCK();
    bh_buffer_t *b = &s_bufs[BH_SRC_SOLAR_CHARGER];
    b->acc_sum_pv += watts;
    b->acc_count_pv++;
    b->last_pv_watts = watts;
    BH_UNLOCK();
}

void battery_history_update_latest(bh_source_t src, int32_t milli_amps,
                                   int32_t centi_volts)
{
    if (src >= BH_SRC_COUNT || !s_bufs) return;
    BH_LOCK();
    bh_buffer_t *b = &s_bufs[src];
    if (b->acc_count == 0) {
        b->acc_max_ma = milli_amps;
        b->acc_min_ma = milli_amps;
    } else {
        if (milli_amps > b->acc_max_ma) b->acc_max_ma = milli_amps;
        if (milli_amps < b->acc_min_ma) b->acc_min_ma = milli_amps;
    }
    b->acc_sum_ma += milli_amps;
    b->acc_count++;
    b->last_milli = milli_amps;
    if (centi_volts > 0) {
        b->acc_sum_cv += centi_volts;
        b->acc_count_cv++;
        b->last_centi_volts = centi_volts;
    }
    b->has_latest = true;
    BH_UNLOCK();
}

/* Dia local (ano*366 + yday) de un timestamp; -1 si no es una fecha util. */
static int bh_dia_local(int32_t ts)
{
    time_t t = (time_t)ts;
    struct tm lt;
    if (ts <= 0 || !localtime_r(&t, &lt)) return -1;
    return (lt.tm_year + 1900) * 366 + lt.tm_yday;
}

/* Reinicia el ring del dia nuevo conservando las muestras que YA son del dia
 * nuevo (auditoria SD del 20-dic-2026, I4). Antes se vaciaba todo: si el
 * volcado fechado de ayer se retrasaba (tarjeta ocupada), las muestras del dia
 * nuevo se escribian en el CSV de ayer y ademas se tiraban del anillo. */
static void bh_reset_for_new_day(time_t yest)
{
    if (!s_bufs) return;
    const int yday = bh_dia_local((int32_t)yest);
    int conservadas = 0;
    BH_LOCK();
    for (int i = 0; i < BH_SRC_COUNT; ++i) {
        bh_buffer_t *b = &s_bufs[i];
        size_t total = b->wrapped ? BH_POINTS : b->write_idx;
        int k = 0;
        for (size_t n = 0; n < total; ++n) {
            size_t idx = b->wrapped ? (b->write_idx + n) % BH_POINTS : n;
            if (b->points[idx].valid &&
                bh_dia_local(b->points[idx].ts) > yday) k++;
        }
        bh_point_t *keep = NULL;
        if (k > 0) {
            keep = heap_caps_malloc((size_t)k * sizeof(*keep), MALLOC_CAP_SPIRAM);
            if (!keep) keep = malloc((size_t)k * sizeof(*keep));
        }
        int out = 0;
        if (keep) {
            for (size_t n = 0; n < total; ++n) {
                size_t idx = b->wrapped ? (b->write_idx + n) % BH_POINTS : n;
                if (b->points[idx].valid &&
                    bh_dia_local(b->points[idx].ts) > yday) {
                    keep[out++] = b->points[idx];
                }
            }
        } else if (k > 0) {
            ESP_LOGW(TAG, "%s: sin memoria para conservar %d puntos del dia nuevo",
                     battery_history_source_name((bh_source_t)i), k);
        }
        b->write_idx = 0;
        b->wrapped = false;
        b->acc_sum_ma = 0; b->acc_count = 0;
        b->acc_max_ma = 0; b->acc_min_ma = 0;
        b->acc_sum_cv = 0; b->acc_count_cv = 0;
        b->acc_sum_pv = 0; b->acc_count_pv = 0;
        if (keep && out > 0) {
            memcpy(b->points, keep, (size_t)out * sizeof(*keep));
            b->write_idx = (size_t)out % BH_POINTS;
            b->wrapped = ((size_t)out >= BH_POINTS);
            conservadas += out;
        }
        free(keep);
        /* Se conservan last_milli/last_centi_volts/has_latest para que la
         * grafica del nuevo dia arranque con continuidad desde el ultimo valor. */
    }
    BH_UNLOCK();
    ESP_LOGI(TAG, "Nuevo dia natural: buffer RAM reiniciado (%d puntos del dia nuevo conservados)",
             conservadas);
}

static void sample_timer_cb(void *arg)
{
    if (!s_bufs) return;
    /* No meter puntos nuevos entre el volcado final y el desmontaje de "Soltar
     * tarjeta" (C5 residual): se quedarian en RAM y se perderian. Los
     * acumuladores se conservan y el siguiente muestreo (si se reanuda) los
     * recoge. */
    if (sd_quiesciendo()) return;
    /* Cierre de dia natural: al cambiar la fecha local, volcar lo que quede
     * del dia anterior a SU fichero (fechado a 23:59:59 de ayer) y reiniciar
     * el ring para que la vista HOY sea el dia natural, no las ultimas 24h.
     * Solo con hora sincronizada (sin RTC/NTP no hay concepto de medianoche). */
    time_t now_w = time(NULL);
    if (now_w >= 1704067200) {
        struct tm lt;
        localtime_r(&now_w, &lt);
        int day_id = (lt.tm_year + 1900) * 366 + lt.tm_yday;
        if (s_last_local_day >= 0 && day_id != s_last_local_day) {
            time_t yest = now_w - lt.tm_hour * 3600 - lt.tm_min * 60 - lt.tm_sec - 1;
            /* El volcado de verdad (y el reinicio del ring si tuvo exito) lo
             * hace bh_flush_task: aqui solo se marca el aviso y se notifica,
             * no se toca la SD desde esta tarea compartida. */
            BH_LOCK();
            s_pending_rollover_yest = yest;
            BH_UNLOCK();
            if (s_bh_flush_task_handle) xTaskNotifyGive(s_bh_flush_task_handle);
        }
        s_last_local_day = day_id;
    }
    int32_t ts = now_seconds();
    BH_LOCK();
    /* Se comprueba tambien dentro del mutex: el volcado toma el snapshot con
     * este mismo mutex y el quiesce puede cambiar entre la comprobacion de
     * arriba y esta. Si ya se esta soltando, no se encola nada nuevo. */
    if (sd_quiesciendo()) { BH_UNLOCK(); return; }
    for (int i = 0; i < BH_SRC_COUNT; ++i) {
        bh_buffer_t *b = &s_bufs[i];
        /* Tension media del intervalo: avg si hubo muestras, si no repite la
         * ultima conocida (0 = nunca hubo dato de tension para esta fuente). */
        int32_t cv = (b->acc_count_cv > 0)
            ? (int32_t)(b->acc_sum_cv / (int64_t)b->acc_count_cv)
            : b->last_centi_volts;
        /* Potencia media del panel en el intervalo. -1 = esta fuente no la
         * aporta (todas menos el cargador solar). */
        int32_t pv = (b->acc_count_pv > 0)
            ? (int32_t)(b->acc_sum_pv / (int64_t)b->acc_count_pv)
            : ((i == BH_SRC_SOLAR_CHARGER && b->has_latest) ? b->last_pv_watts : -1);
        if (b->acc_count > 0) {
            int32_t avg = (int32_t)(b->acc_sum_ma / (int64_t)b->acc_count);
            buffer_push(b, ts, avg, b->acc_max_ma, b->acc_min_ma, cv, pv, true);
        } else if (b->has_latest) {
            /* Sin nuevas muestras este intervalo: repite el último valor */
            buffer_push(b, ts, b->last_milli, b->last_milli, b->last_milli, cv, pv, true);
        } else {
            buffer_push(b, ts, 0, 0, 0, 0, -1, false);
        }
        /* Reset acumulador del siguiente intervalo */
        b->acc_sum_ma = 0;
        b->acc_count = 0;
        b->acc_max_ma = 0;
        b->acc_min_ma = 0;
        b->acc_sum_cv = 0;
        b->acc_count_cv = 0;
        b->acc_sum_pv = 0;
        b->acc_count_pv = 0;
    }
    BH_UNLOCK();
}

/* Persistencia NVS deshabilitada: el buffer es ~945 KB total y NVS no puede
 * con eso cada 10 min. Los datos sobreviven en SD vía bh_flush_to_sd_impl. */


static void bh_get_day_filename(time_t t, char *buf, size_t len)
{
    struct tm tm_local;
    localtime_r(&t, &tm_local);
    if (tm_local.tm_year > 100) {
        snprintf(buf, len, BH_LOG_DIR "/%04d-%02d-%02d.csv",
                 (int)(tm_local.tm_year + 1900) & 0xFFFF,
                 (int)(tm_local.tm_mon + 1) & 0xFF,
                 (int)tm_local.tm_mday & 0xFF);
    } else {
        snprintf(buf, len, BH_LOG_DIR "/boot.csv");
    }
}

/* Devuelve si el vuelco fue COMPLETO (auditoria 13-nov): quien lo llama de cara
 * al usuario (soltar la tarjeta) no puede decir "Todo guardado" sin saberlo. */
bool battery_history_flush(void)
{
    /* A9-04 (auditoria del 29-nov-2026): si hay un cierre de dia pendiente,
     * "Soltar tarjeta"/apagar tienen que volcar el resto de ayer a SU fichero
     * (fechado), no mezclarlo en el CSV de hoy con el flush normal. Si el
     * volcado fechado no entra, se devuelve false: quien desmonta la tarjeta
     * no puede creer que esta todo. */
    BH_LOCK();
    time_t yest = s_pending_rollover_yest;
    BH_UNLOCK();
    if (yest != 0) {
        if (!bh_flush_to_sd_dated(yest)) return false;
        bh_reset_for_new_day(yest);
        BH_LOCK();
        s_pending_rollover_yest = 0;
        BH_UNLOCK();
    }
    return bh_flush_to_sd_impl();
}

static bool bh_flush_to_sd_impl(void)
{
    return bh_flush_to_sd_dated(0);
}

/* file_date: fecha (time_t) para elegir el fichero diario destino; 0 = ahora.
 * Se usa el valor != 0 al cerrar el dia anterior justo tras medianoche, para
 * que los ultimos puntos de ayer caigan en el fichero de ayer y no en el nuevo. */
static bool bh_flush_to_sd_dated(time_t file_date)
{
    if (!s_bufs) return false;
    /* Al volcar el dia anterior no se cuelan las muestras del dia nuevo, que
     * pueden haber entrado mientras el rollover estaba pendiente (I4). */
    const int file_day = file_date ? bh_dia_local((int32_t)file_date) : 0;
    /* Serializa flushes concurrentes: si otro flush ya esta en curso, salir sin
     * tocar el snapshot estatico (patron take(...,0)->return de datalogger). */
    if (s_flush_mutex && xSemaphoreTake(s_flush_mutex, 0) != pdTRUE) {
        return false;
    }
    /* Comprobar si /sdcard existe (datalogger lo monta). Timeout corto para
     * no retener el mutex ni el propio bloqueo mas de la cuenta -- ya no
     * corre en la tarea esp_timer compartida (ver bh_flush_task), tiene su
     * propia tarea dedicada, pero el resto de la SD (camara, otros
     * escritores) sigue compartiendo el mismo bus. */
    struct stat st;
    if (!sd_stat("/sdcard", &st, 200)) {
        if (s_flush_mutex) xSemaphoreGive(s_flush_mutex);
        return false;
    }

    /* Crear directorio bateria si hace falta */
    if (!s_bh_dir_ok) {
        if (sd_stat(BH_LOG_DIR, &st, 200)) {
            ESP_LOGI(TAG, "Directorio %s ya existe", BH_LOG_DIR);
            s_bh_dir_ok = true;
        } else {
            int r = sd_mkdir(BH_LOG_DIR, 0775, 200);
            if (r == 0) {
                ESP_LOGI(TAG, "Creado directorio %s", BH_LOG_DIR);
                s_bh_dir_ok = true;
            } else {
                ESP_LOGW(TAG, "mkdir %s falló (errno=%d)", BH_LOG_DIR, errno);
                if (s_flush_mutex) xSemaphoreGive(s_flush_mutex);
                return false;
            }
        }
    }

    char path[64];
    bh_get_day_filename(file_date ? file_date : time(NULL), path, sizeof path);

    /* === FASE 1: Snapshot bajo lock, sin I/O. ===
     * Mantener BH_LOCK durante fprintf a SD bloquea sample_timer_cb y
     * battery_history_update_latest (llamado desde BLE rx) por cientos de
     * ms. Copiamos los puntos nuevos a un buffer transitorio y soltamos
     * el lock antes de tocar la SD. */
    int32_t max_ts_seen[BH_SRC_COUNT] = {0};
    bool   snapshot_capped[BH_SRC_COUNT] = {false};
    /* Reloj-atras (web settimeofday): si la hora actual es anterior al umbral
     * anti-duplicados, este quedaria en el futuro y filtraria todo punto nuevo
     * como "ya escrito". Al detectarlo, resetear el umbral para esa fuente. */
    int32_t now_ts = now_seconds();
    for (int s = 0; s < BH_SRC_COUNT; ++s) {
        if (now_ts < s_last_flushed_ts[s]) s_last_flushed_ts[s] = 0;
    }
    BH_LOCK();
    for (int s = 0; s < BH_SRC_COUNT; ++s) {
        s_flush_snapshot[s].n = 0;
        bh_buffer_t *b = &s_bufs[s];
        size_t total = b->wrapped ? BH_POINTS : b->write_idx;
        size_t i;
        for (i = 0; i < total &&
                    s_flush_snapshot[s].n < BH_FLUSH_SNAPSHOT_MAX; ++i) {
            size_t idx = b->wrapped ? (b->write_idx + i) % BH_POINTS : i;
            if (!b->points[idx].valid) continue;
            if (b->points[idx].ts <= s_last_flushed_ts[s]) continue;
            if (file_date != 0 &&
                bh_dia_local(b->points[idx].ts) > file_day) continue;
            s_flush_snapshot[s].pts[s_flush_snapshot[s].n++] = b->points[idx];
            if (b->points[idx].ts > max_ts_seen[s]) {
                max_ts_seen[s] = b->points[idx].ts;
            }
        }
        /* Si llenamos el snapshot Y aun quedaba al menos 1 punto pendiente
         * en el buffer (con ts > umbral), avisamos para diagnostico. La
         * proxima iteracion del flush timer recoge el backlog. */
        if (s_flush_snapshot[s].n >= BH_FLUSH_SNAPSHOT_MAX) {
            for (; i < total; ++i) {
                size_t idx = b->wrapped ? (b->write_idx + i) % BH_POINTS : i;
                if (b->points[idx].valid &&
                    b->points[idx].ts > s_last_flushed_ts[s] &&
                    (file_date == 0 ||
                     bh_dia_local(b->points[idx].ts) <= file_day)) {
                    snapshot_capped[s] = true;
                    break;
                }
            }
        }
    }
    BH_UNLOCK();
    for (int s = 0; s < BH_SRC_COUNT; ++s) {
        if (snapshot_capped[s]) {
            ESP_LOGW(TAG, "%s: backlog > %d puntos; reintentaremos en proximo flush",
                     battery_history_source_name((bh_source_t)s),
                     BH_FLUSH_SNAPSHOT_MAX);
        }
    }

    int total_pending = 0;
    for (int s = 0; s < BH_SRC_COUNT; ++s) total_pending += s_flush_snapshot[s].n;
    if (total_pending == 0) {
        /* Nada pendiente = ya estaba todo persistido: exito para el rollover. */
        if (s_flush_mutex) xSemaphoreGive(s_flush_mutex);
        return true;
    }

    /* === FASE 2: Escritura sin lock. === */
    /* Cerrojo de bus camara<->SD (evita INT WDT por contencion SDMMC). Timeout
     * corto para no acaparar el bus: ya no corre en la tarea esp_timer
     * compartida (tiene su propia tarea, ver bh_flush_task), pero la camara
     * y el resto de escritores de SD siguen esperando el mismo cerrojo. Si no
     * se consigue, omitir: el umbral anti-duplicados NO avanza -> se reintenta luego.
     * El stat() de need_header TAMBIEN toca la SD: va DESPUES del cerrojo. */
    if (!camera_sd_bus_lock(200)) {
        if (s_flush_mutex) xSemaphoreGive(s_flush_mutex);
        return false;
    }
    /* Solo ENOENT (o un fichero de 0 bytes) significa "hay que poner cabecera":
     * un EIO de la tarjeta no puede metersela en medio a un CSV existente
     * (auditoria SD del 20-dic-2026, I5). */
    errno = 0;
    const bool existe = (stat(path, &st) == 0);
    if (!existe && errno != ENOENT) {
        ESP_LOGW(TAG, "stat %s fallo (%s): no vuelco ahora", path, strerror(errno));
        camera_sd_bus_unlock();
        if (s_flush_mutex) xSemaphoreGive(s_flush_mutex);
        return false;
    }
    bool need_header = (!existe || st.st_size == 0);
    FILE *f = fopen(path, "a");
    if (!f) {
        ESP_LOGW(TAG, "fopen %s failed (errno=%d: %s)", path, errno, strerror(errno));
        camera_sd_bus_unlock();
        if (s_flush_mutex) xSemaphoreGive(s_flush_mutex);
        return false;
    }
    bool io_error = false;
    if (need_header) {
        if (fprintf(f, "timestamp,source,milli_amps,milli_amps_max,milli_amps_min,centi_volts,pv_watts\n") < 0) {
            io_error = true;
        }
    }
    int total_written = 0;
    for (int s = 0; s < BH_SRC_COUNT && !io_error; ++s) {
        for (size_t i = 0; i < s_flush_snapshot[s].n && !io_error; ++i) {
            const bh_point_t *p = &s_flush_snapshot[s].pts[i];
            time_t pt = p->ts;
            struct tm tmp;
            localtime_r(&pt, &tmp);
            char ts_str[32];
            if (tmp.tm_year > 100) {
                snprintf(ts_str, sizeof ts_str, "%04d-%02d-%02d %02d:%02d:%02d",
                         (int)(tmp.tm_year + 1900) & 0xFFFF,
                         (int)(tmp.tm_mon + 1) & 0xFF,
                         (int)tmp.tm_mday & 0xFF,
                         (int)tmp.tm_hour & 0xFF,
                         (int)tmp.tm_min & 0xFF,
                         (int)tmp.tm_sec & 0xFF);
            } else {
                snprintf(ts_str, sizeof ts_str, "BOOT+%ld", (long)pt);
            }
            int r = fprintf(f, "%s,%s,%ld,%ld,%ld,%ld,%ld\n",
                            ts_str,
                            battery_history_source_name((bh_source_t)s),
                            (long)p->milli_amps,
                            (long)p->milli_amps_max,
                            (long)p->milli_amps_min,
                            (long)p->centi_volts,
                            (long)p->pv_watts);
            if (r < 0 || ferror(f)) { io_error = true; break; }
            total_written++;
        }
    }
    /* fclose() se mira aparte: con el buffer de stdio de 16 KB
     * (CONFIG_FATFS_VFS_FSTAT_BLKSIZE) parte de la escritura se hace al cerrar. */
    if (fclose(f) != 0) {
        io_error = true;
    }
    camera_sd_bus_unlock();

    if (io_error) {
        ESP_LOGW(TAG, "I/O error escribiendo %s; reintentaremos en proximo flush", path);
        if (s_flush_mutex) xSemaphoreGive(s_flush_mutex);
        return false;
    }
    /* Solo si la escritura fue limpia avanzamos el umbral anti-duplicados,
     * para que un fallo de SD se reintegre en el proximo ciclo. */
    for (int s = 0; s < BH_SRC_COUNT; ++s) {
        if (max_ts_seen[s] > s_last_flushed_ts[s]) {
            s_last_flushed_ts[s] = max_ts_seen[s];
        }
    }
    if (total_written > 0) {
        ESP_LOGI(TAG, "Volcadas %d entradas a %s", total_written, path);
    }
    if (s_flush_mutex) xSemaphoreGive(s_flush_mutex);
    /* NO es un vuelco completo si quedo backlog fuera del snapshot (arbitraje
     * 13-nov): antes devolvia true igual y quien desmonta la tarjeta creia que
     * estaba todo, y en el cierre de dia bh_reset_for_new_day() vaciaba el
     * anillo tirando ese backlog. */
    bool capped = false;
    for (int s = 0; s < BH_SRC_COUNT; ++s) if (snapshot_capped[s]) capped = true;
    return !capped;
}

/* Misma razon que datalogger.c: fopen/fprintf/fclose no tienen timeout
 * propio, y la tarea de esp_timer es compartida por todo el firmware. El
 * timer solo notifica; la tarea dedicada es la unica que toca la SD de
 * verdad. battery_history_flush() (llamada directa) sigue siendo sincrona.
 * Detectado auditando el 07-sep-2026. */
static void bh_flush_task(void *arg)
{
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (s_hb_cb) s_hb_cb();   /* latido watchdog: ver battery_history_set_heartbeat_cb */

        BH_LOCK();
        time_t yest = s_pending_rollover_yest;
        BH_UNLOCK();
        if (yest != 0) {
            /* A9-04 (auditoria del 29-nov-2026): la notificacion se consumia
             * ANTES de intentar el volcado fechado y este tenia UN intento: si
             * fallaba (o se topaba con el snapshot: backlog >128), el resto de
             * ayer caia al flush normal de abajo, que escribe en el CSV de HOY,
             * y la notificacion no se reintentaba. Ahora se consume SOLO tras
             * un volcado fechado COMPLETO: si falla, queda puesta y el proximo
             * tick lo reintenta (s_last_flushed_ts ya avanzo por los puntos que
             * si salieron, asi que cada intento coge el bloque siguiente).
             * Mientras quede rollover pendiente se salta el flush normal para
             * no mezclar los dias en el fichero de hoy. */
            if (bh_flush_to_sd_dated(yest)) {
                bh_reset_for_new_day(yest);
                BH_LOCK();
                s_pending_rollover_yest = 0;
                BH_UNLOCK();
            } else {
                continue;   /* reintento en el proximo tick, con la notificacion puesta */
            }
        }

        bh_flush_to_sd_impl();
    }
}

static void bh_flush_timer_cb(void *arg)
{
    if (s_bh_flush_task_handle) xTaskNotifyGive(s_bh_flush_task_handle);
}

TaskHandle_t battery_history_flush_task_handle(void)
{
    return s_bh_flush_task_handle;
}

esp_err_t battery_history_init(void)
{
    /* Crear mutex antes de alocar buffer */
    if (!s_bufs_mutex) {
        s_bufs_mutex = xSemaphoreCreateMutex();
        if (!s_bufs_mutex) {
            ESP_LOGE(TAG, "No se pudo crear mutex");
            return ESP_ERR_NO_MEM;
        }
    }
    /* Mutex que serializa flushes concurrentes (patron datalogger) */
    if (!s_flush_mutex) {
        s_flush_mutex = xSemaphoreCreateMutex();
        if (!s_flush_mutex) {
            ESP_LOGE(TAG, "No se pudo crear flush mutex");
            return ESP_ERR_NO_MEM;
        }
    }
    /* Alocar buffer en PSRAM (~945 KB) */
    if (!s_bufs) {
        s_bufs = heap_caps_calloc(BH_SRC_COUNT, sizeof(bh_buffer_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_bufs) {
            ESP_LOGE(TAG, "No se pudo alocar %u bytes en PSRAM",
                     (unsigned)(BH_SRC_COUNT * sizeof(bh_buffer_t)));
            return ESP_ERR_NO_MEM;
        }
    }
    memset(s_bufs, 0, BH_SRC_COUNT * sizeof(bh_buffer_t));

    const esp_timer_create_args_t sample_args = {
        .callback = sample_timer_cb,
        .name = "bh_sample",
    };
    ESP_ERROR_CHECK(esp_timer_create(&sample_args, &s_sample_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_sample_timer, (uint64_t)BH_SAMPLE_MS * 1000ULL));

    /* Flush a SD cada 10 min (BH_FLUSH_INTERVAL_MS).
     * 3072 se quedaba corto: bootloop en produccion el 08-sep-2026, un panic
     * cada ~10 min (el mismo intervalo) siempre en el primer BH_LOCK() de la
     * tarea, dentro de spinlock_acquire -- desbordamiento de pila corrompiendo
     * el semaforo, no un fallo del propio semaforo (fopen/fprintf/fclose a SD
     * es de lo mas hambriento de pila de todo ESP-IDF). Subido a 6144. */
    if (xTaskCreate(bh_flush_task, "bh_flush_task", 6144, NULL,
                     tskIDLE_PRIORITY + 2, &s_bh_flush_task_handle) != pdPASS) {
        ESP_LOGE(TAG, "No se pudo crear la tarea de flush: sin volcado periodico a SD");
    }
    const esp_timer_create_args_t flush_args = {
        .callback = bh_flush_timer_cb,
        .name = "bh_flush",
    };
    if (esp_timer_create(&flush_args, &s_bh_flush_timer) == ESP_OK) {
        if (esp_timer_start_periodic(s_bh_flush_timer, (uint64_t)BH_FLUSH_INTERVAL_MS * 1000ULL) != ESP_OK) {
            /* A9-08 (auditoria del 29-nov-2026): el fallo del start se tragaba
             * en silencio y el volcado periodico moria sin dejar rastro. */
            ESP_LOGE(TAG, "No se pudo arrancar el timer de flush: sin volcado periodico a SD");
            esp_timer_delete(s_bh_flush_timer);
            s_bh_flush_timer = NULL;
        } else {
            ESP_LOGI(TAG, "BH flush timer iniciado (%d ms)", BH_FLUSH_INTERVAL_MS);
        }
    } else {
        ESP_LOGE(TAG, "No se pudo crear el timer de flush: sin volcado periodico a SD");
    }

    ESP_LOGI(TAG, "battery_history initialised (sample %dms, %d points)",
             BH_SAMPLE_MS, BH_POINTS);
    return ESP_OK;
}

size_t battery_history_get_series(bh_source_t src,
                                  bh_point_t *out_points,
                                  int32_t *out_oldest_ts,
                                  int32_t *out_newest_ts)
{
    if (src >= BH_SRC_COUNT || !out_points || !s_bufs) return 0;
    /* Copia en bloque bajo lock (dos memcpy que ademas dejan el orden
     * cronologico: [write_idx..fin] + [0..write_idx]) para minimizar el tiempo
     * con BH_LOCK tomado: antes el copiado punto-a-punto con ramas retenia el
     * lock hasta 8640 iteraciones y bloqueaba el RX BLE (update_latest) y el
     * timer de muestreo. oldest/newest se calculan ya FUERA del lock. */
    BH_LOCK();
    bh_buffer_t *b = &s_bufs[src];
    size_t count;
    if (b->wrapped) {
        size_t tail = BH_POINTS - b->write_idx;
        memcpy(out_points, &b->points[b->write_idx], tail * sizeof(bh_point_t));
        memcpy(out_points + tail, &b->points[0], b->write_idx * sizeof(bh_point_t));
        count = BH_POINTS;
    } else {
        memcpy(out_points, b->points, b->write_idx * sizeof(bh_point_t));
        count = b->write_idx;
    }
    BH_UNLOCK();

    int32_t oldest = INT32_MAX, newest = INT32_MIN;
    for (size_t i = 0; i < count; ++i) {
        if (out_points[i].valid) {
            if (out_points[i].ts < oldest) oldest = out_points[i].ts;
            if (out_points[i].ts > newest) newest = out_points[i].ts;
        }
    }
    if (out_oldest_ts) *out_oldest_ts = (oldest == INT32_MAX ? 0 : oldest);
    if (out_newest_ts) *out_newest_ts = (newest == INT32_MIN ? 0 : newest);
    return count;
}
