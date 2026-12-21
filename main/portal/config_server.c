/* config_server.c — portal HTTP: handlers, registro de URIs y ciclo de vida
 * del httpd/DNS. El ciclo de vida del AP Wi-Fi (radio, timers de auto-off,
 * cola de trabajos) vive en config_server_ap.c desde 2026-08-14; este fichero
 * expone cfg_http_stop()/cfg_dns_stop() via config_server_internal.h para que
 * ese ciclo de vida pueda parar el portal sin tocar s_httpd/s_dns
 * directamente. */
#include "config_server.h"
#include "config_server_internal.h"
#include "charts_svg.h"
#include "data_export_tar.h"
#include "config_server_vigilancia.h"
#include "config_server_viaje.h"
#include "config_server_apunte.h"   /* apuntar a mano (portal, 11-dic-2026) */
#include "data_bombonas.h"          /* /data/bombonas.csv (11-dic-2026) */
#include "config_server_auth.h"
#include "config_server_gastos.h"
#include "contrato_app.h"   /* /ausente: los campos que lee la app, probados en el CI */
#include "config_storage.h"
#include "victron_ble.h"
#include "data/dashboard_state.h"
#include "data/termo_media.h"
#include "data/bombonas.h"        /* los historicos que viajan en la SD (10-dic-2026) */
#include "data/historicos_sd.h"
#include "data/repostajes.h"
#include "esp_spiffs.h"
#include "ota_update.h"
#include "ota_pantalla.h"   /* OTA de las cabinas 5" y 3,5" (ver ota_pantalla.c) */
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_http_server.h"
#include "camera.h"
#include "mbedtls/base64.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>   /* strcasecmp: casar la MAC al poner el nombre opcional de /save */
#include <stdlib.h>
#include <dirent.h>
#include <ctype.h>
#include "esp_netif_ip_addr.h"  /* esp_ip4_addr_t, la necesita dns_server.h */
#include "dns_server.h"
#include "lvgl.h"
#include "rtc_rx8025t.h"
#include "ui.h"
#include "ui/vigilancia/ausente_mode.h"   /* salida de emergencia del modo ausente por HTTP */
#include "ne185/ne185.h"       /* control de luces/bomba (POST /control) */
#include "frigo.h"             /* control del ventilador (POST /control) */
#include "alarma_estado.h"     /* POST /api/alarma: la orden de silencio de la cabina */
#include "net/mini_proto.h"    /* MINI_ALARM_*, el bitmask que manda la cabina */
#include "cJSON.h"             /* POST /api/alarma */
#include "esp_bsp.h"           /* bsp_display_lock/unlock para tocar LVGL desde httpd */
#include "screenshot.h"        /* screenshot_take_bmp para /captura?n=<i> */
#include "perf.h"              /* perf_json para /api/perf */
#include "esp_heap_caps.h"     /* heap_caps_free del BMP servido */
#include <sys/time.h>
#include <time.h>
#include "lwip/sockets.h"       /* setsockopt: espera acotada del POST /settime (A7-03) */
#include "datalogger.h"
#include "battery_history.h"
#include <sys/stat.h>


static const char *TAG = "cfg_srv";

/* ── UN ARRANQUE A LA VEZ (11-dic-2026) ──────────────────────────────────────
 *
 * config_server_start() la llaman DOS sitios que caen casi a la vez al
 * arrancar: main.c (despues de wifi_ap_init) y la tarea del ciclo del AP
 * (CFG_JOB_START, cuando el AP queda verificado). El "idempotente" de abajo no
 * basta: las dos comprobaban s_httpd ANTES de que la primera lo pusiera, asi
 * que las dos montaban SPIFFS y las dos llamaban a httpd_start. La segunda se
 * comia un "httpd_server_init: error in listen (112)" (EADDRINUSE) en CADA
 * arranque: ruido en el log y, si el orden caia al reves, un arranque a medias.
 *
 * Esto NO es un cerrojo para esperar: la segunda llamada se va y deja que lo
 * haga la primera (que es lo mismo que pretendia). Si esa primera falla, el
 * rearme del portal (PORTAL_REARME_MIN_MS) lo reintenta. */
static portMUX_TYPE s_start_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_arrAncando = false;

static httpd_handle_t s_httpd = NULL;
static httpd_handle_t s_httpd_heavy = NULL;   /* .tar/OTA/vigilancia, ver PORTAL_HEAVY_BASE */
/* Tope para no reintentar el servidor pesado en bucle (ver config_server_start). */
#define PORTAL_REARME_MIN_MS  30000
static int64_t s_ultimo_rearme_ms = 0;
static dns_server_handle_t s_dns = NULL;

/* ── ¿HAY ALGUIEN DENTRO DEL PORTAL? (23-nov-2026) ────────────────────────
 *
 * El icono de Wi-Fi de la barra ya decia "red encendida / portal arriba", pero
 * no si hay alguien USANDOLO. Con esto el icono se pone azul mientras hay un
 * cliente mirando el portal (la app del movil sondeando /api/state a 1 Hz, o
 * una pestaña del navegador) y vuelve a verde 20 s despues de la ultima
 * peticion. Sirve para lo de siempre: saber si el movil esta dentro sin
 * sacarlo del bolsillo, y distinguir "la red va" de "alguien esta entrando".
 *
 * QUE NO CUENTA COMO CLIENTE: lo que mandan las cabinas solas (los apuntes del
 * viaje, callar alarmas y la comprobacion de firmware de las pantallas). Si
 * contaran, el icono estaria azul para siempre con el vehiculo parado: la
 * cabina pregunta por la version nueva cada 60 s.
 *
 * DE DONDE SE MIRA: del propio auth, que es el unico sitio por el que pasa TODO
 * lo que pide credenciales (los tres macros de config_server_internal.h). Asi
 * no hay que acordarse de marcar nada en cada handler nuevo. */
#define PORTAL_CLIENTE_VENTANA_US  (20LL * 1000 * 1000)
/* NO volatile a secas: es un int64 que escriben las DOS tareas httpd y lee la
 * de LVGL; en RV32 una lectura a medias da un valor arbitrario (auditoria del
 * 25-nov-2026, H-49). Se protege con el spinlock de abajo, como ya se hizo en
 * udp_latido.c. */
static int64_t s_portal_cliente_us;
static portMUX_TYPE s_mux_portal_us = portMUX_INITIALIZER_UNLOCKED;

/* ── INICIO BLOQUE PRUEBA portal_uri_es_de_maquina ─────────────────────────
 * Funcion PURA (sin ESP-IDF) a proposito: el test de host la compila tal cual
 * (test/portal_actividad.sh) para que la lista de "lo que no es un cliente" no
 * se rompa al anadir un canal nuevo. */
bool portal_uri_es_de_maquina(const char *uri)
{
    if (uri == NULL || uri[0] == '\0') return true;
    static const char *const prefijos[] = {
        "/api/viaje",       /* los apuntes del cuaderno (cabina) */
        "/api/alarma",      /* callar la alarma (cabina) */
        "/api/pantalla/",   /* comprobacion y descarga de firmware (cabina) */
        "/api/estado/",     /* estado que piden las cabinas */
    };
    for (size_t i = 0; i < sizeof(prefijos) / sizeof(prefijos[0]); i++) {
        size_t n = strlen(prefijos[i]);
        if (strncmp(uri, prefijos[i], n) == 0) return true;
    }
    return false;
}
/* ── FIN BLOQUE PRUEBA portal_uri_es_de_maquina ──────────────────────────── */

void portal_actividad(httpd_req_t *req)
{
    if (req == NULL) return;
    if (portal_uri_es_de_maquina(req->uri)) return;
    /* CON CERROJO (H-49): lo escriben las dos tareas httpd y lo lee la de LVGL. */
    portENTER_CRITICAL(&s_mux_portal_us);
    s_portal_cliente_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_mux_portal_us);
}

bool portal_hay_cliente(void)
{
    int64_t t;
    portENTER_CRITICAL(&s_mux_portal_us);
    t = s_portal_cliente_us;
    portEXIT_CRITICAL(&s_mux_portal_us);
    if (t == 0) return false;
    return (esp_timer_get_time() - t) < PORTAL_CLIENTE_VENTANA_US;
}

bool config_server_is_running(void)
{
    /* "Estoy arriba" = los DOS (revision independiente del 02-nov-2026). Antes
     * solo miraba el ligero del puerto 80, asi que si el PESADO (8081: /ota,
     * .tar, /pantallas) no llegaba a arrancar, todo el mundo lo daba por bueno y
     * nadie volvia a intentarlo. */
    return s_httpd != NULL && s_httpd_heavy != NULL;
}

/* Para el HTTP dejando el AP en pie. La llama tambien el ciclo de vida del AP
 * (config_server_ap.c) via config_server_internal.h. */
void cfg_http_stop(void)
{
    if (s_httpd_heavy) {
        httpd_handle_t hh = s_httpd_heavy;
        s_httpd_heavy = NULL;
        httpd_stop(hh);
    }
    if (!s_httpd) return;
    httpd_handle_t h = s_httpd;
    s_httpd = NULL;
    httpd_stop(h);      /* bloqueante */
}

/* Para el DNS del captive portal. Mismo motivo que cfg_http_stop: lo pide el
 * ciclo de vida del AP al apagar el Wi-Fi en caliente. */
void cfg_dns_stop(void)
{
    if (!s_dns) return;
    stop_dns_server(s_dns);
    s_dns = NULL;
}

/* Y para arrancarlo otra vez (05-nov-2026). Lo usaba el ciclo de vida del AP
 * cuando el reaplicado en caliente fallaba; desde A7-04 (auditoria del
 * 29-nov-2026) ese camino ya NO vuelve a levantar el portal sobre un AP sin
 * garantias, y se quedo sin llamadores: R-06 de la verificacion del 29-nov la
 * borra (el DNS se arranca de verdad en config_server_start(), mas abajo, y
 * tambien se rehace por ahi cuando el portal se rearma). */

/* Envoltorios de la actualizacion por Wi-Fi: exigen contrasena y delegan en
 * ota_update.c. Nivel ESTRICTO: escribe el firmware entero. */
static esp_err_t handle_ota_page(httpd_req_t *req) {
    REQUIRE_AUTH_STRICT(req);
    return ota_update_page(req);
}
static esp_err_t handle_ota_post(httpd_req_t *req) {
    REQUIRE_AUTH_STRICT(req);
    return ota_update_receive(req);
}


/* Salida de EMERGENCIA del modo ausente por HTTP (GET /ausente?off): por si el
 * tactil no responde y no se puede hacer el gesto de los 4 toques -> evita quedar
 * con la pantalla negra hasta un corte fisico. Toma lvgl_port_lock porque
 * ausente_request toca LVGL y aqui estamos en la tarea httpd, no en la de LVGL. */
