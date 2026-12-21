#include "victron_ble.h"
#include "config_storage.h"
#include "victron_records.h"
#include "victron_products.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>   /* A5-07, auditoria del 29-nov-2026: flags del escaneo */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "aes/esp_aes.h"

/* El Bluetooth del C6 lo enciende el P4 (host) antes de nimble_port_init(): en
 * esp_hosted 3.x eso es esp_hosted_bt_host_stack_setup(), que ademas ata el HCI
 * a NimBLE. Ver docs/migration.md de esp-hosted (3.0.0). */
#include "esp_hosted.h"
#include "esp_hosted_bt_host_stack.h"

static const char *TAG = "victron_ble";

static bool victron_debug_enabled = false;
#define VDBG(fmt, ...) do { if (victron_debug_enabled) ESP_LOGI(TAG, fmt, ##__VA_ARGS__); } while(0)

/* EL DETALLE POR TRAMA, DETRAS DEL INTERRUPTOR (22-nov-2026).
 *
 * Cada notificacion BLE de los tres Victron escribia 2-3 lineas INFO con todos
 * sus campos. Medido en la tarjeta del 22-nov: 496 de las 502 lineas del anillo
 * de log eran victron_ble, a ~21 lineas/s, o sea que las 500 lineas del anillo
 * guardaban 24 SEGUNDOS de historia. Por eso los logs que se guardan desde la
 * pantalla no traen ni una linea del servidor de viaje, del GPS ni del
 * odometro: se las come esto, y un 500 del inicio de viaje queda
 * indiagnosticable.
 *
 * El detalle completo sigue estando detras de VDBG (victron_debug_enabled, y
 * las tramas crudas detras del suyo de mas abajo). Para que el log tenga
 * historia util queda UNA linea por aparato y minuto con lo que se mira. */
static bool toca_resumen(TickType_t *ultimo_tick)
{
    TickType_t ahora = xTaskGetTickCount();
    if (*ultimo_tick != 0 && (ahora - *ultimo_tick) < pdMS_TO_TICKS(60000)) return false;
    *ultimo_tick = ahora;
    return true;
}
static TickType_t s_log_solar_tick, s_log_bmv_tick, s_log_dcdc_tick;
/* A5-06 (auditoria del 29-nov-2026): tick de resumen por tipo tambien para
 * Inverter, SmartLithium y Orion XS, que logueaban 2 lineas INFO por trama. */
static TickType_t s_log_inv_tick, s_log_lit_tick, s_log_orion_tick;

#define NA_U16_SIGNED   0x7FFF
#define NA_U16_UNSIGNED 0xFFFF
#define NA_U8           0xFF
#define NA_U9           0x1FF
#define NA_U10          0x3FF
#define NA_U22          0x3FFFFF

// Multiple device configuration
static victron_device_config_t device_configs[VICTRON_MAX_DEVICES];
static uint8_t device_count = 0;
/* Protege device_configs/device_count: se leen en la task NimBLE (hot path)
 * y se reescriben desde la task UI/HTTP en victron_ble_reload_device_config().
 * Sin esto un reload podia dejar ver un frame con el array a medio escribir. */
static SemaphoreHandle_t device_config_mutex = NULL;
static uint8_t legacy_aes_key[16];  // Fallback for single-key compatibility

typedef enum {
    VICTRON_MANUFACTURER_RECORD_PRODUCT_ADVERTISEMENT = 0x10,
} victron_manufacturer_record_type_t;

typedef struct __attribute__((packed)) {
    uint16_t vendorID;
    uint8_t  manufacturer_record_type;
    uint8_t  manufacturer_record_length;
    uint16_t product_id;
    uint8_t  victronRecordType;
    uint16_t nonceDataCounter;
    uint8_t  encryptKeyMatch;
    uint8_t  victronEncryptedData[VICTRON_ENCRYPTED_DATA_MAX_SIZE];
    uint8_t  nullPad;
} victronManufacturerData;

static victron_data_cb_t data_cb = NULL;
void victron_ble_register_callback(victron_data_cb_t cb) { data_cb = cb; }

static victron_ble_extra_adv_cb_t extra_adv_cb = NULL;
void victron_ble_register_extra_adv_cb(victron_ble_extra_adv_cb_t cb)
{
    extra_adv_cb = cb;
}

static void ble_host_task(void *param);
static int ble_gap_event_handler(struct ble_gap_event *event, void *arg);
static void ble_app_on_sync(void);
/* Higiene (10-dic-2026): sin reset_cb, un reset del controlador BT del C6 no
 * deja ni una linea en el log y el escaneo se queda mudo sin explicacion. */
static void ble_app_on_reset(int reason);

static inline int32_t sign_extend(uint32_t value, uint8_t bits)
{
    uint32_t shift = 32u - bits;
    return (int32_t)(value << shift) >> shift;
}

/* -------------------------------------------------------------------------- */
/*  Device Configuration Lookup                                               */
/* -------------------------------------------------------------------------- */

/* Copia el dispositivo encontrado a *out en vez de devolver un puntero al
 * array compartido: un puntero seguiria vivo despues de soltar el mutex, y
 * victron_ble_reload_device_config() puede reescribir device_configs[] desde
 * otra tarea justo en ese hueco -- el caller acabaria leyendo una AES key a
 * medio escribir, o de un dispositivo que ya no es el que busco. Los ~67
 * bytes del struct salen mas baratos que el riesgo. Detectado auditando el
 * 07-sep-2026. */
static bool find_device_config_by_mac(const uint8_t mac[6], victron_device_config_t *out)
{
    // Format the MAC address as string for comparison (BLE addresses are stored in reverse order)
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]);

    // Search for matching device configuration (bajo mutex: el reload puede
    // reescribir device_configs/device_count desde otra task a la vez).
    bool found = false;
    if (device_config_mutex) xSemaphoreTake(device_config_mutex, portMAX_DELAY);
    for (int i = 0; i < device_count; i++) {
        if (device_configs[i].enabled &&
            strcasecmp(device_configs[i].mac_address, mac_str) == 0) {
            if (out) *out = device_configs[i];
            found = true;
            break;
        }
    }
    if (device_config_mutex) xSemaphoreGive(device_config_mutex);

    if (found) {
        VDBG("Found device config for MAC %s: '%s'", mac_str, out ? out->device_name : "?");
    } else {
        VDBG("No device config found for MAC %s", mac_str);
    }
    return found;
}

/* -------------------------------------------------------------------------- */
/*  Initialization                                                            */
/* -------------------------------------------------------------------------- */

