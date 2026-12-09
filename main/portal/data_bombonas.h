#pragma once
/* /data/bombonas.csv — el historial de bombonas en un solo fichero (09-dic-2026).
 *
 * Hasta hoy las dos mitades estaban separadas y ninguna se podia descargar:
 *   - los CAMBIOS de bombona, que viven en NVS (namespace "bombonas") y son los
 *     que dicen cuanto dura cada una;
 *   - las COMPRAS, que apunta el cuaderno de la cabina en
 *     /sdcard/vehiculo/bombonas.csv.
 * Este endpoint las junta, ordenadas por fecha, para que se pueda mirar de un
 * tiron cuando se cambio cada bombona y cuanto duro. */

#include "esp_http_server.h"

esp_err_t handle_data_bombonas_csv(httpd_req_t *req);