static esp_err_t handle_ausente(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    char q[24] = {0};
    httpd_req_get_url_query_str(req, q, sizeof(q));
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    /* Estricto a proposito: "?on=0" NO arma el modo. Antes bastaba con que
     * empezara por "on", asi que ?on=0 encendia la vigilancia (resto del
     * hallazgo 2.H4 de la auditoria del 15-sep-2026). */
    const bool on  = (strcmp(q, "on")  == 0) || (strcmp(q, "on=1")  == 0);
    const bool off = (strcmp(q, "off") == 0) || (strcmp(q, "off=1") == 0);
    if (q[0] && !on && !off) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "uso: /ausente, /ausente?on, /ausente?off");
        return ESP_OK;
    }
    /* GET /ausente sin argumentos = CONSULTA del estado, en JSON. Lo pide la
     * pantalla "Camara" de la app para saber si la vigilancia esta puesta: hasta
     * ahora el firmware no lo decia por HTTP y la app lo suponia. */
    if (!on && !off) {
        httpd_resp_set_type(req, "application/json");
        /* Se incluye el motivo del ultimo rechazo: si no, la app solo puede
         * decir "apagado" y el usuario no sabe POR QUE no se puede poner (sin
         * SD, camara que no responde...). */
        const char *r = ausente_rechazo_razon();
        const bool  activo = ausente_is_active();
        /* Y si esta armado, la salud AHORA MISMO: ese motivo solo habla del
         * ultimo intento de armar, asi que si la SD se suelta o la camara se
         * muere despues, el estado seguia diciendo "vigilando" mientras no se
         * guardaba nada (auditoria del 27-sep-2026). */
        const char *salud = "";
        if (camera_corrupta()) {
            /* Enlace de la camara devolviendo ruido: se recupera por software
             * (reset del sensor por I2C); si no cede, hay que cortar la corriente
             * (ver camera.c). */
            salud = "la camara devuelve imagen corrupta: intentando recuperarla";
        } else if (camera_roja()) {
            /* Recuperado el sensor pero el AWB del ISP se ha ido: la imagen sale
             * roja y solo lo arregla reiniciar la placa, que lo hace solo. */
            salud = "la camara da imagen roja (balance de blancos): reiniciando para rearmarla";
        } else if (activo) {
            if (!datalogger_sd_montada())
                salud = "la tarjeta SD ya no esta: no se estan guardando las fotos";
            else if (!camera_ready())
                salud = "la camara no responde: no se esta grabando nada";
        }
        const char *aviso = ausente_aviso_reinicio();
        /* El JSON lo construye contrato_app.c, que se prueba sin placa en el CI
         * (job contrato_app): los campos que lee la app estan comprobados ahi. */
        char js[640];   /* margen: el peor caso son ~540 */
        ausente_json(js, sizeof(js), activo, r ? r : "", salud, aviso ? aviso : "",
                     camera_vig_sesion_fotos(), camera_vig_rotando());
        httpd_resp_sendstr(req, js);
        return ESP_OK;
    }
    if (on || off) {
        bool done = false, accepted = false;
        if (bsp_display_lock(300)) {
            /* via_http=true: el cartel de la cuenta atras no puede decir "apaga
             * el interruptor" a quien lo activo desde la app (hallazgo 1.I6). */
            accepted = ausente_request_ex(on, true);
            bsp_display_unlock();
            done = true;
        }
        /* El rechazo distingue "sin SD" de "camara no responde" via
         * ausente_rechazo_razon() (ver ausente_mode.c). */
        char msg[256];
        if (!done) {
            /* 503: no pude ni intentarlo (lock de pantalla) */
            httpd_resp_set_status(req, "503 Service Unavailable");
            snprintf(msg, sizeof(msg), "No pude tomar el lock de pantalla, reintenta");
        } else if (on && !accepted) {
            /* 409: lo pedido no se puede en el estado actual (sin SD, camara
             * que no responde...). ANTES se contestaba 200 con el motivo en el
             * cuerpo, asi que la app ponia el interruptor en ON y parecia que
             * no pasaba nada: el usuario lo vio el 28-sep-2026 ("me ha parecido
             * que no hacia nada"). */
            httpd_resp_set_status(req, "409 Conflict");
            const char *r = ausente_rechazo_razon();
            snprintf(msg, sizeof(msg), "Rechazado: %s", r ? r : "motivo desconocido");
        } else if (on) {
            snprintf(msg, sizeof(msg), "Modo ausente/vigilancia activado");
        } else {
            snprintf(msg, sizeof(msg), "Modo ausente desactivado");
        }
        httpd_resp_sendstr(req, msg);
    } else {
        httpd_resp_sendstr(req, "Usa /ausente?on para activar vigilancia, /ausente?off para salir.");
    }
    return ESP_OK;
}

/* POST /control: control de cargas para la app. body urlencoded:
 *   dev=luz_int|luz_ext|bomba   -> toggle via NE185 (ne185_send_cmd 'i'/'o'/'p')
 *   dev=fan&mode=auto|off|50|100 -> modo del ventilador del frigo (frigo_set_mode)
 * Solo red, no toca DSI. */
static esp_err_t handle_control(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    char body[80] = {0};
    int total = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    /* Bucle acotado: tope de esperas SEGUIDAS y plazo total, como en /save y
     * /api/viaje. Sin esto, un cliente que anuncia Content-Length y luego se
     * calla (o que va goteando un byte por debajo del timeout) deja girando la
     * UNICA tarea del httpd y el portal se queda mudo hasta reiniciar.
     * Auditoria del 23-sep-2026. */
    const int MAX_ESPERAS = 4;
    const int64_t plazo_us = 60LL * 1000000LL;
    const int64_t t0_us = esp_timer_get_time();
    int esperas = 0, got = 0;
    while (got < total) {
        if (esp_timer_get_time() - t0_us > plazo_us) {
            ESP_LOGE(TAG, "/control: plazo agotado con %d/%d bytes, se corta", got, total);
            return ESP_FAIL;
        }
        int r = httpd_req_recv(req, body + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++esperas <= MAX_ESPERAS) continue;
        if (r <= 0) break;
        esperas = 0;
        got += r;
    }
    body[got] = 0;

    /* Aceptar dev/mode tanto en el BODY (form-encoded) como en el QUERY string,
     * para que cualquier cliente funcione (la app Android los envia en el body,
     * pero otros clientes/curl pueden usar el query). */
    char query[80] = {0};
    httpd_req_get_url_query_str(req, query, sizeof query);
    char params[164];
    snprintf(params, sizeof params, "%s&%s", body, query);

    httpd_resp_set_type(req, "text/plain; charset=utf-8");

    if      (strstr(params, "dev=luz_int")) { ne185_send_cmd('i'); httpd_resp_sendstr(req, "ok luz_int"); }
    else if (strstr(params,"dev=luz_ext")) { ne185_send_cmd('o'); httpd_resp_sendstr(req, "ok luz_ext"); }
    else if (strstr(params,"dev=bomba"))   { ne185_send_cmd('p'); httpd_resp_sendstr(req, "ok bomba"); }
    else if (strstr(params,"dev=fan")) {
        frigo_mode_t m = FRIGO_MODE_AUTO;
        if      (strstr(params, "mode=off")) m = FRIGO_MODE_OFF;
        else if (strstr(params,"mode=50"))   m = FRIGO_MODE_50;
        else if (strstr(params,"mode=100"))  m = FRIGO_MODE_100;
        else if (strstr(params,"mode=auto")) m = FRIGO_MODE_AUTO;
        frigo_set_mode(m);
        httpd_resp_sendstr(req, "ok fan");
    } else if (strstr(params, "dev=termo")) {
        /* Nivel del termostato del frigo (0..4), apuntado a mano desde la app:
         * el termostato es mecanico y sus LEDs no llegan a la P4. Se guarda en
         * la NVS y el CSV del frigo lo escribe en cada muestra. */
        const char *p = strstr(params, "nivel=");
        const int nivel = p ? atoi(p + 6) : -1;
        if (nivel >= 0 && nivel <= FRIGO_TERMO_MAX) {
            if (frigo_termo_set((uint8_t)nivel) == ESP_OK) {
                httpd_resp_sendstr(req, "ok termo");
            } else {
                httpd_resp_set_status(req, "500 Internal Server Error");
                httpd_resp_sendstr(req, "no se pudo guardar el termostato");
            }
        } else {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "nivel? (0..4)");
        }
    } else if (strstr(params, "dev=sol")) {
        /* Prueba de la SALIDA DE EXCEDENTE SOLAR sin sol (12-nov-2026).
         * El modo automatico pide SoC >= 80 % y 80 W de panel 60 s seguidos,
         * que en casa no se puede simular. Esto fuerza el rele 10 min como
         * maximo y luego vuelve solo al automatico. No acumula minutos de sol
         * del dia. Uso: /control?dev=sol&mode=on | off | auto */
        if      (strstr(params, "mode=on"))   frigo_solar_forzar(1);
        else if (strstr(params, "mode=off"))  frigo_solar_forzar(0);
        else                                  frigo_solar_forzar(-1);
        httpd_resp_sendstr(req, "ok sol");
    } else {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "dev? (luz_int|luz_ext|bomba|fan|sol|termo)");
    }
    return ESP_OK;
}

/* POST /api/alarma — la orden de silencio que manda la pantalla de cabina.
 *
 * POR QUE EXISTE (14-sep-2026): el pitido lo hace esta P4 (lleva el codec y el
 * amplificador) y la cabina 3,5" no tiene altavoz, asi que en marcha habia que
 * ir hasta atras para callar una alarma. Con esto se calla desde el asiento del
 * conductor. Lo que se corta es SOLO el sonido: el parpadeo, el aviso y la
 * senal de la cabina siguen (decision del usuario, 13-sep-2026).
 *
 * POR QUE HTTP Y NO UDP: la telemetria va por UDP broadcast (una perdida no
 * importa, al segundo siguiente llega otra), pero esto es una ORDEN: si se
 * pierde, la alarma se queda pitando y el que la ha silenciado no lo sabe. Por
 * TCP se sabe con certeza que llego, y de paso reutiliza el mismo camino que ya
 * usan los apuntes del cuaderno de viaje (POST /api/viaje). Ver net/p4_api.c de
 * la 35cabina.
 *
 * Cuerpo: {"alarmas":N} con el bitmask MINI_ALARM_* (main/net/mini_proto.h) de
 * la alarma que se quiere callar. Lo manda la cabina con el byte que acaba de
 * recibir en la telemetria, de modo que silencia la que ella ve en pantalla.
 *
 * SI pide autenticacion (23-sep-2026). Antes no la pedia, con el argumento de
 * que el que puede mandar esto ya esta dentro del SoftAP (WPA2) y la orden no
 * hace nada irreversible. Dos cosas lo dejan sin base: (1) el AP sale ABIERTO
 * por un fallo de esp_hosted -- el propio config_server_auth.c lo documenta y
 * config_server_ap.c para el AP en vez de servirlo sin cifrar; y (2) la cabina
 * YA manda Basic Auth en /api/viaje, que va por el mismo camino y con las
 * mismas credenciales (ver net/p4_api.c de la 35cabina), asi que exigirla aqui
 * no añade ningun modo de fallo nuevo. Era el unico handler del portal sin
 * REQUIRE_AUTH.
 *
 * Responde {"ok":true,"silenciadas":N}; con N=0 cuando no habia nada que
 * silenciar (la alarma ya no estaba activa), que no es un error: la cabina se
 * entera de que su pantalla iba con retraso respecto a la P4. */