void victron_ble_init(void)
{
    /* NVS ya viene inicializado por main.c; no repetimos. Si esa
     * inicializacion fallara aqui haria ESP_ERROR_CHECK -> panic loop
     * infinito sin oportunidad de recuperacion. */

    if (device_config_mutex == NULL) {
        device_config_mutex = xSemaphoreCreateMutex();
        if (device_config_mutex == NULL) {
            ESP_LOGE(TAG, "Failed to create device config mutex");
        }
    }

    // Load multiple device configurations
    if (load_victron_devices(device_configs, &device_count, VICTRON_MAX_DEVICES) == ESP_OK) {
        ESP_LOGI(TAG, "Loaded %d Victron device configurations", device_count);
        for (int i = 0; i < device_count; i++) {
            if (device_configs[i].enabled) {
                ESP_LOGI(TAG, "Device %d: MAC=%s, Name='%s', Enabled=%s",
                         i, device_configs[i].mac_address, device_configs[i].device_name,
                         device_configs[i].enabled ? "YES" : "NO");
            }
        }
    } else {
        ESP_LOGW(TAG, "Failed to load device configurations");
        device_count = 0;
    }

    // Load legacy single AES key as fallback for compatibility
    if (load_aes_key(legacy_aes_key) == ESP_OK) {
        ESP_LOGI(TAG, "Loaded legacy AES key for compatibility");
    } else {
        ESP_LOGW(TAG, "No legacy AES key found, using default");
        const uint8_t default_key[16] = {
            0x4B,0x71,0x78,0xE6, 0x4C,0x82,0x8A,0x26,
            0x2C,0xDD,0x51,0x61, 0xE3,0x40,0x4B,0x7A
        };
        memcpy(legacy_aes_key, default_key, sizeof(legacy_aes_key));
    }

    /* DETALLE POR ANUNCIO DESDE LA NVS (10-dic-2026). El flag ya existia
     * (load_victron_debug/save_victron_debug en config_storage) pero NADIE lo
     * leia: victron_debug_enabled nacia false y el interruptor de la UI no
     * hacia nada, asi que el [DIAG] por anuncio y las tramas crudas eran
     * inalcanzables. Aqui se carga al arrancar. Para encenderlo: exportar la
     * configuracion a la SD, poner "victron_debug": true e importarla (el
     * import reinicia la pantalla; ver config_backup.c:520). */
    bool dbg_nvs = false;
    if (load_victron_debug(&dbg_nvs) == ESP_OK) {
        victron_debug_enabled = dbg_nvs;
    }
    ESP_LOGI(TAG, "detalle por anuncio (VDBG): %s",
             victron_debug_enabled ? "ENCENDIDO" : "apagado");

    /* El controlador BT vive en el C6 y el HCI hay que engancharlo desde aqui
     * antes de arrancar NimBLE. En esp_hosted 2.x eran dos llamadas
     * (bt_controller_init + _enable) porque el nucleo llevaba dentro el pegamento
     * VHCI; la 3.x lo saca a un adaptador aparte y lo hace todo una sola:
     * esp_hosted_bt_host_stack_setup() enciende el controlador del C6 Y ata el
     * HCI a la pila que diga CONFIG_BT_NIMBLE_ENABLED (ver docs/migration.md de
     * esp-hosted, seccion 3.0.0). Si falla, se sigue igualmente: el propio
     * nimble_port_init dira si no hay transporte, y asi un fallo de la radio no
     * impide que la pantalla arranque. OJO: con un C6 viejo esto devuelve
     * ESP_FAIL y el BLE no arranca (host y esclavo van emparejados; ver
     * C6_FIRMWARE_ACTUALIZACION.md). */
    esp_hosted_bt_host_stack_cfg_t bt_cfg = ESP_HOSTED_BT_HOST_STACK_CONFIG_DEFAULT();
    esp_err_t bt_err = esp_hosted_bt_host_stack_setup(&bt_cfg);
    if (bt_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_hosted_bt_host_stack_setup fallo: %s (0x%x) -- "
                      "mira si el C6 necesita actualizarse", esp_err_to_name(bt_err), bt_err);
        /* SIN TRANSPORTE NO SE ARRANCA NIMBLE (09-dic-2026): antes se seguia y
         * nimble_port_init se quedaba con el HCI sin atar. Con el C6 a medias
         * (host 3.x + radio 2.x) el RPC de arriba ni contesta y lo unico que se
         * gana siguiendo es ruido; mejor dejar el BLE apagado y decirlo. */
        return;
    }

    ESP_LOGI(TAG, "Initializing NimBLE stack");
    esp_err_t ble_err = nimble_port_init();
    if (ble_err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s (0x%x); BLE deshabilitado",
                 esp_err_to_name(ble_err), ble_err);
        return;
    }
    ble_hs_cfg.sync_cb = ble_app_on_sync;
    /* Un reset del controlador del C6 (o del enlace esp_hosted) llega por aqui;
     * sin este callback se perdia sin traza. Es solo visibilidad: la pila se
     * re-sincroniza sola y sync_cb vuelve a correr. */
    ble_hs_cfg.reset_cb = ble_app_on_reset;
    nimble_port_freertos_init(ble_host_task);
}

void victron_ble_reload_device_config(void)
{
    ESP_LOGI(TAG, "Reloading Victron device configuration");

    /* La escritura del array se hace bajo mutex para que la task NimBLE no
     * lea device_configs/device_count a medio actualizar (1 frame basura). */
    if (device_config_mutex) xSemaphoreTake(device_config_mutex, portMAX_DELAY);
    esp_err_t load_err = load_victron_devices(device_configs, &device_count, VICTRON_MAX_DEVICES);
    if (load_err != ESP_OK) {
        device_count = 0;
    }
    if (device_config_mutex) xSemaphoreGive(device_config_mutex);

    if (load_err == ESP_OK) {
        ESP_LOGI(TAG, "Reloaded %d Victron device configurations", device_count);
        for (int i = 0; i < device_count; i++) {
            if (device_configs[i].enabled) {
                ESP_LOGI(TAG, "Device %d: MAC=%s, Name='%s', Enabled=%s",
                         i, device_configs[i].mac_address, device_configs[i].device_name,
                         device_configs[i].enabled ? "YES" : "NO");
            }
        }

        // Refresh the UI device list to show the updated configuration
        extern void ui_refresh_victron_device_list(void);
        ui_refresh_victron_device_list();
    } else {
        ESP_LOGW(TAG, "Failed to reload device configurations");
    }
}

/* -------------------------------------------------------------------------- */
/*  BLE Stack                                                                 */
/* -------------------------------------------------------------------------- */

