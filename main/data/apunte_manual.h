#pragma once
/* apunte_manual.h — apuntar a mano un repostaje o una bombona (11-dic-2026).
 *
 * Este vocabulario lo comparten las TRES puertas que tiene un apunte manual:
 *   - el portal de la P4 (POST /api/apunte/manual y el formulario HTML),
 *   - la pantalla de la P4 (Ajustes -> Autocaravana -> Historico -> Anadir),
 *   - y el fichero historicos.json que viaja en la tarjeta.
 * Los tres nombres ("repostaje", "bombona_compra", "bombona_cambio") son los
 * mismos que se escriben en los CSV y en la NVS: un solo vocabulario en todo el
 * proyecto (ver data/historicos_borrados.h).
 *
 * Vive aparte de config_server_viaje.h (que es donde esta la implementacion)
 * para que la UI de la pantalla pueda incluirlo sin arrastrar el httpd. */

#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APUNTE_MANUAL_REPOSTAJE = 0,
    APUNTE_MANUAL_BOMBONA_COMPRA,
    APUNTE_MANUAL_BOMBONA_CAMBIO,
} apunte_manual_tipo_t;

typedef struct {
    uint32_t epoch;      /* hora LOCAL del apunte, la misma que lleva el CSV */
    double   importe;    /* repostaje */
    double   litros;     /* repostaje; 0 = no se anoto */
    double   km;         /* repostaje; 0 = no se sabe el cuentakilometros */
    double   precio;     /* bombona_compra */
    unsigned cuantas;    /* bombona_compra (1..99) */
    char     moneda[8];  /* "EUR"...; vacia = no se anota */
} apunte_manual_datos_t;

/* Apunta el apunte en la NVS (que es la fuente de verdad y NO necesita tarjeta)
 * y, si se puede, en /sdcard/vehiculo (CSV + diario), que es la copia que viaja.
 * Desde la v5.72 la NVS va PRIMERO a proposito: con la tarjeta en error el
 * apunte no puede perderse. Devuelve:
 *   ESP_OK                 -> esta en la NVS (200). Si 'motivo' vuelve con
 *                             texto, la TARJETA no lo ha cogido (aviso: la
 *                             copia del CSV se hara cuando funcione).
 *   ESP_ERR_INVALID_ARG    -> los datos no valen (400): lo normal es que el que
 *                             llama ya los haya validado (ver apunte_campos.h)
 *   ESP_ERR_INVALID_STATE  -> ya hay un apunte con esa fecha, o se borro a mano
 *                             (lapida), o el cambio no cabe en el anillo (409).
 *                             NO se ha escrito nada.
 *   ESP_FAIL               -> ni la NVS ni la tarjeta (507): no hay nada
 *                             guardado.
 * El motivo, ya en castellano para el usuario, se deja en 'motivo'.
 *
 * Hace I/O de tarjeta (hasta 3 s esperando el cerrojo): NO llamarla desde la
 * tarea de LVGL con el cerrojo tomado. La pantalla de la P4 la llama desde una
 * tarea propia y pinta el resultado al volver. */
esp_err_t apunte_manual_guardar(apunte_manual_tipo_t tipo,
                                const apunte_manual_datos_t *d,
                                char *motivo, size_t n);

#ifdef __cplusplus
}
#endif