static esp_err_t handle_api_alarma(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    char body[96] = {0};
    int total = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    /* Mismo bucle acotado que /control (ver alli el porque). */
    const int MAX_ESPERAS = 4;
    const int64_t plazo_us = 60LL * 1000000LL;
    const int64_t t0_us = esp_timer_get_time();
    int esperas = 0, got = 0;
    while (got < total) {
        if (esp_timer_get_time() - t0_us > plazo_us) {
            ESP_LOGE(TAG, "/api/alarma: plazo agotado con %d/%d bytes, se corta", got, total);
            return ESP_FAIL;
        }
        int r = httpd_req_recv(req, body + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++esperas <= MAX_ESPERAS) continue;
        if (r <= 0) break;
        esperas = 0;
        got += r;
    }
    body[got] = 0;

    httpd_resp_set_type(req, "application/json");
    cJSON *j = cJSON_Parse(body);
    const cJSON *jm = j ? cJSON_GetObjectItem(j, "alarmas") : NULL;
    if (!cJSON_IsNumber(jm)) {
        if (j) cJSON_Delete(j);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"falta alarmas\"}");
        return ESP_OK;
    }
    int mask = jm->valueint;
    /* 'silencio' es OPCIONAL y dice si se quiere callar (1) o volver a sonar
     * (0). Sin el, se calla: es lo que mandaba la cabina antes del 13-oct-2026
     * y lo que sigue mandando el auto-test. Con el, el boton de altavoz de la
     * cabina puede des-silenciar de verdad -- antes mandaba la misma mascara en
     * los dos sentidos y volver a encender el sonido no hacia NADA, dejando el
     * icono mintiendo (auditoria del 13-oct-2026). */
    const cJSON *js = cJSON_GetObjectItem(j, "silencio");
    /* Y SE ACEPTAN LAS DOS FORMAS: numero (lo que manda la cabina: 1/0) y
     * booleano. La primera version de esto solo miraba cJSON_IsBool y la cabina
     * manda un NUMERO, asi que "silencio":0 (volver a sonar) se leia como
     * CALLAR: el boton del altavoz seguia sin hacer nada y el icono mintiendo.
     * Lo cazo la revision adversarial del mismo dia. */
    bool quiere_callar = cJSON_IsBool(js)   ? cJSON_IsTrue(js)
                       : cJSON_IsNumber(js) ? (js->valueint != 0)
                       : true;   /* sin el campo: callar, como siempre */
    cJSON_Delete(j);

    /* El bitmask lo interpreta alarma_estado.c, que es quien tiene el estado. */
    int n = alarma_silencio_poner((uint8_t)(mask & MINI_ALARM_TODAS), quiere_callar);
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"silenciadas\":%d}", n);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// Handler for GET /
static esp_err_t handle_root(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    ESP_LOGI(TAG, "GET / -> portal landing");
    uint8_t portal_page = 2; /* default ahora: Dashboard */
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "portal_page", &portal_page);
        nvs_close(h);
    }
    const char *target = "/dashboard";
    if      (portal_page == 0) target = "/keys";
    else if (portal_page == 1) target = "/data";
    else                       target = "/dashboard";

    /* Mini HTML que sincroniza la hora del cliente y luego redirige al
     * destino segun configuracion. */
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    httpd_resp_send_chunk(req,
        "<!DOCTYPE html><html><head><meta charset='utf-8'>", -1);
    httpd_resp_send_chunk(req, SETTIME_SCRIPT, -1);
    char meta[120];
    snprintf(meta, sizeof(meta),
             "<meta http-equiv='refresh' content='0;url=%s'>"
             "</head><body></body></html>", target);
    httpd_resp_send_chunk(req, meta, -1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* /keys -> sirve el index.html de configuracion Victron desde SPIFFS */
static esp_err_t handle_keys(httpd_req_t *req)
{
    REQUIRE_AUTH_STRICT(req);   /* muestra las claves AES de los Victron */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    return serve_from_spiffs(req, "/index.html");
}

// Static files catch-all
static esp_err_t handle_static(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    return serve_from_spiffs(req, req->uri);
}

/* true si los n primeros caracteres de s son hex. strtol da 0 en no-hex y
 * colaria una MAC/clave AES basura como valida -> validar antes de convertir. */
static bool str_is_hex(const char *s, int n) {
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

// Handler for POST /save (MAC address and AES key)
/* PAPELERA DE VIAJES (auditoria del 14-oct-2026).
 *
 * `op_borrar` paso a pedir la clave de administracion -- es la unica operacion
 * de /api/viaje que DESTRUYE datos de la tarjeta --, pero la app manda la del
 * portal. Sin una salida en la web, borrar un viaje se quedaba sin ninguna
 * interfaz. Esto es esa salida: mismo nivel que /ota y /keys, POST (no un GET
 * que borra) y confirmacion en el navegador. */
static esp_err_t post_viaje_borrar(httpd_req_t *req)
{
    REQUIRE_AUTH_STRICT(req);
    if (req->content_len == 0 || req->content_len > 192) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "cuerpo invalido");
        return ESP_FAIL;
    }
    char body[192];
    const int total = req->content_len < (int)sizeof(body) - 1
                    ? req->content_len : (int)sizeof(body) - 1;
    /* PLAZO TOTAL Y TOPE DE ESPERAS (auditoria del 25-nov-2026, H-5). Este era
     * el UNICO handler con cuerpo sin ellos (ver /save, /control y /api/alarma):
     * solo cortaba con r <= 0, asi que un cliente autenticado que goteara 1 byte
     * cada 25 s (por debajo del timeout de 30 s) tenia ocupada la UNICA tarea del
     * httpd del puerto 80 hasta ~95 minutos, y con ella el portal entero
     * (/api/state, /api/viaje, /api/alarma). Mismo remedio que en /save. */
    const int64_t plazo_us = 60LL * 1000000LL;
    const int64_t t0_us = esp_timer_get_time();
    int esperas = 0;
    int got = 0;
    while (got < total) {
        if (esp_timer_get_time() - t0_us > plazo_us) {
            ESP_LOGE(TAG, "viaje_borrar: plazo total agotado con %d/%d bytes", got, total);
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "cuerpo a medias");
            return ESP_FAIL;
        }
        const int r = httpd_req_recv(req, body + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++esperas <= 4) continue;
        if (r <= 0) {
            /* A7-01 (auditoria del 29-nov-2026): aqui se salia del bucle y se
             * seguia con el cuerpo TRUNCADO -- un "carpeta=2026112" a medias
             * podia borrar OTRA carpeta con ese nombre. Mismo remedio que
             * /save: cuerpo a medias = peticion rechazada entera, no se borra
             * nada con un nombre a medio leer. */
            ESP_LOGE(TAG, "viaje_borrar: conexion cortada o %d esperas seguidas "
                          "sin datos (%d/%d bytes): no se borra nada",
                     esperas, got, total);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "cuerpo a medias");
            return ESP_FAIL;
        }
        esperas = 0;
        got += r;
    }
    body[got] = 0;

    char *p = strstr(body, "carpeta=");
    char nombre[128] = {0};
    if (p) {
        p += 8;
        size_t k = 0;
        for (; *p && *p != '&' && k + 1 < sizeof(nombre); p++) {
            char c = *p;
            bool vale = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
            if (vale) nombre[k++] = c;
        }
        nombre[k] = 0;
    }
    char motivo[96] = {0};
    int cod = nombre[0] ? viaje_borrar_carpeta(nombre, motivo, sizeof(motivo)) : 400;

    /* Siempre se vuelve a la lista, con el resultado en la URL: borrar no es
     * una pantalla, es una accion.
     *
     * A8-04 (auditoria del 29-nov-2026): el MOTIVO de verdad tambien viaja en
     * la query, url-encoded y acotado: antes el listado siempre ensenaba "el
     * viaje en curso no se puede: cierralo antes" aunque el motivo real fuera
     * 404/503/500, porque el 302 no lo llevaba y el navegador no enseña el
     * cuerpo del POST. El listado (config_server_viaje.c) lo pinta tal cual,
     * con html_escape. */
    char destino[384];
    if (cod) {
        char enc[192] = {0};
        for (size_t i = 0, j = 0; motivo[i] && j + 3 < sizeof(enc); i++) {
            const unsigned char c = (unsigned char)motivo[i];
            const bool vale = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                              (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                              c == '.' || c == '~';
            if (vale) {
                enc[j++] = (char)c;
            } else {
                static const char hex[] = "0123456789ABCDEF";
                enc[j++] = '%';
                enc[j++] = hex[c >> 4];
                enc[j++] = hex[c & 0x0F];
            }
        }
        snprintf(destino, sizeof(destino), "/data/viajes?error=no&motivo=%s", enc);
    } else {
        snprintf(destino, sizeof(destino), "/data/viajes?borrado=si");
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", destino);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    if (cod) {
        ESP_LOGW(TAG, "papelera: NO he borrado '%s' (%d %s)", nombre, cod, motivo);
        char cuerpo[192];
        snprintf(cuerpo, sizeof(cuerpo), "No se ha borrado: %s", motivo);
        httpd_resp_sendstr(req, cuerpo);
    } else {
        httpd_resp_sendstr(req, "Viaje borrado");
    }
    return ESP_OK;
}