static void ble_host_task(void *param)
{
    ESP_LOGI(TAG, "BLE host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ── Escaneo: encendido, y PARADO mientras hay una OTA en curso ───────────
 *
 * POR QUE (27-nov-2026): la OTA de la cabina se moria con "Se corto la
 * descarga". En el log de la P4 se veia "0 B desde RAM en 162879 ms": el fichero
 * estaba en PSRAM y no salia ni un byte. La radio del C6 lleva a la vez el
 * Wi-Fi (por donde va la OTA) y el BLE del escaneo de Victron, que con el banco
 * vacio escanea sin parar. Ahora, mientras se sirve un .bin, el escaneo se para
 * y al terminar se vuelve a encender.
 *
 * El cambio se hace EN LA TAREA DE NIMBLE: ble_gap_disc() no es seguro desde
 * otra tarea, asi que se pide con un evento en su cola.
 *
 * A5-07 (auditoria del 29-nov-2026): estos flags los leen y escriben la tarea
 * NimBLE y las tareas httpd de la OTA a la vez; son _Atomic (data race C11). */
static _Atomic bool        s_scan_activo;
static _Atomic bool        s_scan_querido = true;
static _Atomic bool        s_scan_evento_en_cola;
/* A5-02 (auditoria del 29-nov-2026): la cola de NimBLE EXISTE desde
 * nimble_port_init(), pero s_ev_scan solo queda inicializado en
 * ble_app_on_sync() (ble_npl_event_init). Encolar un evento a cero antes del
 * sync hace deref de NULL en npl_freertos_eventq_put -> PANIC de la P4 en
 * mitad de una OTA (visto con "AP ok, BLE muerto" de main.c: C6 sin
 * actualizar). Hasta que el sync pase solo se guarda el deseo y
 * ble_app_on_sync() lo aplica al arrancar. */
static _Atomic bool        s_sync_hecho;
/* A5-08 (auditoria del 29-nov-2026): pausas de descarga en curso. Cada
 * victron_ble_escanear(false) suma una y cada escanear(true) resta una; el
 * escaneo solo se reanuda cuando el contador vuelve a 0. Asi dos OTAs a la
 * vez no se pisan: la primera que acabe ya no enciende el escaneo debajo de
 * la segunda. */
static _Atomic int         s_scan_pausas;
/* A4-03 (auditoria del 29-nov-2026): reintentos de ble_gap_disc(). Solo lo
 * toca scan_aplicar() (tarea NimBLE), no hace falta atomico. */
static int                 s_scan_reintentos;
static struct ble_npl_event s_ev_scan;
static struct ble_npl_callout s_scan_callout;

/* CONTADORES DE ANUNCIOS (10-dic-2026). Antes eran static DENTRO de
 * ble_gap_event_handler(), o sea que "0 anuncios" no se podia ver desde fuera:
 * sin un solo anuncio la linea [STATS] (cada 200) no llega a imprimirse nunca y
 * un log sin [STATS] se confunde con "no se miro". Ahora son de fichero para que
 * el latido de abajo pueda leerlos. Los escribe SOLO la tarea de NimBLE; se leen
 * enteros (uint32_t alineado), no hace falta mas que volatile. */
static volatile uint32_t      s_adv_total;
static volatile uint32_t      s_adv_victron;
static volatile uint32_t      s_adv_senso4s;

/* Latido de recepcion: mientras el total siga a 0 sale una linea por minuto
 * diciendolo; en cuanto llega el primer anuncio se calla (el [STATS] de cada
 * 200 ya cuenta el volumen) y no se rearma. */
#define STATS_LATIDO_MS 60000
static struct ble_npl_callout s_stats_callout;
/* El callout se crea en el sync. Si esa reserva fallara (RAM interna muy justa:
 * el 09-dic hubo mempool OOM en plena faena) se deja sin latido en vez de
 * tocar un callout a medio inicializar. */
static bool s_stats_callout_ok;

static void scan_aplicar(struct ble_npl_event *ev);

static void scan_pedir(void)
{
    if (atomic_load(&s_scan_evento_en_cola)) return;
    /* A5-02: no es que antes del sync "no haya cola" (el comentario anterior
     * era falso: nimble_port_init ya la crea); es que s_ev_scan no esta
     * inicializado. Sin sync no se encola nada: el deseo queda apuntado y
     * ble_app_on_sync() lo aplica al arrancar. */
    if (!atomic_load(&s_sync_hecho)) return;
    atomic_store(&s_scan_evento_en_cola, true);
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_ev_scan);
}

static void scan_aplicar(struct ble_npl_event *ev)
{
    atomic_store(&s_scan_evento_en_cola, false);
    if (atomic_load(&s_scan_querido) && !atomic_load(&s_scan_activo)) {
        struct ble_gap_disc_params disc_params = {
            .itvl = 0x0060, .window = 0x0030,
            /* SCAN ACTIVO (passive=0): imprescindible para el Senso4s. Su
             * anuncio principal solo trae el service UUID 0x7081; el
             * manufacturer data (company ID 0x09CC + los 12 bytes de nivel)
             * viene en la respuesta a SCAN_REQ, que un escaner pasivo nunca
             * pide. Con passive=1 el Senso4s se oia pero no se podia leer. */
            .passive = 0, .filter_policy = 0, .limited = 0
        };
        int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER,
                              &disc_params, ble_gap_event_handler, NULL);
        if (rc) {
            /* A4-03: fallar aqui (tipico al REANUDAR tras una OTA) dejaba
             * s_scan_activo false y sin evento en cola: el escaneo Victron
             * se apagaba para siempre. Se reintenta hasta 3 veces con 1 s
             * de espera (callout en la propia cola de NimBLE) y si se rinde
             * se avisa. El estado queda coherente: el flag de evento en
             * cola se pone al armar el callout y scan_aplicar lo limpia al
             * entrar, venga del evento o del callout. */
            ESP_LOGE(TAG, "Error starting discovery; rc=%d", rc);
            if (s_scan_reintentos < 3) {
                s_scan_reintentos++;
                atomic_store(&s_scan_evento_en_cola, true);
                ble_npl_callout_reset(&s_scan_callout,
                                      ble_npl_time_ms_to_ticks32(1000));
            } else {
                s_scan_reintentos = 0;
                ESP_LOGW(TAG, "escaneo BLE: ble_gap_disc() falla tambien al "
                              "reintentar; me rindo (se volvera a pedir con la "
                              "proxima peticion de escaneo)");
            }
        } else {
            s_scan_reintentos = 0;
            atomic_store(&s_scan_activo, true);
            ESP_LOGI(TAG, "Started Victron BLE scan");
            /* Latido de recepcion: dentro de un minuto se sabra si el C6 esta
             * entregando anuncios o si el silencio es del camino RX. */
            if (s_stats_callout_ok) {
                ble_npl_callout_reset(&s_stats_callout,
                                      ble_npl_time_ms_to_ticks32(STATS_LATIDO_MS));
            }
        }
    } else if (!atomic_load(&s_scan_querido) && atomic_load(&s_scan_activo)) {
        ble_gap_disc_cancel();
        atomic_store(&s_scan_activo, false);
        /* Con el escaneo parado (OTA) el latido sobra: se apaga. */
        if (s_stats_callout_ok) ble_npl_callout_stop(&s_stats_callout);
        /* A4-03: la pausa corta cualquier tanda de reintentos; el proximo
         * reanude vuelve a tener su presupuesto completo. */
        s_scan_reintentos = 0;
        ESP_LOGW(TAG, "escaneo BLE PARADO (OTA de una pantalla en curso)");
    }
}

/* Latido de recepcion (ver el comentario de s_adv_total). Corre en la cola de
 * NimBLE, igual que el callout de reintentos, asi que no hay carrera con el
 * contador ni con el escaneo. */
static void stats_latido(struct ble_npl_event *ev)
{
    (void)ev;
    /* Escaneo parado (OTA) o pausado: no se rearma. */
    if (!atomic_load(&s_scan_activo)) return;
    if (s_adv_total == 0) {
        ESP_LOGW(TAG, "[STATS] %d s de escaneo y 0 anuncios: el controlador del "
                      "C6 no esta entregando nada por el HCI. Con los Victron "
                      "encendidos esto apunta al camino RX (esp_hosted/CP), no a "
                      "la pila de NimBLE",
                 STATS_LATIDO_MS / 1000);
        ble_npl_callout_reset(&s_stats_callout,
                              ble_npl_time_ms_to_ticks32(STATS_LATIDO_MS));
    }
    /* Con anuncios llegando NO se rearma: el [STATS] de cada 200 ya da el
     * volumen y aqui solo se buscaba distinguir 0 de "alguno". */
}

void victron_ble_escanear(bool activar)
{
    if (activar) {
        /* A5-08: soltar la pausa de ESTA descarga. Si quedan otras en curso
         * (contador > 0) no se toca el deseo; solo al llegar a 0 se vuelve a
         * pedir el escaneo. Un "encender" sin pausa previa no deja el
         * contador negativo. */
        int prev = atomic_fetch_sub(&s_scan_pausas, 1);
        if (prev <= 0) {
            atomic_store(&s_scan_pausas, 0);
            prev = 0;
        }
        if (prev > 1) return;
    } else {
        atomic_fetch_add(&s_scan_pausas, 1);
    }
    if (atomic_load(&s_scan_querido) == activar &&
        !atomic_load(&s_scan_evento_en_cola)) return;
    atomic_store(&s_scan_querido, activar);
    if (activar) {
        ESP_LOGI(TAG, "escaneo BLE: se vuelve a encender");
    }
    scan_pedir();
}

