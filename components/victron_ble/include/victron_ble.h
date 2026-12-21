// victron_ble.h
#ifndef VICTRON_BLE_H
#define VICTRON_BLE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "victron_records.h"

#ifdef __cplusplus
extern "C" {
#endif

// -----------------------------------------------------------------------------
// Unified Victron BLE data container
// -----------------------------------------------------------------------------

typedef struct {
    victron_record_type_t type;  // record type (e.g., SOLAR_CHARGER, BATTERY_MONITOR)
    uint16_t              product_id; // Victron product identifier
    victron_record_t      record; // parsed record data (union of all device types)
} victron_data_t;

// -----------------------------------------------------------------------------
// Public interface
// -----------------------------------------------------------------------------

// Called by BLE layer when a valid frame is received (UI can override this)
extern void ui_set_ble_mac(const uint8_t *mac);

// Callback for receiving new Victron data frames
typedef void (*victron_data_cb_t)(const victron_data_t *data);

// Initialize BLE scanning and decryption for Victron Smart devices
void victron_ble_init(void);

/* Arranca victron_ble_init() en su propia tarea (no bloquea app_main). */
void victron_ble_task_arrancar(void);

/* true si NimBLE sincronizo y el escaneo esta pedido: el BLE esta "OK".
 * La pantalla lo usa para el color del icono (verde = OK, azul = recibiendo). */
bool victron_ble_escaneando(void);

// Register a callback to receive decoded Victron BLE data
void victron_ble_register_callback(victron_data_cb_t cb);

/* Anuncios que NO son Victron pero comparten el escaneo (hoy: Senso4s, company
 * ID 0x09CC/0x0059). [data] son los bytes DESPUES del company ID y [addr] la
 * direccion del anunciante tal como la entrega NimBLE. Se llama en la tarea
 * NimBLE: el callback debe ser corto y no tocar LVGL. */
typedef void (*victron_ble_extra_adv_cb_t)(uint16_t company_id,
                                           const uint8_t *data, size_t len,
                                           const uint8_t addr[6]);
void victron_ble_register_extra_adv_cb(victron_ble_extra_adv_cb_t cb);

// Reload device configuration from storage (call after updating device settings)
void victron_ble_reload_device_config(void);

// Enciende o PARA el escaneo BLE. Se para mientras la P4 sirve un firmware a la
// cabina: el C6 lleva a la vez el Wi-Fi y el BLE, y escaneando sin parar el TCP
// de la OTA se cae a unos cientos de bytes por segundo (27-nov-2026). Es
// asincrono: se pide y lo aplica la tarea de NimBLE.
//
// A5-08 (auditoria del 29-nov-2026): las peticiones se CUENTAN, no se pisan.
// Cada escanear(false) suma una pausa (una descarga en curso) y cada
// escanear(true) resta una; el escaneo solo se reanuda de verdad cuando el
// contador vuelve a 0. Con dos OTAs simultaneas, la primera que acabe ya no
// enciende el escaneo debajo de la segunda. Los false/true van por pares
// (una OTA = una pausa); un true de mas sin pausa pendiente es inocuo.
void victron_ble_escanear(bool activar);

#ifdef __cplusplus
}
#endif

#endif // VICTRON_BLE_H