static esp_err_t post_save(httpd_req_t *req) {
    REQUIRE_AUTH_STRICT(req);   /* escribe las claves AES de los Victron */
    ESP_LOGV(TAG, "HTTP POST /save");
    size_t len = req->content_len;
    if (!len || len > 512) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid length");
        return ESP_FAIL;
    }
    
    char *body = malloc(len + 1);
    if (!body) return ESP_FAIL;
    
    /* Bucle recv: httpd_req_recv puede devolver menos de len -> body truncado.
     * Tope de esperas SEGUIDAS, igual que en ota_update.c: antes se reintentaba
     * sin limite, asi que un cliente que anunciara Content-Length y luego se
     * callara (el movil sale de cobertura a mitad del POST) dejaba este bucle
     * girando para siempre. El httpd tiene UNA sola tarea -> no se pierde una
     * peticion, se queda MUDO el portal entero hasta reiniciar. Con
     * recv_wait_timeout=30 s, 4 esperas son ~2 min de silencio antes de rendirse. */
    const int MAX_ESPERAS = 4;
    /* Ademas del tope de esperas SEGUIDAS, un plazo total absoluto: esperas
     * solo cuenta silencios consecutivos y se pone a 0 en cuanto llega
     * CUALQUIER byte, asi que un cliente que fuera goteando datos muy
     * despacio a proposito (1 byte cada 25s, justo por debajo del timeout)
     * nunca disparaba el limite de 4 y podia tener el bucle ocupado sin fin
     * -- la unica tarea del httpd, con solo 4 sockets en total. body son come
     * mucho 512 bytes, asi que 60s de plazo total sobra de largo para
     * cualquier cliente real. Detectado auditando el 08-sep-2026. */
    const int64_t plazo_us = 60LL * 1000000LL;
    const int64_t t0_us = esp_timer_get_time();
    int esperas = 0;
    int received = 0;
    while (received < (int)len) {
        if (esp_timer_get_time() - t0_us > plazo_us) {
            ESP_LOGE(TAG, "/save: plazo total agotado con %d/%d bytes, se corta",
                     received, (int)len);
            free(body);
            return ESP_FAIL;
        }
        int ret = httpd_req_recv(req, body + received, len - received);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT && ++esperas <= MAX_ESPERAS) continue;
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT)
                ESP_LOGE(TAG, "/save: %d esperas seguidas sin datos, se corta", esperas);
            free(body);
            return ESP_FAIL;
        }
        esperas = 0;   /* han llegado datos: la cuenta de esperas SEGUIDAS se reinicia */
        received += ret;
    }
    body[received] = '\0';
    
    /* El body NO se loguea (ni siquiera en LOGD): lleva key=<AES Victron> y
     * log_capture persiste los INFO a la SD -> no volcar la clave en claro. */
    
    // Parse form data: mac=XXXXXXXXXXXX&key=YYYYYYYYYYYYYYYYYYYYYYYYYYYYYYYY
    char mac_str[13] = {0};
    char key_str[33] = {0};
    uint8_t mac[6] = {0};
    uint8_t key[16] = {0};
    
    // Extract MAC address
    char *mac_param = strstr(body, "mac=");
    if (!mac_param) {
        ESP_LOGE(TAG, "MAC parameter not found");
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "MAC address required");
        return ESP_FAIL;
    }
    
    char *mac_value = mac_param + 4; // Skip "mac="
    char *mac_end = strchr(mac_value, '&');
    int mac_len = mac_end ? (mac_end - mac_value) : strlen(mac_value);
    
    if (mac_len != 12) {
        ESP_LOGE(TAG, "Invalid MAC length: %d", mac_len);
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "MAC must be 12 hex characters");
        return ESP_FAIL;
    }
    
    strncpy(mac_str, mac_value, 12);
    mac_str[12] = '\0';
    if (!str_is_hex(mac_str, 12)) {
        ESP_LOGE(TAG, "MAC no es hex");
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "MAC must be 12 hex characters");
        return ESP_FAIL;
    }

    // Extract AES key
    char *key_param = strstr(body, "key=");
    if (!key_param) {
        ESP_LOGE(TAG, "Key parameter not found");
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "AES key required");
        return ESP_FAIL;
    }
    
    char *key_value = key_param + 4; // Skip "key="
    char *key_end = strchr(key_value, '&');
    int key_len = key_end ? (key_end - key_value) : strlen(key_value);
    
    if (key_len != 32) {
        ESP_LOGE(TAG, "Invalid key length: %d", key_len);
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "AES key must be 32 hex characters");
        return ESP_FAIL;
    }
    
    strncpy(key_str, key_value, 32);
    key_str[32] = '\0';
    if (!str_is_hex(key_str, 32)) {
        ESP_LOGE(TAG, "Key no es hex");
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "AES key must be 32 hex characters");
        return ESP_FAIL;
    }

    // Parse MAC address from hex string
    for (int i = 0; i < 6; i++) {
        char tmp[3] = { mac_str[i*2], mac_str[i*2+1], 0 };
        mac[i] = strtol(tmp, NULL, 16);
    }
    
    // Parse AES key from hex string
    for (int i = 0; i < 16; i++) {
        char tmp[3] = { key_str[i*2], key_str[i*2+1], 0 };
        key[i] = strtol(tmp, NULL, 16);
    }

    /* Nombre opcional (14-dic-2026, lo manda la app): name=<url-encoded>.
     * Sin name (la pagina /keys de siempre) el aparato queda como "Device XXXX".
     * La app manda espacios y acentos codificados (encodeQueryComponent): se
     * decodifica %XX y '+' -> espacio. Hasta 31 bytes UTF-8; si no cabe se
     * rechaza con 400 en vez de cortar una tilde por la mitad. */
    char nombre[32] = "";
    char *name_param = strstr(body, "name=");
    if (name_param) {
        const char *p = name_param + 5;
        size_t o = 0;
        bool corto = false;
        while (*p && *p != '&') {
            unsigned char c = (unsigned char)*p++;
            if (c == '+') {
                c = ' ';
            } else if (c == '%' && p[0] && p[1]) {
                int hi = isxdigit((unsigned char)p[0])
                       ? (isdigit((unsigned char)p[0]) ? p[0] - '0' : (tolower((unsigned char)p[0]) - 'a' + 10)) : -1;
                int lo = isxdigit((unsigned char)p[1])
                       ? (isdigit((unsigned char)p[1]) ? p[1] - '0' : (tolower((unsigned char)p[1]) - 'a' + 10)) : -1;
                if (hi >= 0 && lo >= 0) {
                    c = (unsigned char)((hi << 4) | lo);
                    p += 2;
                }
            }
            if (o >= sizeof nombre - 1) { corto = true; break; }
            nombre[o++] = (char)c;
        }
        nombre[o] = '\0';
        if (corto) {
            ESP_LOGW(TAG, "/save: nombre demasiado largo, rechazado");
            free(body);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "name too long (max 31 bytes)");
            return ESP_FAIL;
        }
    }
    
    ESP_LOGI(TAG, "Parsed MAC address: %02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    /* NUNCA loguear la clave AES, ni en DEBUG: el comentario que habia aqui
     * decia "no debe quedar en los logs persistidos en SD" pero el propio
     * nivel DEBUG es justo el que se activa al depurar en campo -- y
     * log_capture.c captura TODO lo que pase por ESP_LOGx para exportarlo,
     * asi que "solo en DEBUG" no protegia nada en el caso real de uso.
     * Detectado por el usuario el 09-sep-2026. */

    // Save to Victron devices configuration
    esp_err_t err = add_victron_device(mac, key);
    
    free(body);
    
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save device: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to save device");
        return ESP_FAIL;
    }
    
    /* Nombre opcional (ver arriba): add_victron_device guarda la clave y deja
     * "Device XXXX"; si ha venido name= se cambia aqui, casando por MAC. */
    if (nombre[0]) {
        victron_device_config_t devs[VICTRON_MAX_DEVICES];
        uint8_t cnt = 0;
        if (load_victron_devices(devs, &cnt, VICTRON_MAX_DEVICES) == ESP_OK) {
            char macfmt[18];
            snprintf(macfmt, sizeof macfmt, "%02X:%02X:%02X:%02X:%02X:%02X",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            for (uint8_t i = 0; i < cnt; i++) {
                if (strcasecmp(devs[i].mac_address, macfmt) == 0) {
                    snprintf(devs[i].device_name, sizeof devs[i].device_name, "%s", nombre);
                    if (save_victron_devices(devs, cnt) != ESP_OK)
                        ESP_LOGW(TAG, "/save: clave guardada pero no pude guardar el nombre");
                    else
                        ESP_LOGI(TAG, "/save: nombre puesto al aparato %s", macfmt);
                    break;
                }
            }
        }
    }

    // Reload BLE configuration to include the new device
    victron_ble_reload_device_config();
    
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, "<h3>Device added successfully!</h3><p>You can add more devices or close this page.</p>", HTTPD_RESP_USE_STRLEN);
    
    return ESP_OK;
}

// --- Dashboard handlers ---
/* GET /api/perf — numeros de rendimiento (CPU por tarea, heap, SD, LVGL).
 * NIVEL ADMINISTRACION: es diagnostico interno y no lo necesita la app. */
static esp_err_t handle_api_perf(httpd_req_t *req)
{
    REQUIRE_AUTH_STRICT(req);
    /* 4096 y no 2400 (14-dic-2026): con 42-48 tareas el JSON no cabia y se
     * cortaba a medias (JSON invalido). Va estatico en interna: lo llena y lo
     * manda el handler ligero, sin DMA sobre el. */
    static char buf[4096];  /* con PERF_MAX_TAREAS=48 el JSON cabe (~3,4 KB) */
    size_t n = perf_json(buf, sizeof buf);
    if (n == 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "sin datos");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, n);
}

/* GET /api/frigo/termo — nivel del termostato (0..4) apuntado a mano y la
 * temperatura media del congelador de HOY en cada nivel.
 *
 * El termostato del frigo es mecanico y sus 4 LEDs no llegan a la P4: el nivel
 * lo apunta el dueno desde la app (POST /control dev=termo&nivel=N). Con esto
 * se puede comparar el ajuste: media/min/max del congelador y horas apuntadas
 * en cada nivel (13-dic-2026). */
static esp_err_t handle_api_frigo_termo(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    termo_media_t st;
    termo_media_global_get(&st);
    const uint8_t t = frigo_termo_get();
    const int nivel = (t <= FRIGO_TERMO_MAX) ? (int)t : -1;

    char buf[768];
    int n = snprintf(buf, sizeof buf, "{\"nivel\":%d,\"niveles\":[", nivel);
    for (int i = 0; i < TERMO_MEDIA_NIVELES && n > 0; i++) {
        float media = 0, mn = 0, mx = 0;
        uint32_t cnt = 0;
        double h = 0;
        const bool hay = termo_media_nivel(&st, (uint8_t)i, &media, &mn, &mx, &cnt, &h);
        const size_t hueco = (size_t)n < sizeof buf ? sizeof buf - (size_t)n : 0;
        if (hueco == 0) break;
        const int r = hay
            ? snprintf(buf + n, hueco,
                       "%s{\"nivel\":%d,\"n\":%u,\"media\":%.1f,\"min\":%.1f,"
                       "\"max\":%.1f,\"horas\":%.2f}",
                       i ? "," : "", i, (unsigned)cnt, (double)media, (double)mn,
                       (double)mx, h)
            : snprintf(buf + n, hueco,
                       "%s{\"nivel\":%d,\"n\":0,\"media\":null,\"min\":null,"
                       "\"max\":null,\"horas\":0}",
                       i ? "," : "", i);
        if (r < 0 || (size_t)r >= hueco) { n = 0; break; }
        n += r;
    }
    if (n > 0 && (size_t)n + 3 <= sizeof buf) {
        buf[n++] = ']';
        buf[n++] = '}';
        buf[n] = 0;
    } else {
        n = snprintf(buf, sizeof buf, "{\"nivel\":%d,\"niveles\":[]}", nivel);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, (size_t)n);
}

static esp_err_t handle_api_state(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char buf[2048];   /* ampliado: camper + frigo + gas + senso4s */
    size_t n = dashboard_state_to_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (n == 0) return httpd_resp_sendstr(req, "{}");
    return httpd_resp_send(req, buf, n);
}