static void ble_app_on_sync(void)
{
    /* El escaneo lo enciende scan_aplicar(), por el mismo camino que la pausa:
     * asi hay un solo sitio que manda sobre ble_gap_disc(). */
    ble_npl_event_init(&s_ev_scan, scan_aplicar, NULL);
    /* El callout de reintento se cuelga de la misma cola (A4-03). */
    ble_npl_callout_init(&s_scan_callout, nimble_port_get_dflt_eventq(),
                         scan_aplicar, NULL);
    /* Latido de recepcion (10-dic-2026), mismo patron que el callout de
     * reintentos. ble_npl_callout_init es idempotente: en un re-sync reusa el
     * bloque del pool en vez de reservar otro. */
    s_stats_callout_ok = (ble_npl_callout_init(&s_stats_callout,
                              nimble_port_get_dflt_eventq(),
                              stats_latido, NULL) == 0);
    atomic_store(&s_sync_hecho, true);
    /* A5-07: NO se resetea s_scan_querido=true: un re-sync con una OTA en
     * curso (querido pedido false antes del sync) reencenderia el escaneo
     * debajo de la descarga. El deseo queda como lo pidio la ultima OTA. */
    atomic_store(&s_scan_activo, false);
    atomic_store(&s_scan_evento_en_cola, false);
    scan_pedir();
}

/* Reset del controlador del C6 visto desde el host (10-dic-2026). NimBLE ya
 * re-sincroniza solo: esto solo lo deja escrito. */
static void ble_app_on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE: reset del controlador BT del C6 (reason=%d); "
                  "se espera un nuevo sync", reason);
}

/* -------------------------------------------------------------------------- */
/*  Utility                                                                   */
/* -------------------------------------------------------------------------- */

static const char* get_device_type_name(uint8_t type)
{
    switch (type) {
        case 0x00: return "Test Record";
        case 0x01: return "Solar Charger";
        case 0x02: return "Battery Monitor";
        case 0x03: return "Inverter";
        case 0x04: return "DC/DC Converter";
        case 0x05: return "SmartLithium";
        case 0x06: return "Inverter RS";
        case 0x07: return "GX-Device";
        case 0x08: return "AC Charger";
        case 0x09: return "Smart Battery Protect";
        case 0x0A: return "Lynx Smart BMS";
        case 0x0B: return "Multi RS";
        case 0x0C: return "VE.Bus";
        case 0x0D: return "DC Energy Meter";
        case 0x0F: return "Orion XS";
        default:   return "Unknown/Reserved";
    }
}

/* -------------------------------------------------------------------------- */
/*  GAP Event Handler                                                         */
/* -------------------------------------------------------------------------- */

static void ble_procesa_solar(const uint8_t *output, int encr_size, uint16_t product_id)
{
    /* Necesitamos al menos 12 bytes (output[0..11]). Sin esta guarda
     * un payload corto se decodifica como ceros y publica V=0/SoC=0. */
    if (encr_size < 12) {
        ESP_LOGW(TAG, "Solar payload too short: %d", encr_size);
        return;
    }
    const victron_record_solar_charger_t *r = (const victron_record_solar_charger_t *)output;

    uint16_t load_raw = (uint16_t)output[10] | ((uint16_t)(output[11] & 0x01) << 8);
    float load_current_A = (load_raw == 0x1FF) ? 0.0f : load_raw / 10.0f;

    VDBG("=== SmartSolar Charger ===");
    VDBG("Vbat=%.2fV Ibat=%.1fA PV=%uW Yield=%.2fkWh Load=%.1fA",
         r->battery_voltage_centi / 100.0f,
         r->battery_current_deci / 10.0f,
         r->pv_power_w,
         r->yield_today_centikwh / 100.0f,
         load_current_A);
    if (toca_resumen(&s_log_solar_tick)) {
        ESP_LOGI(TAG, "solar: Vbat=%.2fV Ibat=%.1fA PV=%uW Yield=%.2fkWh",
                 r->battery_voltage_centi / 100.0f,
                 r->battery_current_deci / 10.0f,
                 r->pv_power_w,
                 r->yield_today_centikwh / 100.0f);
    }

    if (data_cb) {
        victron_data_t parsed = {
            .type = VICTRON_BLE_RECORD_SOLAR_CHARGER,
            .product_id = product_id
        };
        parsed.record.solar.device_state = r->device_state;
        parsed.record.solar.charger_error = r->charger_error;
        /* Centinelas NA -> 0 (el UI los trata como "--"/sin dato). */
        parsed.record.solar.battery_voltage_centi =
            (r->battery_voltage_centi == (int16_t)0x7FFF) ? 0 : r->battery_voltage_centi;
        parsed.record.solar.battery_current_deci =
            (r->battery_current_deci == (int16_t)0x7FFF) ? 0 : r->battery_current_deci;
        parsed.record.solar.yield_today_centikwh =
            (r->yield_today_centikwh == 0xFFFF) ? 0 : r->yield_today_centikwh;
        parsed.record.solar.pv_power_w =
            (r->pv_power_w == 0xFFFF) ? 0 : r->pv_power_w;
        parsed.record.solar.load_current_deci = load_raw;
        data_cb(&parsed);
    }
}

