/* config_server_apunte.h — apuntar a mano un repostaje / una bombona desde el
 * portal web (11-dic-2026). Ver la cabecera de config_server_apunte.c. */
#pragma once
#include "esp_http_server.h"

/* GET /api/apunte/manual — la pagina con el formulario (movil). Va en el
 * servidor PESADO (8081): ver PORTAL_HEAVY_BASE. */
esp_err_t handle_api_apunte_manual_get(httpd_req_t *req);

/* POST /api/apunte/manual — el apunte. Acepta JSON (curl, la app) y formulario
 * normal (la pagina, sin JavaScript). Mismo puerto y misma clave. */
esp_err_t handle_api_apunte_manual_post(httpd_req_t *req);