static const char DASHBOARD_HTML[] =
    "<!DOCTYPE html><html lang='es'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Victron Dashboard</title><style>"
    "body{background:#06080C;color:#fff;font-family:system-ui,sans-serif;margin:0;padding:16px}"
    "h1{color:#FF9800;margin:0 0 12px}"
    "nav{margin-bottom:12px;display:flex;gap:10px;flex-wrap:wrap}"
    "nav a{color:#4FC3F7;text-decoration:none;padding:6px 12px;border:1px solid #2D3340;border-radius:8px;font-size:14px}"
    "nav a:hover{background:#141821}"
    ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(260px,1fr));gap:14px}"
    ".card{background:#141821;border:2px solid #2D3340;border-radius:14px;padding:16px}"
    ".card h2{margin:0 0 8px;font-size:18px}"
    ".v{font-size:34px;font-weight:bold}"
    ".u{font-size:18px;color:#8A93A6;margin-left:4px}"
    ".sub{color:#8A93A6;font-size:14px;margin-top:4px}"
    ".bat{border-color:#FF9800}.solar{border-color:#00C851}.dcdc{border-color:#4FC3F7}.en{border-color:#FFD54F}.gas{border-color:#FF9800}"
    ".alarm{color:#FF4444}"
    "</style></head><body>"
    "<nav>"
      "<a href='/dashboard'><b>Dashboard</b></a>"
      "<a href='/data'>Logs</a>"
      "<a href='/keys'>Keys</a>"
      "<a href='" PORTAL_HEAVY_BASE "/pantallas'>Pantallas</a>"
      /* Puerta al formulario de apunte a mano (11-dic-2026): tiene que estar en
       * algo que se vea al entrar, o la pagina no se encuentra justo el dia que
       * el tactil esta roto y no hay otra forma de apuntar un gasto. */
      "<a href='" PORTAL_HEAVY_BASE "/api/apunte/manual'>Apuntar a mano</a>"
    "</nav>"
    "<h1>Victron Dashboard</h1>"
    "<div class='grid'>"
      "<div class='card bat'><h2>Bateria</h2>"
        "<div><span id='soc' class='v'>--</span><span class='u'>%</span></div>"
        "<div class='sub'><span id='bv'>--</span> V &nbsp; <span id='bi'>--</span> A &nbsp; <span id='bw'>--</span> W</div>"
        "<div class='sub'>TTG: <span id='ttg'>--</span></div>"
        "<div id='bal' class='alarm'></div>"
      "</div>"
      "<div class='card solar'><h2>Solar</h2>"
        "<div><span id='pv' class='v'>--</span><span class='u'>W</span></div>"
        "<div class='sub'>Hoy: <span id='yld'>--</span> kWh</div>"
        "<div id='sal' class='alarm'></div>"
      "</div>"
      "<div class='card dcdc'><h2>DC/DC</h2>"
        "<div class='sub'>Entrada: <span id='dvin'>--</span> V</div>"
        "<div class='sub'>Salida:  <span id='dvout'>--</span> V</div>"
        "<div id='dal' class='alarm'></div>"
      "</div>"
      "<div class='card en'><h2>Energia hoy</h2>"
        "<div class='sub'>PV: <span id='epv'>--</span> kWh</div>"
        "<div class='sub'>Cargas: <span id='eld'>--</span> kWh</div>"
      "</div>"
      "<div class='card gas'><h2>Gas frigo</h2>"
        "<div class='sub'>Hoy: <span id='gh'>--</span> g (<span id='ghh'>--</span> h)</div>"
        "<div class='sub'>Ayer: <span id='ga'>--</span> g &nbsp; 7 dias: <span id='gs'>--</span> g</div>"
        "<div class='sub'>Exterior: <span id='ge'>--</span> °C</div>"
      "</div>"
      "<div class='card gas'><h2>Bombona (Senso4s)</h2>"
        "<div><span id='s4l' class='v'>--</span><span class='u'>%</span></div>"
        "<div class='sub'>Bateria: <span id='s4b'>--</span>% &nbsp; Modo: <span id='s4m'>--</span></div>"
        "<div id='s4e' class='alarm'></div>"
      "</div>"
      "<div class='card en'><h2>Energia del viaje</h2>"
        "<div class='sub'>Activo: <span id='th'>--</span>h <span id='tm'>--</span>m</div>"
        "<div class='sub'>Cargado: <span id='tc'>--</span> kWh (<span id='tca'>--</span> Ah)</div>"
        "<div class='sub'>Consumido: <span id='td'>--</span> kWh (<span id='tda'>--</span> Ah)</div>"
      "</div>"
    "</div>"
    "<script>"
    "function fmt(x,d){return (x===undefined||x===null)?'--':Number(x).toFixed(d);}"
    "async function tick(){"
    "  try{const r=await fetch('/api/state'); const j=await r.json();"
    "  if(j.battery&&j.battery.has){"
    "    document.getElementById('soc').textContent=fmt(j.battery.soc_pct,1);"
    "    document.getElementById('bv').textContent=fmt(j.battery.voltage_v,2);"
    "    document.getElementById('bi').textContent=fmt(j.battery.current_a,2);"
    "    document.getElementById('bw').textContent=fmt(j.battery.power_w,0);"
    "    document.getElementById('ttg').textContent=j.battery.ttg_min>0?(j.battery.ttg_min+'m'):'--';"
    "    document.getElementById('bal').textContent=j.battery.alarm?('ALARMA #'+j.battery.alarm):'';"
    "  }"
    "  if(j.solar&&j.solar.has){"
    "    document.getElementById('pv').textContent=j.solar.pv_w;"
    "    document.getElementById('yld').textContent=fmt(j.solar.yield_today_kwh,2);"
    "    document.getElementById('sal').textContent=j.solar.error?('ERROR #'+j.solar.error):'';"
    "  }"
    "  if(j.dcdc&&j.dcdc.has){"
    "    document.getElementById('dvin').textContent=fmt(j.dcdc.in_v,2);"
    "    document.getElementById('dvout').textContent=fmt(j.dcdc.out_v,2);"
    "    document.getElementById('dal').textContent=j.dcdc.error?('ERROR #'+j.dcdc.error):'';"
    "  }"
    "  if(j.energy_today){"
    "    document.getElementById('epv').textContent=fmt(j.energy_today.pv_kwh,2);"
    "    document.getElementById('eld').textContent=fmt(j.energy_today.loads_kwh,2);"
    "  }"
    "  if(j.gas){"
    "    const ok=j.gas.has;"
    "    document.getElementById('gh').textContent=ok?fmt(j.gas.hoy_g,0):'--';"
    "    document.getElementById('ghh').textContent=ok?fmt(j.gas.hoy_h,1):'--';"
    "    document.getElementById('ga').textContent=(ok&&j.gas.ayer_has)?fmt(j.gas.ayer_g,0):'--';"
    "    document.getElementById('gs').textContent=ok?fmt(j.gas.semana_g,0):'--';"
    "    document.getElementById('ge').textContent=(ok&&j.gas.ext_media!==null)?fmt(j.gas.ext_media,1):'--';"
    "  }"
    "  if(j.senso4s){"
    "    const s=j.senso4s; const modos={1:'BBQ',2:'Camping',3:'Caravana',4:'Calefaccion',5:'Hogar'};"
    "    document.getElementById('s4l').textContent=s.seen?fmt(s.level_pct,0):'--';"
    "    document.getElementById('s4b').textContent=s.seen?fmt(s.battery_pct,0):'--';"
    "    document.getElementById('s4m').textContent=s.seen?(modos[s.usage_mode]||'--'):'--';"
    "    let av='';"
    "    if(s.seen&&!s.has) av='Sin senal';"
    "    if(s.error_code===252) av='Error de configuracion';"
    "    else if(s.error_code===254) av='Bateria del sensor agotada';"
    "    else if(s.error_code===255) av='Sin calibrar';"
    "    let al=[]; if(s.anomalies&1) al.push('temperatura');"
    "    if(s.anomalies&2) al.push('inclinacion'); if(s.anomalies&4) al.push('movimiento');"
    "    if(al.length) av=(av?av+' - ':'')+'Aviso: '+al.join(', ');"
    "    document.getElementById('s4e').textContent=av;"
    "  }"
    "  if(j.trip){"
    "    document.getElementById('th').textContent=j.trip.hours;"
    "    document.getElementById('tm').textContent=String(j.trip.minutes).padStart(2,'0');"
    "    document.getElementById('tc').textContent=fmt(j.trip.charged_kwh,2);"
    "    document.getElementById('tca').textContent=fmt(j.trip.charged_ah,1);"
    "    document.getElementById('td').textContent=fmt(j.trip.discharged_kwh,2);"
    "    document.getElementById('tda').textContent=fmt(j.trip.discharged_ah,1);"
    "  }"
    "  }catch(e){}"
    "}"
    "tick();setInterval(tick,2000);"
    "</script></body></html>";

static esp_err_t handle_dashboard(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, DASHBOARD_HTML);
}

// Error handler for 404 - Not Found
static esp_err_t http_404_error_handler(httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_set_status(req, "302 Temporary Redirect");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, "Redirecting to captive portal", HTTPD_RESP_USE_STRLEN);
    ESP_LOGI(TAG, "Redirecting %s → /", req->uri);
    return ESP_OK;
}

// Handler for captive portal redirection
static esp_err_t handle_captive_redirect(httpd_req_t *req) {
    ESP_LOGI(TAG, "Captive portal redirect for %s", req->uri);
    // Android /generate_204 — responder 302 para forzar el portal
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// Screenshot handler

static esp_err_t handle_settime(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    /* long long y NO long (14-dic-2026): en el ESP32-P4 long son 32 bits, y
     * TS_MAX = 4102444800L (2100-01-01) se desbordaba a negativo. El tope se
     * añadió en la auditoría del 29-nov y desde entonces /settime rechazaba
     * TODAS las horas ("hora rechazada: ... fuera de 1000000000..-192522496"):
     * el reloj solo lo ponía el GPS. En la P4 de reserva (sin GPS) se quedó
     * una hora atrasada tras el borrado de la NVS. Ver `TS_MAX` más abajo. */
    long long ts = 0;
    char buf[128];

    if (req->method == HTTP_GET) {
        /* GET /settime?timestamp=... — leer query string */
        size_t qlen = httpd_req_get_url_query_len(req);
        if (qlen > 0 && qlen < sizeof(buf)) {
            if (httpd_req_get_url_query_str(req, buf, sizeof(buf)) == ESP_OK) {
                char val[32];
                if (httpd_query_key_value(buf, "timestamp", val, sizeof(val)) == ESP_OK) {
                    ts = strtoll(val, NULL, 10);
                }
            }
        }
    } else {
        /* A7-03 (auditoria del 29-nov-2026): un POST con Content-Length y CERO
         * bytes dejaba el recv de abajo esperando el recv_wait_timeout entero
         * (30 s, ver config_server_start) -- y el httpd del puerto 80 tiene UNA
         * sola tarea: el portal entero se quedaba mudo medio minuto. El cuerpo
         * de /settime es un "timestamp=<cifras>" (~22 bytes), asi que: el
         * cuerpo ausente o disparatado se rechaza sin recv (como el 413 de
         * /api/viaje) y, para lo que queda, la espera del socket se acota a 2 s
         * antes de leer (un plazo, como el bucle de /save). */
        if (req->content_len == 0 || req->content_len > sizeof(buf) - 1) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No data");
            return ESP_FAIL;
        }
        int fd = httpd_req_to_sockfd(req);
        struct timeval corto = { .tv_sec = 2, .tv_usec = 0 };
        struct timeval normal = { .tv_sec = 30, .tv_usec = 0 };   /* el recv_wait_timeout de config_server_start */
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &corto, sizeof(corto));
        int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &normal, sizeof(normal));
        if (ret <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No data");
            return ESP_FAIL;
        }
        buf[ret] = '\0';
        const char *p = strstr(buf, "timestamp=");
        if (p) sscanf(p, "timestamp=%lld", &ts);
    }
    /* Ventana de fechas razonables. El tope superior faltaba: con credenciales
     * se le podia poner al reloj una fecha del año 5000 y los ficheros del
     * datalogger se llaman por fecha. 4102444800 = 2100-01-01 UTC.
     * OJO: long long/LL, NO long/L: long son 32 bits en la P4 y 4102444800L se
     * desborda a negativo (rompio /settime en silencio del 29-nov al 14-dic). */
    const long long TS_MIN = 1000000000LL;   /* 2001-09-09 */
    const long long TS_MAX = 4102444800LL;   /* 2100-01-01 */
    if (ts > TS_MIN && ts <= TS_MAX) {
        time_t epoch = (time_t)ts;
        /* El epoch que envía el móvil es Unix UTC, y el RTC guarda UTC desde el
         * 14-oct-2026 (ver main.c): se escribe TAL CUAL, sin convertir a local.
         * Antes se guardaba en local y al arrancar habia que adivinar el horario
         * de verano con mktime(isdst=-1). */
        struct tm t_utc;
        gmtime_r(&epoch, &t_utc);
        if (rtc_is_ready()) {
            rtc_set_time(&t_utc);
            rtc_marca_utc();
            ESP_LOGI("CFG_SRV", "Hora sincronizada desde movil (UTC): %04d-%02d-%02d %02d:%02d:%02d",
                     t_utc.tm_year + 1900, t_utc.tm_mon + 1, t_utc.tm_mday,
                     t_utc.tm_hour, t_utc.tm_min, t_utc.tm_sec);
        }
        /* Sincronizar el reloj del sistema con el epoch UTC original */
        struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
        settimeofday(&tv, NULL);
       /* Backup de hora en NVS */
        nvs_handle_t nh;
        if (nvs_open("rtc_backup", NVS_READWRITE, &nh) == ESP_OK) {
            /* SE COMPRUEBA EL nvs_set_i64, NO SOLO EL nvs_commit (A7-02,
             * auditoria del 29-nov-2026): en IDF 5.5 nvs_commit() con handle
             * valido devuelve SIEMPRE ESP_OK (la escritura ocurre dentro de
             * nvs_set_*), asi que con la NVS llena este respaldo se dejaba de
             * actualizar en silencio. Mismo arreglo que H-13 en main.c
             * (rtc_backup_timer_cb). */
            esp_err_t err = nvs_set_i64(nh, "epoch", (int64_t)epoch);
            if (err == ESP_OK) err = nvs_commit(nh);
            if (err != ESP_OK) ESP_LOGW(TAG, "backup de hora (movil) no persistio: %s", esp_err_to_name(err));
            nvs_close(nh);
        }
        /* Refrescar el label del reloj inmediatamente */
        ui_refresh_clock();
    } else if (ts != 0) {
        ESP_LOGW(TAG, "hora rechazada: %lld fuera de %lld..%lld",
                 ts, TS_MIN, TS_MAX);
    }

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}