static void ble_procesa_bmv(const uint8_t *output, int encr_size, uint16_t product_id)
{
    /* Lee hasta b[14] (15 bytes); sin la guarda los bytes faltantes
     * se interpretan como ceros y producen lecturas fabricadas. */
    if (encr_size < 15) {
        ESP_LOGW(TAG, "BMV payload too short: %d", encr_size);
        return;
    }
    const uint8_t *b = output;

    uint16_t ttg_raw     = b[0] | (b[1] << 8);
    uint16_t voltage_raw = b[2] | (b[3] << 8);
    uint16_t alarm_raw   = b[4] | (b[5] << 8);
    uint16_t aux_raw     = b[6] | (b[7] << 8);

    uint64_t tail = 0;
    for (int i = 0; i < 7; i++)
        tail |= ((uint64_t)b[8 + i]) << (8 * i);

    uint8_t aux_input = tail & 0x03; tail >>= 2;
    uint32_t current_raw  = tail & ((1u << 22) - 1u);
    int32_t current_bits  = sign_extend(current_raw, 22); tail >>= 22;
    uint32_t consumed_raw = tail & ((1u << 20) - 1u);
    int32_t consumed_bits = sign_extend(consumed_raw, 20); tail >>= 20;
    uint32_t soc_bits = tail & ((1u << 10) - 1u);

    float current_A   = current_bits / 1000.0f;

    /* El SoC de 10 bits tiene su PROPIO "no disponible" (0x3FF = 1023):
     * el SmartShunt lo manda asi hasta que sincroniza con la bateria.
     * Antes se dejaba pasar tal cual "para que lo gestionara la UI
     * (>1000)", y ese 102.3 % falso se escapaba por cuatro sitios a la
     * vez: la telemetria UDP (la cabina lo saturaba a 100 % en verde),
     * la pantalla de dispositivos, el rele de excedente solar (que se
     * activa con SoC alto) y las dos comprobaciones de umbral de
     * ble_ingest/device_tracker, que miraban 0xFFFF -- imposible en un
     * campo de 10 bits, o sea codigo muerto. Se traduce AQUI, en la
     * frontera, al centinela que el resto del firmware ya usa (0xFFFF),
     * y asi esas dos comprobaciones vuelven a vivir.
     * Visto en el banco el 24-sep-2026: 2.619 tramas con SOC=102.3 %
     * en una sola tanda de dos horas. */
    const bool soc_sin_dato = (soc_bits >= NA_U10);
    if (soc_sin_dato) soc_bits = VICTRON_SOC_NA;

    /* ── ¿ES CREIBLE ESTE REGISTRO? (13-oct-2026) ──────────────────
     *
     * POR QUE HACE FALTA: el usuario vio un pico de 216 A en los logs
     * de la app que "no es real" (la bateria es de 150 A). Y el AES-CTR
     * NO TIENE CONTROL DE INTEGRIDAD: cualquier byte que se tuerza en
     * el aire sale como otro byte en claro, con el registro igual de
     * bien formado. Antes de descifrar solo se comprueba UN byte de la
     * clave (encryptKeyMatch) y el tamano, asi que un anuncio corrupto
     * se cuela y produce un numero perfectamente valido... y falso.
     *
     * LO QUE **NO** SE HACE: descartar por magnitud de corriente. Un
     * corto de verdad da corriente alta y hay que verlo -- tirarlo
     * seria justo callarse el caso que mas importa.
     *
     * LO QUE SI: descartar por INCOHERENCIA del registro ENTERO. Un
     * SmartShunt siempre manda una tension de bateria creible, asi que
     * si la tension es absurda, el registro es basura y se tira entero
     * (no solo la corriente). 60 V de tope cubre 12, 24 y 48 V con
     * margen: por encima de eso no hay instalacion de autocaravana.
     * Y el SoC, si viene, no puede pasar del 100 %.
     *
     * A5-05 (auditoria del 29-nov-2026): el centinela de tension "no
     * disponible" (0x7FFF = 32767) pasaba el tope de 6000 y tiraba el
     * registro entero con un "registro INCOHERENTE" falso, dejando
     * inalcanzable la rama NA->"--" de mas abajo. El centinela se
     * comprueba ANTES del tope: la tension NA no es incoherente, es
     * "sin dato", y su corriente/SoC/consumido SI valen. */
    const bool vbat_sin_dato = (voltage_raw == NA_U16_SIGNED);
    if (!vbat_sin_dato && voltage_raw > 6000) {
        ESP_LOGW(TAG, "registro INCOHERENTE: Vbat=%.2fV -- descartado "
                      "(posible anuncio corrupto; Ibat=%.3fA SOC=%u)",
                 voltage_raw / 100.0f, current_A, (unsigned)soc_bits);
        return;
    }
    /* Solo el SoC que SI trae dato: 0x3FF es su centinela de "no
     * disponible" y no significa nada. */
    if (!soc_sin_dato && soc_bits > 1000) {
        ESP_LOGW(TAG, "registro INCOHERENTE: SOC=%u (>100%%) -- descartado",
                 (unsigned)soc_bits);
        return;
    }

    VDBG("=== Battery Monitor ===");
    if (soc_sin_dato)
        VDBG("Vbat=%.2fV Ibat=%.3fA SOC=-- (sin dato) TTG=%u min",
             voltage_raw / 100.0f, current_A, ttg_raw);
    else
        VDBG("Vbat=%.2fV Ibat=%.3fA SOC=%.1f%% TTG=%u min",
             voltage_raw / 100.0f, current_A, soc_bits / 10.0f, ttg_raw);
    VDBG("Aux=%u (%.2fV), Alarm=0x%04X",
         aux_input, aux_raw / 100.0f, alarm_raw);
    if (toca_resumen(&s_log_bmv_tick)) {
        /* A5-05: con la tension NA el resumen no debe ensenar un
         * "327.67 V" falso; "--", como hace la UI con el 0. */
        char vbat_txt[12];
        if (vbat_sin_dato)
            snprintf(vbat_txt, sizeof(vbat_txt), "--");
        else
            snprintf(vbat_txt, sizeof(vbat_txt), "%.2fV",
                     voltage_raw / 100.0f);
        if (soc_sin_dato)
            ESP_LOGI(TAG, "bmv: Vbat=%s Ibat=%.3fA SOC=-- Alarm=0x%04X",
                     vbat_txt, current_A, alarm_raw);
        else
            ESP_LOGI(TAG, "bmv: Vbat=%s Ibat=%.3fA SOC=%.1f%% Alarm=0x%04X",
                     vbat_txt, current_A, soc_bits / 10.0f, alarm_raw);
    }

    if (data_cb) {
        victron_data_t parsed = {
            .type = VICTRON_BLE_RECORD_BATTERY_MONITOR,
            .product_id = product_id
        };
        parsed.record.battery.time_to_go_minutes = ttg_raw;
        parsed.record.battery.battery_voltage_centi = voltage_raw;
        parsed.record.battery.alarm_reason = alarm_raw;
        parsed.record.battery.aux_value = aux_raw;
        parsed.record.battery.aux_input = aux_input;
        parsed.record.battery.battery_current_milli = current_bits;
        parsed.record.battery.consumed_ah_deci = consumed_bits;
        parsed.record.battery.soc_deci_percent = (uint16_t)soc_bits;
        /* NA -> 0 para voltaje (el UI muestra "--" si es 0). El SoC NA
         * ya viene traducido a VICTRON_SOC_NA aqui arriba. */
        if (voltage_raw == 0x7FFF)
            parsed.record.battery.battery_voltage_centi = 0;
        /* Corriente (22-bit) y consumed Ah (20-bit) tienen su propio
         * centinela NA (todo unos); sign_extend los volvia -1 y la UI
         * mostraba -0.001 A / -0.1 Ah falsos. Mismo trato que el voltaje. */
        if (current_raw == 0x3FFFFF)
            parsed.record.battery.battery_current_milli = 0;
        if (consumed_raw == 0xFFFFF)
            parsed.record.battery.consumed_ah_deci = 0;
        data_cb(&parsed);
    }
}

static void ble_procesa_inversor(const uint8_t *output, int encr_size, uint16_t product_id)
{
    if (encr_size < 11) {
        ESP_LOGW(TAG, "Inverter payload too short: %d", encr_size);
        return;
    }

    const uint8_t *b = output;
    uint8_t device_state = b[0];
    uint16_t alarm_reason = b[1] | (b[2] << 8);
    int16_t battery_voltage_centi = (int16_t)(b[3] | (b[4] << 8));
    uint16_t ac_apparent_power_va = b[5] | (b[6] << 8);

    uint32_t tail = (uint32_t)b[7]
                  | ((uint32_t)b[8] << 8)
                  | ((uint32_t)b[9] << 16)
                  | ((uint32_t)b[10] << 24);
    uint16_t ac_voltage_centi = (uint16_t)(tail & 0x7FFFu);
    uint16_t ac_current_deci = (uint16_t)((tail >> 15) & 0x7FFu);

    /* A5-06 (auditoria del 29-nov-2026): eran 2 lineas INFO por CADA
     * trama; ahora VDBG + resumen 1/min, como los demas tipos. */
    VDBG("=== Inverter ===");
    VDBG("Vbat=%.2fV AC=%.2fV Iac=%.1fA P=%uVA",
         battery_voltage_centi / 100.0f,
         ac_voltage_centi / 100.0f,
         ac_current_deci / 10.0f,
         (unsigned)ac_apparent_power_va);
    if (toca_resumen(&s_log_inv_tick)) {
        ESP_LOGI(TAG, "inverter: Vbat=%.2fV AC=%.2fV Iac=%.1fA P=%uVA",
                 battery_voltage_centi / 100.0f,
                 ac_voltage_centi / 100.0f,
                 ac_current_deci / 10.0f,
                 (unsigned)ac_apparent_power_va);
    }

    if (data_cb) {
        victron_data_t parsed = {
            .type = VICTRON_BLE_RECORD_INVERTER,
            .product_id = product_id
        };
        parsed.record.inverter.device_state = device_state;
        parsed.record.inverter.alarm_reason = alarm_reason;
        parsed.record.inverter.battery_voltage_centi = battery_voltage_centi;
        parsed.record.inverter.ac_apparent_power_va = ac_apparent_power_va;
        parsed.record.inverter.ac_voltage_centi = ac_voltage_centi;
        parsed.record.inverter.ac_current_deci = ac_current_deci;
        data_cb(&parsed);
    }
}

