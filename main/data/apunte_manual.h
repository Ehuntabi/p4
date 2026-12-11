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

/* Apunta el apunte en /sdcard/vehiculo (CSV) y en la NVS, que es el mismo doble
 * camino que hace el apunte de la cabina. Devuelve:
 *   ESP_OK                 -> esta en los dos sitios (200)
 *   ESP_ERR_INVALID_ARG    -> los datos no valen (400): lo normal es que el que
 *                             llama ya los haya validado (ver apunte_campos.h)
 *   ESP_ERR_INVALID_STATE  -> ya hay un apunte con esa fecha en la tarjeta, o se
 *                             borro a mano (lapida), o el cambio no cabe en el
 *                             anillo de la NVS (409). NO se ha escrito nada.
 *   ESP_FAIL               -> la tarjeta no quiso (507). NO se ha escrito nada.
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