/* GET /captura?n=<i> -> navega a la pantalla i, la captura con lv_snapshot y
 * devuelve el BMP como descarga. Sustituye al auto-tour de la SD (intermitente
 * por compartir bus con el C6). SI pide auth (REQUIRE_AUTH, nivel abierto):
 * ni el AP local ni que solo devuelva capturas lo dejan publico. */
static esp_err_t handle_captura(httpd_req_t *req) {
    /* CON DOS CLAVES, UNA PETICION NO PUEDE TRAER LAS DOS (5-nov-2026). Antes
     * esto pedia SIEMPRE la clave del portal (nivel abierto) y ademas, para las
     * pantallas sensibles, la de administracion -> esas dos pantallas no se
     * podian fotografiar de ninguna manera (401 siempre). Ahora se pide la que
     * toca: la de administracion para "wifi" y "victron_keys", la del portal
     * para el resto. */
    int n = -1;
    char query[48];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[8];
        if (httpd_query_key_value(query, "n", val, sizeof(val)) == ESP_OK) n = atoi(val);
    }
    /* Dos pantallas ensenan en claro lo que el nivel ESTRICTO protege de
     * verdad: "wifi" (la clave que exige /keys y /ota) y "victron_keys" (las
     * 8 claves AES de los Victron emparejados, en un textarea SIN
     * password_mode -- ver settings_victron_keys.c). El primer intento de
     * este arreglo (08-sep-2026, commit 93aceca) solo cubrio "wifi" y dejo
     * "victron_keys" exactamente igual de expuesta por el mismo atajo:
     * bastaba con estar en el Wi-Fi para sacarle una foto a las claves AES
     * que /keys protege con contrasena de verdad. Corregido el mismo dia.
     *
     * El chequeo va ANTES de ui_tour_goto_screen: la pantalla fisica no debe
     * navegar a esas paginas antes de exigir las credenciales estrictas
     * (si fallan, el 401 ya va enviado y no se navega). */
    if (ui_tour_screen_needs_strict_auth(n)) {
        /* Pantalla sensible: basta la clave de ADMINISTRACION. */
        REQUIRE_AUTH_STRICT(req);
    } else {
        /* El resto: la del portal (la del punto de acceso). */
        REQUIRE_AUTH(req);   /* navega la pantalla fisica (ui_tour_goto_screen) */
    }
    const char *name = ui_tour_goto_screen(n);
    if (!name) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "n fuera de rango (usa /capturas)");
        return ESP_FAIL;
    }
    uint8_t *bmp = NULL;
    size_t len = 0;
    if (screenshot_take_bmp(&bmp, &len) != ESP_OK || !bmp) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "captura fallo");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/bmp");
    char cd[96];
    snprintf(cd, sizeof(cd), "attachment; filename=\"%02d_%s.bmp\"", n, name);
    httpd_resp_set_hdr(req, "Content-Disposition", cd);
    esp_err_t e = httpd_resp_send(req, (const char *)bmp, len);
    heap_caps_free(bmp);
    return e;
}

/* GET /capturas -> pagina indice con un enlace por pantalla. */
static esp_err_t handle_capturas(httpd_req_t *req) {
    REQUIRE_AUTH(req);
    int total = ui_tour_screen_count();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req,
        "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<style>body{font-family:sans-serif;margin:1.2em;line-height:1.9}"
        "a{font-size:1.1em}</style>"
        "<h2>Capturas de la P4</h2>"
        "<p>Pulsa cada enlace para descargar el BMP de esa pantalla "
        "(la P4 navega hasta ella y la fotografia, tarda ~2 s):</p><ol>");
    char buf[160];
    for (int i = 0; i < total; ++i) {
        snprintf(buf, sizeof(buf),
                 "<li><a href='/captura?n=%d'>captura %02d</a></li>", i, i);
        httpd_resp_sendstr_chunk(req, buf);
    }
    httpd_resp_sendstr_chunk(req, "</ol>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

/* ── HISTORICOS EN LA TARJETA: llevarlos de una placa a otra (10-dic-2026) ──
 *
 * POST (no GET) porque las dos cosas escriben: /guardar vuelca la NVS al
 * /sdcard/vehiculo/historicos.json, y /recuperar SUMA a la NVS lo que traiga esa
 * tarjeta (y reescribe el JSON si habia algo nuevo). El trabajo de verdad esta
 * en data/historicos_sd.c, que ya lleva la escritura atomica (.tmp + rename) y
 * el cerrojo de la SD; aqui solo se contesta.
 *
 * Nivel de las DESCARGAS DE DATOS (clave del portal o la de administracion),
 * el mismo que los .csv/.tar: es lo que usa la app con su clave y solo toca el
 * historico. Van en el servidor PESADO (8081) como el resto de lo que recorre
 * la tarjeta: recuperar puede acabar en la importacion unica de los CSV de los
 * viajes, y en el ligero dejaria muda /api/state mientras dura. */
static esp_err_t handle_api_historicos_guardar(httpd_req_t *req)
{
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    httpd_resp_set_type(req, "application/json");
    if (!historicos_sd_exportar()) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no se ha podido escribir "
                                 "el historico en la tarjeta\"}");
        return ESP_OK;
    }
    /* Los numeros que se contestan son los que han quedado en la NVS, que es lo
     * que acaba de volcarse al fichero. */
    repostajes_t rep;
    bombonas_compras_t compras;
    bombonas_t camb;
    repostajes_cargar(&rep);
    bombonas_compras_cargar(&compras);
    bombonas_get(&camb);
    char resp[128];
    snprintf(resp, sizeof resp,
             "{\"ok\":true,\"repostajes\":%d,\"compras\":%d,\"cambios\":%u}",
             rep.n, compras.n, (unsigned)camb.n);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

static esp_err_t handle_api_historicos_recuperar(httpd_req_t *req)
{
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    httpd_resp_set_type(req, "application/json");
    int nuevas = 0;
    if (!historicos_sd_importar(&nuevas)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no se ha podido leer "
                                 "el historico de la tarjeta\"}");
        return ESP_OK;
    }
    char resp[64];
    snprintf(resp, sizeof resp, "{\"ok\":true,\"nuevas\":%d}", nuevas);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* GET /data/historicos.json -> el JSON que viaja en la tarjeta, como descarga.
 *
 * Pedido del duenno (10-dic-2026): el fichero que va de una placa a otra
 * tambien se puede bajar al ordenador, para mirarlo o guardarlo. Si el fichero
 * no esta (tarjeta nueva) se sirve el JSON generado con la NVS; lo que NO se
 * hace es exportarlo primero, porque exportar reescribe la tarjeta con la NVS de
 * ESTA placa y borraria lo que traiga de otra sin importar (eso es /recuperar).
 *
 * Nivel de las DESCARGAS DE DATOS (clave del portal o la de administracion),
 * como los .csv/.tar: solo entrega el historico. Va en el servidor PESADO
 * (8081) con el resto de lo que recorre la tarjeta: generar el JSON puede acabar
 * en la importacion unica de los CSV de los viajes, y en el ligero dejaria muda
 * /api/state mientras dura. */
static esp_err_t handle_data_historicos_json(httpd_req_t *req)
{
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    size_t len = 0;
    char *txt = historicos_sd_texto_json(&len);
    if (txt == NULL) {
        /* Tarjeta que falla (no montada, soltada, I/O): 500 en TEXTO, que es lo
         * que se ve en el navegador al pulsar la descarga. */
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, "No se ha podido leer el historico de la tarjeta "
                                "(sin tarjeta, o la tarjeta falla)\n");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"historicos.json\"");
    const esp_err_t e = httpd_resp_send(req, txt, len);
    heap_caps_free(txt);
    return e;
}

// Start the HTTP configuration server


/* Registra un handler y GRITA si no cabe. Hasta ahora se tiraba el retorno
 * (auditoria del 14-oct-2026): el servidor "pesado" tiene 24 plazas
 * (max_uri_handlers) y ya hay 25, asi que el dia que se pase uno desaparece sin
 * mas sintoma que un 404 dificil de explicar -- y en el puerto 80 el catch-all
 * de los estaticos lo tapa con la allow-list, o sea peor. */
static void registrar(httpd_handle_t srv, const httpd_uri_t *uri)
{
    if (!srv || !uri) return;
    esp_err_t e = httpd_register_uri_handler(srv, uri);
    if (e != ESP_OK)
        ESP_LOGE(TAG, "NO he podido registrar %s (hay sitio? max_uri_handlers): %s",
                 uri->uri, esp_err_to_name(e));
}

/* ── ARRANCA (O REARRANCA) SOLO EL SERVIDOR PESADO ──────────────────────────
 *
 * Puerto PORTAL_HEAVY_PORT (8081): /ota, .tar, /pantallas, /api/pantalla/bin y
 * /subir. Se separa en su propia funcion por la revision independiente del
 * 02-nov-2026: con el portal siempre encendido hay que poder reintentarlo SIN
 * tirar el servidor ligero del puerto 80 (que es el que sirve /api/state a la
 * app y a las cabinas). Si el 8081 falla de forma persistente, tirar el portal
 * bueno cada vez que un movil sondea seria peor que no tener OTA.
 *
 * Los handlers van con la instancia: se registran aqui cada vez (es barato y
 * registrar() comprueba el retorno).
 *
 * Devuelve ESP_OK si el servidor quedo arriba. */