static void ble_procesa_dcdc(const uint8_t *output, int encr_size, uint16_t product_id)
{
    if (encr_size < 10) {
        ESP_LOGW(TAG, "DC/DC payload too short: %d", encr_size);
        return;
    }

    const uint8_t *b = output;
    uint8_t device_state = b[0];
    uint8_t charger_error = b[1];
    uint16_t input_voltage_centi = (uint16_t)(b[2] | (b[3] << 8));
    uint16_t output_voltage_centi = (uint16_t)(b[4] | (b[5] << 8));
    uint32_t off_reason = (uint32_t)b[6]
                        | ((uint32_t)b[7] << 8)
                        | ((uint32_t)b[8] << 16)
                        | ((uint32_t)b[9] << 24);

    VDBG("=== DC/DC Converter ===");
    VDBG("State=%u Error=0x%02X Vin=%.2fV Vout=%.2fV OffReason=0x%08lX",
         (unsigned)device_state,
         (unsigned)charger_error,
         input_voltage_centi / 100.0f,
         output_voltage_centi / 100.0f,
         (unsigned long)off_reason);
    if (toca_resumen(&s_log_dcdc_tick)) {
        ESP_LOGI(TAG, "dcdc: State=%u Error=0x%02X Vin=%.2fV Vout=%.2fV",
                 (unsigned)device_state, (unsigned)charger_error,
                 input_voltage_centi / 100.0f,
                 output_voltage_centi / 100.0f);
    }

    if (data_cb) {
        victron_data_t parsed = {
            .type = VICTRON_BLE_RECORD_DCDC_CONVERTER,
            .product_id = product_id
        };
        parsed.record.dcdc.device_state = device_state;
        parsed.record.dcdc.charger_error = charger_error;
        /* Centinelas NA -> 0 (input 0xFFFF, output 0x7FFF). */
        parsed.record.dcdc.input_voltage_centi =
            (input_voltage_centi == 0xFFFF) ? 0 : input_voltage_centi;
        parsed.record.dcdc.output_voltage_centi =
            (output_voltage_centi == 0x7FFF) ? 0 : output_voltage_centi;
        parsed.record.dcdc.off_reason = off_reason;
        data_cb(&parsed);
    }
}

static void ble_procesa_litio(const uint8_t *output, int encr_size, uint16_t product_id)
{
    if (encr_size < 16) {
        ESP_LOGW(TAG, "Smart Lithium payload too short: %d", encr_size);
        return;
    }

    const uint8_t *b = output;
    uint32_t bms_flags = (uint32_t)b[0]
                       | ((uint32_t)b[1] << 8)
                       | ((uint32_t)b[2] << 16)
                       | ((uint32_t)b[3] << 24);
    uint16_t error_flags = (uint16_t)(b[4] | (b[5] << 8));
    uint8_t cell_values[8];
    for (int i = 0; i < 8; ++i) {
        cell_values[i] = b[6 + i];
    }
    uint16_t packed_voltage = (uint16_t)(b[14] | (b[15] << 8));
    uint16_t battery_voltage_centi = (packed_voltage & 0x0FFFu);
    uint8_t balancer_status = (uint8_t)((packed_voltage >> 12) & 0x0Fu);
    uint8_t temperature_raw = (encr_size > 16) ? b[16] : 0;
    int temperature_c = (int)temperature_raw - 40;

    /* A5-06 (auditoria del 29-nov-2026): INFO por trama -> VDBG +
     * resumen 1/min. */
    VDBG("=== Smart Lithium ===");
    VDBG("Flags=0x%08lX Err=0x%04X Batt=%.2fV Temp=%dC",
         (unsigned long)bms_flags,
         (unsigned)error_flags,
         battery_voltage_centi / 100.0f,
         temperature_c);
    if (toca_resumen(&s_log_lit_tick)) {
        ESP_LOGI(TAG, "lithium: Flags=0x%08lX Err=0x%04X Batt=%.2fV Temp=%dC",
                 (unsigned long)bms_flags,
                 (unsigned)error_flags,
                 battery_voltage_centi / 100.0f,
                 temperature_c);
    }

    if (data_cb) {
        victron_data_t parsed = {
            .type = VICTRON_BLE_RECORD_SMART_LITHIUM,
            .product_id = product_id
        };
        parsed.record.lithium.bms_flags = bms_flags;
        parsed.record.lithium.error_flags = error_flags;
        parsed.record.lithium.cell1_centi = cell_values[0];
        parsed.record.lithium.cell2_centi = cell_values[1];
        parsed.record.lithium.cell3_centi = cell_values[2];
        parsed.record.lithium.cell4_centi = cell_values[3];
        parsed.record.lithium.cell5_centi = cell_values[4];
        parsed.record.lithium.cell6_centi = cell_values[5];
        parsed.record.lithium.cell7_centi = cell_values[6];
        parsed.record.lithium.cell8_centi = cell_values[7];
        parsed.record.lithium.battery_voltage_centi = battery_voltage_centi;
        parsed.record.lithium.balancer_status = balancer_status;
        parsed.record.lithium.temperature_c = temperature_raw;
        data_cb(&parsed);
    }
}

