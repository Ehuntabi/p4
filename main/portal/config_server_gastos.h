/* config_server_gastos.h — GET /api/gastos (gastos por mes y categoria). */
#pragma once
#include "esp_http_server.h"

/* Suma los CSV de la tarjeta (viajes + historial del vehiculo) y contesta un
 * JSON con un objeto por mes. Basic Auth del PORTAL. */
esp_err_t handle_api_gastos(httpd_req_t *req);