static esp_err_t arranca_pesado(void)
{
    if (s_httpd_heavy) return ESP_OK;
    httpd_handle_t server_heavy = NULL;
    httpd_config_t cfg_heavy = HTTPD_DEFAULT_CONFIG();
    cfg_heavy.server_port = PORTAL_HEAVY_PORT;
    cfg_heavy.ctrl_port += 1;   /* puerto de control interno, tambien distinto */
    cfg_heavy.uri_match_fn = httpd_uri_match_wildcard;
    cfg_heavy.task_priority = 3;
    /* 16 KB y no 20 (14-dic-2026): la auditoria de memoria del 10-dic pedia
     * bajar los 20 KB sin justificar. En el banco, tras bajar a 12 KB, la
     * descarga de /data/logs.tar dejo 5,7 KB libres (usaba ~6,5 KB); 12 KB
     * aguantaba, pero el arbitraje del pase pidio margen hasta medir los
     * handlers mas grandes. 16 KB deja ~4 KB mas y sigue ahorrando 4 KB. El
     * ligero (puerto 80) sigue con 20 KB porque /captura hace lv_snapshot. */
    cfg_heavy.stack_size = 16384;
    /* 90 Y NO 30 (08-nov-2026): con 30 s, un movil que deja de leer un momento
     * (Wi-Fi flojo, pantalla apagandose) hacia que el .tar se cortara a medias
     * -- "Connection closed while receiving data" en la app, con el paquete de
     * capturas pesando 30 MB. 90 s da aire de sobra; la app, ademas, reintenta
     * (1.4.39) y su propio plazo de inactividad son 60 s, asi que en el caso
     * normal el que corta limpio es ella. */
    cfg_heavy.send_wait_timeout = 90;
    cfg_heavy.recv_wait_timeout = 30;
    cfg_heavy.max_open_sockets = 4;
    cfg_heavy.lru_purge_enable = true;
    cfg_heavy.max_uri_handlers = 33;   /* 31 registrados + 2 de margen (11-dic-2026:
                                        * +bombonas.csv, +apunte manual) */
    cfg_heavy.max_resp_headers = 16;
    esp_err_t e = httpd_start(&server_heavy, &cfg_heavy);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start (pesado, puerto %d) fallo: %s -- .tar/OTA/"
                      "vigilancia sin servir (se reintenta)", PORTAL_HEAVY_PORT,
                 esp_err_to_name(e));
        return e;
    }
    s_httpd_heavy = server_heavy;
    httpd_uri_t uri_ota_get = { .uri = "/ota", .method = HTTP_GET, .handler = handle_ota_page };
registrar(server_heavy, &uri_ota_get);
    httpd_uri_t uri_ota_post = { .uri = "/ota", .method = HTTP_POST, .handler = handle_ota_post };
registrar(server_heavy, &uri_ota_post);
    httpd_uri_t uri_ota_aviso = { .uri = "/ota_aviso", .method = HTTP_POST, .handler = ota_aviso_post };
registrar(server_heavy, &uri_ota_aviso);
    httpd_uri_t uri_pantalla_pagina = { .uri = "/pantallas", .method = HTTP_GET, .handler = ota_pantalla_pagina };
registrar(server_heavy, &uri_pantalla_pagina);
    httpd_uri_t uri_pantalla_bin = { .uri = "/api/pantalla/bin", .method = HTTP_GET, .handler = ota_pantalla_bin };
registrar(server_heavy, &uri_pantalla_bin);
    httpd_uri_t uri_pantalla_subir = { .uri = "/api/pantalla/subir", .method = HTTP_POST, .handler = ota_pantalla_subir };
registrar(server_heavy, &uri_pantalla_subir);
    httpd_uri_t uri_data_frigo = { .uri = "/data/frigo", .method = HTTP_GET, .handler = handle_data_frigo };
registrar(server_heavy, &uri_data_frigo);
    httpd_uri_t uri_data_frigo_csv = { .uri = "/data/frigo.csv", .method = HTTP_GET, .handler = handle_data_frigo_csv };
registrar(server_heavy, &uri_data_frigo_csv);
    httpd_uri_t uri_data_ne185v_csv = { .uri = "/data/ne185v.csv", .method = HTTP_GET, .handler = handle_data_ne185v_csv };
registrar(server_heavy, &uri_data_ne185v_csv);
    httpd_uri_t uri_data_bat = { .uri = "/data/bateria", .method = HTTP_GET, .handler = handle_data_bateria };
registrar(server_heavy, &uri_data_bat);
    httpd_uri_t uri_data_bat_csv = { .uri = "/data/bateria.csv", .method = HTTP_GET, .handler = handle_data_bateria_csv };
registrar(server_heavy, &uri_data_bat_csv);
    httpd_uri_t uri_data_frigo_tar = { .uri = "/data/frigo.tar", .method = HTTP_GET, .handler = handle_data_frigo_tar };
registrar(server_heavy, &uri_data_frigo_tar);
    httpd_uri_t uri_data_bat_tar = { .uri = "/data/bateria.tar", .method = HTTP_GET, .handler = handle_data_bateria_tar };
registrar(server_heavy, &uri_data_bat_tar);
    httpd_uri_t uri_data_solar_tar = { .uri = "/data/solar.tar", .method = HTTP_GET, .handler = handle_data_solar_tar };
registrar(server_heavy, &uri_data_solar_tar);
    /* Historial de bombonas en un CSV (09-dic-2026): cambios (NVS) + compras
     * (CSV del vehiculo), ordenado por fecha. */
    httpd_uri_t uri_data_bombonas_csv = { .uri = "/data/bombonas.csv", .method = HTTP_GET, .handler = handle_data_bombonas_csv };
    registrar(server_heavy, &uri_data_bombonas_csv);
    httpd_uri_t uri_data_vig_tar = { .uri = "/data/vigilancia.tar", .method = HTTP_GET, .handler = handle_data_vigilancia_tar };
registrar(server_heavy, &uri_data_vig_tar);
    httpd_uri_t uri_data_cfg_tar = { .uri = "/data/config.tar", .method = HTTP_GET, .handler = handle_data_config_tar };
registrar(server_heavy, &uri_data_cfg_tar);
    httpd_uri_t uri_data_logs_tar = { .uri = "/data/logs.tar", .method = HTTP_GET, .handler = handle_data_logs_tar };
registrar(server_heavy, &uri_data_logs_tar);
    httpd_uri_t uri_data_viaje_tar = { .uri = "/data/viaje.tar", .method = HTTP_GET, .handler = handle_data_viaje_tar };
registrar(server_heavy, &uri_data_viaje_tar);
    /* Gastos por mes y categoria (08-dic-2026): lo pide la app al abrir la
     * pestaña de gastos. Va en el PESADO a proposito: recorre los CSV de todos
     * los viajes (varios cientos de fopen en la SD) y en el ligero dejaria
     * mudo /api/state y los apuntes de las cabinas mientras dura. */
    httpd_uri_t uri_api_gastos = { .uri = "/api/gastos", .method = HTTP_GET, .handler = handle_api_gastos };
    registrar(server_heavy, &uri_api_gastos);
    httpd_uri_t uri_vig = { .uri = "/vigilancia", .method = HTTP_GET, .handler = handle_vigilancia };
registrar(server_heavy, &uri_vig);
    httpd_uri_t uri_vigf = { .uri = "/vigilancia/*", .method = HTTP_GET, .handler = handle_vigilancia };
registrar(server_heavy, &uri_vigf);
    httpd_uri_t uri_vig_json = { .uri = "/vigilancia.json", .method = HTTP_GET, .handler = handle_vigilancia_json };
registrar(server_heavy, &uri_vig_json);
    httpd_uri_t uri_vig_thumb = { .uri = "/vigilancia_thumb/*", .method = HTTP_GET, .handler = handle_vigilancia_thumb };
registrar(server_heavy, &uri_vig_thumb);
    httpd_uri_t uri_hist = { .uri = "/data/historico.tar", .method = HTTP_GET, .handler = handle_data_historico_tar };
registrar(server_heavy, &uri_hist);
    httpd_uri_t uri_data_cap_tar = { .uri = "/data/capturas.tar", .method = HTTP_GET, .handler = handle_data_capturas_tar };
    registrar(server_heavy, &uri_data_cap_tar);
    /* Historicos portables en la SD (10-dic-2026): volcarlos y recuperarlos de
     * la tarjeta que va de una placa a otra. */
    httpd_uri_t uri_hist_guardar = { .uri = "/api/historicos/guardar", .method = HTTP_POST, .handler = handle_api_historicos_guardar };
    registrar(server_heavy, &uri_hist_guardar);
    httpd_uri_t uri_hist_recuperar = { .uri = "/api/historicos/recuperar", .method = HTTP_POST, .handler = handle_api_historicos_recuperar };
    registrar(server_heavy, &uri_hist_recuperar);
    /* Y el fichero en si, para bajarlo al ordenador (10-dic-2026). */
    httpd_uri_t uri_data_hist_json = { .uri = "/data/historicos.json", .method = HTTP_GET, .handler = handle_data_historicos_json };
    registrar(server_heavy, &uri_data_hist_json);
    /* APUNTAR A MANO un repostaje o una bombona (11-dic-2026). Va en el PESADO
     * por lo mismo que los .tar: escribe en la tarjeta con el cerrojo del bus. Y
     * la pagina se sirve desde el mismo puerto para que su formulario pueda
     * llevar una accion relativa. La puerta de entrada esta enlazada desde /data
     * y desde el Dashboard (ver PORTAL_HEAVY_BASE). */
    httpd_uri_t uri_apunte_pagina = { .uri = "/api/apunte/manual", .method = HTTP_GET, .handler = handle_api_apunte_manual_get };
    registrar(server_heavy, &uri_apunte_pagina);
    httpd_uri_t uri_apunte_post = { .uri = "/api/apunte/manual", .method = HTTP_POST, .handler = handle_api_apunte_manual_post };
    registrar(server_heavy, &uri_apunte_post);
    httpd_register_err_handler(server_heavy, HTTPD_404_NOT_FOUND, http_404_error_handler);
    ESP_LOGI(TAG, "servidor pesado (puerto %d) arriba", PORTAL_HEAVY_PORT);
    return ESP_OK;
}

static esp_err_t config_server_start_body(void);

esp_err_t config_server_start(void) {
    /* Un arranque a la vez (ver el comentario de s_start_mux). */
    portENTER_CRITICAL(&s_start_mux);
    const bool ya_va = s_arrAncando;
    if (!ya_va) s_arrAncando = true;
    portEXIT_CRITICAL(&s_start_mux);
    if (ya_va) {
        ESP_LOGD(TAG, "config_server: otro arranque en curso, no lo repito");
        return ESP_OK;
    }

    const esp_err_t r = config_server_start_body();

    portENTER_CRITICAL(&s_start_mux);
    s_arrAncando = false;
    portEXIT_CRITICAL(&s_start_mux);
    return r;
}

/* El cuerpo de siempre, con el nombre cambiado (lo llama el envoltorio de
 * arriba, que es el que pone el pestillo). */