static void ble_procesa_orion(const uint8_t *output, int encr_size, uint16_t product_id)
{
    /* Orion XS DC/DC (record 0x0F). Layout 14 bytes: state, error,
     * Vout(0.01V), Iout(0.1A), Vin(0.01V), Iin(0.1A), off_reason(32).
     * Verificado contra keshavdv/victron-ble. La vista Overview y
     * dashboard_state ya tenian el case ORION_XS esperando este record. */
    if (encr_size < 14) {
        ESP_LOGW(TAG, "Orion XS payload too short: %d", encr_size);
        return;
    }
    const uint8_t *b = output;
    uint8_t device_state = b[0];
    uint8_t charger_error = b[1];
    uint16_t output_voltage_centi = (uint16_t)(b[2] | (b[3] << 8));
    uint16_t output_current_deci  = (uint16_t)(b[4] | (b[5] << 8));
    uint16_t input_voltage_centi  = (uint16_t)(b[6] | (b[7] << 8));
    uint16_t input_current_deci   = (uint16_t)(b[8] | (b[9] << 8));
    uint32_t off_reason = (uint32_t)b[10]
                        | ((uint32_t)b[11] << 8)
                        | ((uint32_t)b[12] << 16)
                        | ((uint32_t)b[13] << 24);

    /* A5-06 (auditoria del 29-nov-2026): con un Orion XS (~1 Hz) las
     * 2 lineas INFO por trama inundaban el anillo de log; ahora VDBG
     * + resumen 1/min. */
    VDBG("=== Orion XS DC/DC ===");
    VDBG("State=%u Err=0x%02X Vin=%.2fV Iin=%.1fA Vout=%.2fV Iout=%.1fA",
         (unsigned)device_state, (unsigned)charger_error,
         input_voltage_centi / 100.0f, input_current_deci / 10.0f,
         output_voltage_centi / 100.0f, output_current_deci / 10.0f);
    if (toca_resumen(&s_log_orion_tick)) {
        ESP_LOGI(TAG, "orion: State=%u Err=0x%02X Vin=%.2fV Iin=%.1fA "
                      "Vout=%.2fV Iout=%.1fA",
                 (unsigned)device_state, (unsigned)charger_error,
                 input_voltage_centi / 100.0f, input_current_deci / 10.0f,
                 output_voltage_centi / 100.0f, output_current_deci / 10.0f);
    }

    if (data_cb) {
        victron_data_t parsed = {
            .type = VICTRON_BLE_RECORD_ORION_XS,
            .product_id = product_id
        };
        /* Centinelas NA (0xFFFF) -> 0 */
        parsed.record.orion.device_state = device_state;
        parsed.record.orion.charger_error = charger_error;
        parsed.record.orion.output_voltage_centi = (output_voltage_centi == 0xFFFF) ? 0 : output_voltage_centi;
        parsed.record.orion.output_current_deci  = (output_current_deci == 0xFFFF) ? 0 : output_current_deci;
        parsed.record.orion.input_voltage_centi  = (input_voltage_centi == 0xFFFF) ? 0 : input_voltage_centi;
        parsed.record.orion.input_current_deci   = (input_current_deci == 0xFFFF) ? 0 : input_current_deci;
        parsed.record.orion.off_reason = off_reason;
        data_cb(&parsed);
    }
}