static esp_err_t config_server_start_body(void)
{
    /* Idempotente: si ya esta TODO arriba no hacemos nada. */
    if (s_httpd && s_httpd_heavy) {
        ESP_LOGD(TAG, "config_server ya activo, skip");
        return ESP_OK;
    }
    /* ── SI SOLO FALTA EL PESADO, SE ARRANCA EL PESADO (02-nov-2026) ──────────
     *
     * Revision independiente: con el portal siempre encendido (ver
     * PORTAL_SIEMPRE_ENCENDIDO en config_server_ap.c) se quito el ciclo de
     * auto-off, y con el el unico camino que reintentaba el arranque del servidor
     * PESADO (8081: /ota, .tar, /pantallas). Si falla, las cabinas se quedarian
     * sin poder actualizarse todo el viaje.
     *
     * PERO SIN TIRAR EL LIGERO: si el 8081 falla de forma persistente y cada
     * sondeo de un movil (o cada asociacion) parase el puerto 80 para volver a
     * montarlo todo, el portal bueno (el que sirve /api/state) estaria cayendo y
     * volviendo sin parar. Asi que:
     *   - ligero arriba y pesado no  -> se arranca SOLO el pesado.
     *   - ligero caido               -> se monta todo (camino de siempre).
     * Con un tope de uno cada PORTAL_REARME_MIN_MS para no machacar. */
    if (s_httpd && !s_httpd_heavy) {
        const int64_t ahora_ms = esp_timer_get_time() / 1000;
        if (s_ultimo_rearme_ms && ahora_ms - s_ultimo_rearme_ms < PORTAL_REARME_MIN_MS) {
            ESP_LOGW(TAG, "el servidor pesado sigue caido; reintento en %d s",
                     (int)((PORTAL_REARME_MIN_MS - (ahora_ms - s_ultimo_rearme_ms)) / 1000));
            return ESP_ERR_INVALID_STATE;
        }
        s_ultimo_rearme_ms = ahora_ms;
        ESP_LOGW(TAG, "el portal esta a medias (pesado caido, ligero bien): "
                      "arranco solo el pesado");
        return arranca_pesado();
    }
    if (s_httpd || s_httpd_heavy) {
        ESP_LOGW(TAG, "el portal esta a medias (ligero=%s, pesado=%s): lo rearmo entero",
                 s_httpd ? "si" : "NO", s_httpd_heavy ? "si" : "NO");
        cfg_http_stop();
    }
    /* Inicializar BasicAuth: lee user/pass de NVS o genera default por MAC. */
    http_auth_init();
    mount_spiffs();
    httpd_handle_t server = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    /* Prioridad por debajo de LVGL (prio 4): el default del httpd es 5 y ahogaba
     * a la UI durante descargas grandes (.tar) -> el watchdog SW daba LVGL por
     * colgada (3/3) y forzaba reset. Con prio 3 LVGL siempre preempta al httpd.
     * Junto con el yield periodico en handle_tar_dir elimina la asfixia. */
    cfg.task_priority = 3;
    cfg.stack_size = 20480;  /* lv_snapshot en /captura renderiza toda la pantalla
                              * en la tarea del httpd; 8192 se desbordaba y colgaba */
    cfg.send_wait_timeout = 30;
    cfg.recv_wait_timeout = 30;
    cfg.max_open_sockets = 4;
    /* Con solo 4 sockets y recv_wait_timeout=30, los keep-alive del cliente (la
     * app sondea /api/state a 1 Hz, y basta abrir la web en el navegador para
     * sumar mas) se quedan ocupados hasta medio minuto. Sin purga LRU el httpd
     * RECHAZA la 5a conexion en vez de reciclar la mas vieja -> la app da
     * "sin conexion" a rachas aunque el P4 este perfectamente vivo. */
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 40;  /* 22 actuales (contados el 17-oct-2026) mas
                                 * margen. Estaba a 32: uno de margen. Ojo:
                                 * pasarse del tope hace que el registro falle EN
                                 * SILENCIO (no se comprueba el retorno), y la
                                 * pagina simplemente no responde. 2026-07-26. */
    cfg.max_resp_headers = 16;
    esp_err_t herr = httpd_start(&server, &cfg);
    if (herr != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start fallo: %s (no reboot)", esp_err_to_name(herr));
        return herr;
    }
    s_httpd = server;   /* publicar tras start exitoso */

    /* Segunda instancia, puerto PORTAL_HEAVY_PORT (8081: .tar/OTA/vigilancia).
     * Se arranca en su propia funcion para poder reintentarla sin tirar el
     * servidor ligero del 80 (ver el comentario de arranca_pesado). Si falla,
     * NO se aborta el portal: /api/state y la web siguen en el 80. */
    arranca_pesado();


    httpd_uri_t uri_root = { .uri = "/",    .method = HTTP_GET,  .handler = handle_root };
    registrar(server, &uri_root);

    httpd_uri_t uri_snapshot = { .uri = "/snapshot", .method = HTTP_GET, .handler = handle_snapshot };
    registrar(server, &uri_snapshot);

    httpd_uri_t uri_save = { .uri = "/save", .method = HTTP_POST, .handler = post_save };
    registrar(server, &uri_save);

    /* Actualizacion del firmware por Wi-Fi (ota_update.c). Con contrasena: deja
     * escribir el firmware entero, asi que no puede quedar abierta. */
    /* Aviso previo (la pagina lo pide antes de subir el fichero) */

    /* OTA de las CABINAS (5" y 3,5"), ver ota_pantalla.c. La info va en el
     * servidor LIGERO (80), como /api/state: es JSON pequeno y se pide al
     * entrar en la pantalla de actualizacion. La pagina para el movil, el
     * binario y la subida van en el PESADO (8081), como /ota y los .tar: mover
     * 2-4 MB por Wi-Fi no puede dejar mudo el portal. OJO: la info hashea los
     * .bin enteros (sha256 real) y eso cuesta un par de segundos; es la
     * excepcion conocida del 80. */
    httpd_uri_t uri_pantalla_info = { .uri = "/api/pantalla/info", .method = HTTP_GET, .handler = ota_pantalla_info };
    registrar(server, &uri_pantalla_info);

    // Register captive portal handlers BEFORE the catch-all!
    httpd_uri_t uri_generate_204 = { .uri = "/generate_204", .method = HTTP_GET, .handler = handle_captive_redirect };
    registrar(server, &uri_generate_204);

    httpd_uri_t uri_hotspot = { .uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = handle_captive_redirect };
    registrar(server, &uri_hotspot);

    httpd_uri_t uri_ncsi = { .uri = "/ncsi.txt", .method = HTTP_GET, .handler = handle_captive_redirect };
    registrar(server, &uri_ncsi);

    // Now register the catch-all static handler LAST
    httpd_uri_t uri_settime = { .uri = "/settime", .method = HTTP_POST, .handler = handle_settime };
    registrar(server, &uri_settime);
    httpd_uri_t uri_settime_get = { .uri = "/settime", .method = HTTP_GET, .handler = handle_settime };
    registrar(server, &uri_settime_get);
    httpd_uri_t uri_viaje_borrar = { .uri = "/data/viaje_borrar", .method = HTTP_POST, .handler = post_viaje_borrar };
    registrar(server, &uri_viaje_borrar);

    httpd_uri_t uri_capturas = { .uri = "/capturas", .method = HTTP_GET, .handler = handle_capturas };
    registrar(server, &uri_capturas);
    httpd_uri_t uri_captura = { .uri = "/captura", .method = HTTP_GET, .handler = handle_captura };
    registrar(server, &uri_captura);
    httpd_uri_t uri_dashboard = { .uri = "/dashboard", .method = HTTP_GET, .handler = handle_dashboard };
    registrar(server, &uri_dashboard);
    httpd_uri_t uri_keys = { .uri = "/keys", .method = HTTP_GET, .handler = handle_keys };
    registrar(server, &uri_keys);
    httpd_uri_t uri_api_state = { .uri = "/api/state", .method = HTTP_GET, .handler = handle_api_state };
    registrar(server, &uri_api_state);
    /* Nivel del termostato y media del congelador por nivel (13-dic-2026): JSON
     * pequeño, va al servidor ligero como /api/state. */
    httpd_uri_t uri_api_frigo_termo = { .uri = "/api/frigo/termo", .method = HTTP_GET, .handler = handle_api_frigo_termo };
    registrar(server, &uri_api_frigo_termo);
    httpd_uri_t uri_api_perf = { .uri = "/api/perf", .method = HTTP_GET, .handler = handle_api_perf };
    registrar(server, &uri_api_perf);
    /* /mirror y /mirror.bmp eliminados — la info ya está en otras vistas
     * (Dashboard, Logs, Keys). */
    httpd_uri_t uri_data = { .uri = "/data", .method = HTTP_GET, .handler = handle_data_index };
    registrar(server, &uri_data);
    /* Las graficas y sus CSV van en la instancia PESADA (8081), como los
     * .tar: leer y parsear un CSV de ~1,5 MB en la tarea del 80 dejaba mudo
     * /api/state durante segundos, que es justo lo que la pesada vino a
     * resolver (auditoria 15-sep-2026, 2.H10). Los enlaces de las paginas
     * apuntan ya a PORTAL_HEAVY_BASE; la app pide el CSV al 8081 desde la
     * 1.4.15. */
    /* La lista en JSON para la app (mismo puerto pesado que la pagina). OJO: no
     * choca con el comodin de vigilancia, que exige la barra detras. */
    httpd_uri_t uri_ausente = { .uri = "/ausente", .method = HTTP_GET, .handler = handle_ausente };
    registrar(server, &uri_ausente);
    httpd_uri_t uri_control = { .uri = "/control", .method = HTTP_POST, .handler = handle_control };
    registrar(server, &uri_control);
    /* Tambien por GET: la prueba de la salida de excedente se hace desde el
     * navegador del movil sin mas herramienta que la barra de direcciones
     * (el navegador pide usuario y clave y ya esta). */
    static httpd_uri_t uri_control_get = { .uri = "/control", .method = HTTP_GET, .handler = handle_control };
    registrar(server, &uri_control_get);
    /* Apuntes del satelite 3.5" (inicio/fin de viaje y, mas adelante, los
     * registros). Ver main/portal/config_server_viaje.c. */
    httpd_uri_t uri_viaje = { .uri = "/api/viaje", .method = HTTP_POST, .handler = handle_api_viaje };
    registrar(server, &uri_viaje);
    /* Silenciar una alarma desde la pantalla de cabina. Va en el httpd normal
     * (puerto 80) y no en el "pesado": tiene que atenderse al instante, no
     * esperar detras de una descarga de .tar o de una OTA. */
    httpd_uri_t uri_alarma = { .uri = "/api/alarma", .method = HTTP_POST, .handler = handle_api_alarma };
    registrar(server, &uri_alarma);
    /* Lista de viajes con su estado, y el historico con su nombre de verdad. */
    httpd_uri_t uri_viajes = { .uri = "/data/viajes", .method = HTTP_GET, .handler = handle_data_viajes };
    registrar(server, &uri_viajes);

    httpd_uri_t uri_static = { .uri = "/*",  .method = HTTP_GET,  .handler = handle_static };
    registrar(server, &uri_static);

    // 404 handler for captive portal
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, http_404_error_handler);

    ESP_LOGI(TAG, "HTTP config server running (with captive‐portal redirect)");

    // Start DNS server for captive portal (solo una vez: cada reactivacion
    // re-entraba aqui tirando el handle sin stop -> 2a task EADDRINUSE ->
    // zombie en recvfrom -> fuga de sockets)
    if (!s_dns) {
        dns_server_config_t dns_cfg = DNS_SERVER_CONFIG_SINGLE("*", "WIFI_AP_DEF");
        s_dns = start_dns_server(&dns_cfg);
    }

    return ESP_OK;
}