static int ble_gap_event_handler(struct ble_gap_event *event, void *arg)
{
    if (event->type != BLE_GAP_EVENT_DISC)
        return 0;

    struct ble_hs_adv_fields fields;
    int rc = ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data);
    if (rc != 0) {
        ESP_LOGV(TAG, "Failed to parse advertisement fields, rc=%d", rc);
        return 0;
    }

    /* Diagnostico Orion DC/DC ampliado (2026-05-27): loguear TODO adv que
     * tenga vendorID == Victron (0x02E1), no solo los con MAC en NVS.
     * Asi descubrimos si el Orion llega con MAC distinta o si NINGUN
     * adv Victron mas alla de BMV+Solar llega al host. */
    /* Los contadores viven ahora en s_adv_total/s_adv_victron (arriba), para
     * que el latido de recepcion pueda ver un 0 (10-dic-2026). */
    s_adv_total++;

    /* [CANARY] watermark del stack de la task NimBLE host: aqui corre
     * data_cb = ui_on_panel_data (updates de labels LVGL bajo lock). En ESP-IDF
     * uxTaskGetStackHighWaterMark devuelve los BYTES libres minimos historicos.
     * Medido 2026-07-09: ~628 con stack 4096 (estable, sin runaway) -> subido a
     * 6144. Solo logueamos si aparece un MINIMO NUEVO: mudo mientras este bien,
     * avisa si el margen empeora. */
    if ((s_adv_total & 0x3F) == 0) {   /* comprobar cada 64 adv, sin spam */
        static UBaseType_t s_stack_min = 0xFFFFFFFF;
        UBaseType_t free_min = uxTaskGetStackHighWaterMark(NULL);
        if (free_min < s_stack_min) {
            s_stack_min = free_min;
            ESP_LOGW(TAG, "NimBLE host stack: nuevo minimo %u bytes libres",
                     (unsigned)free_min);
        }
    }

    uint16_t early_vid = (fields.mfg_data_len >= 2 && fields.mfg_data)
        ? (uint16_t)(fields.mfg_data[0] | (fields.mfg_data[1] << 8)) : 0xFFFF;
    bool is_victron = (early_vid == VICTRON_MANUFACTURER_ID);
    bool mac_known  = find_device_config_by_mac(event->disc.addr.val, NULL);

    if (is_victron) s_adv_victron++;
    /* Senso4s (nivel de bombona, sin cifrar) viaja en el mismo escaneo. Se
     * pasa al callback de main/data/senso4s_estado.c; no se descarta aqui
     * aunque no sea Victron. */
    if ((early_vid == 0x09CC || early_vid == 0x0059) && fields.mfg_data_len >= 2) {
        s_adv_senso4s++;
        if (extra_adv_cb) {
            extra_adv_cb(early_vid, fields.mfg_data + 2,
                         (size_t)(fields.mfg_data_len - 2),
                         event->disc.addr.val);
        }
    }

    /* Log cada adv Victron con info enriquecida (addr_type, rssi, product_id
     * si lo podemos leer). Es 16Hz max para Victron en zona pero con 3
     * dispositivos eso son ~3-10 advs/s, manejable. */
    if (is_victron || mac_known) {
        uint16_t pid = 0;
        if (fields.mfg_data_len >= 6) {
            pid = (uint16_t)(fields.mfg_data[4] | (fields.mfg_data[5] << 8));
        }
        /* VDBG (no INFO): 3-10 advs/s pasan por log_capture+UART; solo interesa
         * en depuracion. Se activa con el flag victron_debug_enabled. */
        VDBG("[DIAG] adv MAC=%02X:%02X:%02X:%02X:%02X:%02X "
                      "type=%u rssi=%d mfg_len=%u vid=0x%04X pid=0x%04X %s",
                 event->disc.addr.val[5], event->disc.addr.val[4], event->disc.addr.val[3],
                 event->disc.addr.val[2], event->disc.addr.val[1], event->disc.addr.val[0],
                 (unsigned)event->disc.addr.type,
                 (int)event->disc.rssi,
                 (unsigned)fields.mfg_data_len,
                 early_vid, pid,
                 mac_known ? "[NVS]" : "[unk]");
    }

    /* Cada 200 advs totales, logue stats globales para ver volumen del scan.
     * INFO y no DEBUG (10-dic-2026): con CONFIG_LOG_MAXIMUM_LEVEL=3
     * (sdkconfig:2178) ESP_LOGD se compila FUERA, asi que esta linea no salia
     * nunca y no habia forma de ver si el C6 entregaba anuncios. */
    if ((s_adv_total % 200) == 0) {
        uint32_t total = s_adv_total;
        uint32_t victron = s_adv_victron;
        ESP_LOGI(TAG, "[STATS] adv total=%lu, victron=%lu (%.1f%%), senso4s=%lu",
                 (unsigned long)total, (unsigned long)victron,
                 total ? 100.0 * victron / total : 0.0,
                 (unsigned long)s_adv_senso4s);
    }

    if (fields.mfg_data_len < offsetof(victronManufacturerData, victronEncryptedData) + 1)
        return 0;

    victronManufacturerData *mdata = (void*)fields.mfg_data;
    if (mdata->vendorID != VICTRON_MANUFACTURER_ID)
        return 0;

    if (mdata->manufacturer_record_type != VICTRON_MANUFACTURER_RECORD_PRODUCT_ADVERTISEMENT) {
        VDBG("Skipping manufacturer record type 0x%02X",
             (unsigned)mdata->manufacturer_record_type);
        return 0;
    }

    uint16_t product_id = mdata->product_id;
    const char *product_name = victron_product_name(product_id);
    if (victron_debug_enabled) {
        if (product_name) {
            ESP_LOGI(TAG, "Product ID: 0x%04X (%s)", product_id, product_name);
        } else {
            ESP_LOGI(TAG, "Product ID: 0x%04X (unknown)", product_id);
        }
    }

    // Look up device configuration by MAC address (copia local, no puntero
    // al array compartido -- ver el comentario de find_device_config_by_mac)
    victron_device_config_t device_config_copy;
    bool device_found = find_device_config_by_mac(event->disc.addr.val, &device_config_copy);
    const uint8_t* device_aes_key = NULL;

    if (device_found) {
        device_aes_key = device_config_copy.aes_key;
        VDBG("Using device-specific AES key for %s (MAC: %s)",
             device_config_copy.device_name, device_config_copy.mac_address);
    } else {
        // Fallback to legacy single key for backward compatibility
        device_aes_key = legacy_aes_key;
        if (device_count > 0) {
            VDBG("Device not found in %d configured devices, using legacy key", device_count);
        } else {
            VDBG("No devices configured, using legacy AES key");
        }
    }

    // Verbose packet log
    VDBG("=== Victron BLE Packet Received ===");
    VDBG("MAC: %02X:%02X:%02X:%02X:%02X:%02X",
         event->disc.addr.val[5], event->disc.addr.val[4],
         event->disc.addr.val[3], event->disc.addr.val[2],
         event->disc.addr.val[1], event->disc.addr.val[0]);
    VDBG("Vendor ID: 0x%04X, Record: 0x%02X (%s)",
         mdata->vendorID, mdata->victronRecordType,
         get_device_type_name(mdata->victronRecordType));
    VDBG("Nonce: 0x%04X, KeyMatch: 0x%02X (device_key[0]=0x%02X)",
         mdata->nonceDataCounter, mdata->encryptKeyMatch, device_aes_key[0]);
    if (victron_debug_enabled)
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, fields.mfg_data, fields.mfg_data_len, ESP_LOG_INFO);

    // Check if we should ignore unknown devices
    if (!device_found && device_count > 0) {
        // If we have configured devices, ignore packets from unknown MACs
        // Bajado a LOGD: en operacion normal cada advertisement de un Victron
        // ajeno (device_count>0) disparaba este WARN en el hot path NimBLE.
        ESP_LOGD(TAG, "MAC desconocida %02X:%02X:%02X:%02X:%02X:%02X NO en NVS - descartado",
                 event->disc.addr.val[5], event->disc.addr.val[4], event->disc.addr.val[3],
                 event->disc.addr.val[2], event->disc.addr.val[1], event->disc.addr.val[0]);
        return 0;
    }

    if (mdata->encryptKeyMatch != device_aes_key[0]) {
        ESP_LOGW(TAG, "Key mismatch! Device key[0]=0x%02X, ours=0x%02X - skipping decrypt",
                 mdata->encryptKeyMatch, device_aes_key[0]);
        return 0;
    }

    int encr_size = fields.mfg_data_len - offsetof(victronManufacturerData, victronEncryptedData);
    /* CRITICO: el bound debe ser el tamano real del buffer input/output
     * (VICTRON_ENCRYPTED_DATA_MAX_SIZE = 32), porque luego
     * memcpy(input, ..., encr_size) escribe en stack. */
    if (encr_size <= 0 || encr_size > VICTRON_ENCRYPTED_DATA_MAX_SIZE) {
        ESP_LOGW(TAG, "Invalid encrypted data size: %d", encr_size);
        return 0;
    }

    uint8_t input[VICTRON_ENCRYPTED_DATA_MAX_SIZE] = {0};
    uint8_t output[VICTRON_ENCRYPTED_DATA_MAX_SIZE] = {0};
    memcpy(input, mdata->victronEncryptedData, encr_size);

    if (victron_debug_enabled) {
        ESP_LOGI(TAG, "Encrypted payload:");
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, input, encr_size, ESP_LOG_INFO);
    }

    /* ---------------- AES CTR Decrypt ---------------- */
    esp_aes_context ctx;
    esp_aes_init(&ctx);
    if (esp_aes_setkey(&ctx, device_aes_key, 128)) {
        ESP_LOGE(TAG, "AES setkey failed");
        esp_aes_free(&ctx);
        return 0;
    }

    // Only first 2 bytes used for Victron nonce; rest = zero
    uint16_t nonce = mdata->nonceDataCounter;
    uint8_t ctr_blk[16] = { (uint8_t)(nonce & 0xFF), (uint8_t)(nonce >> 8) };
    uint8_t stream_block[16] = {0};
    size_t offset = 0;

    rc = esp_aes_crypt_ctr(&ctx, encr_size, &offset, ctr_blk, stream_block, input, output);
    esp_aes_free(&ctx);
    if (rc) {
        ESP_LOGE(TAG, "AES CTR decrypt failed, rc=%d", rc);
        return 0;
    }

    if (victron_debug_enabled) {
        ESP_LOGI(TAG, "Decrypted payload (nonce=0x%04X):", nonce);
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, output, encr_size, ESP_LOG_INFO);
    }

    ui_set_ble_mac(event->disc.addr.val);
    const victron_record_type_t rec_type = (victron_record_type_t)mdata->victronRecordType;

    /* ---------------- Record Parsing ---------------- */
    switch (rec_type) {
        case VICTRON_BLE_RECORD_SOLAR_CHARGER:
            ble_procesa_solar(output, encr_size, product_id);
            break;

        case VICTRON_BLE_RECORD_BATTERY_MONITOR:
            ble_procesa_bmv(output, encr_size, product_id);
            break;

        case VICTRON_BLE_RECORD_INVERTER:
            ble_procesa_inversor(output, encr_size, product_id);
            break;

        case VICTRON_BLE_RECORD_DCDC_CONVERTER:
            ble_procesa_dcdc(output, encr_size, product_id);
            break;

        case VICTRON_BLE_RECORD_SMART_LITHIUM:
            ble_procesa_litio(output, encr_size, product_id);
            break;

        case VICTRON_BLE_RECORD_ORION_XS:
            ble_procesa_orion(output, encr_size, product_id);
            break;

        default:
            ESP_LOGW(TAG, "Unsupported record type 0x%02X (%s)",
                     rec_type, get_device_type_name(rec_type));
            break;
    }

    return 0;
}

/* Arranca el BLE en su propia tarea (09-dic-2026).
 *
 * victron_ble_init() habla con la radio por RPC (encender el controlador BT del
 * C6) y ese RPC puede tardar segundos o quedarse en el timeout de 5 s. Llamado
 * desde app_main eso revienta el watchdog: paso en el banco con el host 3.x y
 * una radio 2.x, que no entiende el mensaje. En su tarea, un fallo de la radio
 * es un aviso y la pantalla arranca igual. */
static void victron_ble_task(void *arg)
{
    (void)arg;
    victron_ble_init();
    vTaskDelete(NULL);
}

void victron_ble_task_arrancar(void)
{
    if (xTaskCreate(victron_ble_task, "victron_ble", 8192, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no he podido crear la tarea del BLE: se queda sin Victron");
    }
}

bool victron_ble_escaneando(void)
{
    return atomic_load(&s_sync_hecho);
}
