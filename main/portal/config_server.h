// config_server.h
#pragma once

#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

// Deja en NVS una clave de AP valida y aleatoria (y migra las antiguas de
// fabrica). Llamar ANTES de ui_init(): Ajustes lee la clave una sola vez al
// arrancar y si no la mostraria desfasada. Necesita NVS ya inicializada.
void config_server_ensure_ap_password(void);

// Initialize & start Wi-Fi Soft-AP for configuration portal
esp_err_t wifi_ap_init(void);

// Cuantos dispositivos hay asociados al Soft-AP ahora mismo (0 si esta parado).
// Es una lectura de RAM (contador de eventos), segura desde la tarea de LVGL.
int config_server_ap_clientes(void);

// Nivel de senal (dBm, negativo) de la pantalla de cabina asociada a este AP,
// o 0 si no hay dato (cabina apagada, muda o no identificada). Es una lectura
// de RAM: la mide la tarea del vigilante del AP cada 10 s (el RPC al C6 no se
// puede hacer desde LVGL). Segura desde la tarea de LVGL.
int config_server_cabina_rssi(void);

// Mount SPIFFS and start HTTP config server
esp_err_t config_server_start(void);

// Lee las credenciales del portal web (Basic Auth) desde NVS, para mostrarlas
// en Ajustes -> Wi-Fi. Deja cadenas vacias si no hay.
void config_server_get_web_credentials(char *user, size_t ulen,
                                       char *pass, size_t plen);

// true si el servidor HTTP (portal web 192.168.4.1) esta activo ahora mismo.
// Sondear esto NO toca flash (solo comprueba un puntero), es seguro por tick.
bool config_server_is_running(void);

/* ¿Hay alguien mirando el portal AHORA? (23-nov-2026) Cuenta las peticiones con
 * credenciales de los ultimos 20 s que no sean de las cabinas (apuntes, alarmas
 * y firmware). Lo usa el icono de Wi-Fi de la barra: azul mientras hay alguien
 * dentro, verde cuando el portal esta libre. */
bool portal_hay_cliente(void);

// Aplica en CALIENTE el on/off del Wi-Fi guardado en NVS ("wifi"/"enabled"),
// sin reiniciar la placa. Solo ENCOLA el trabajo y vuelve al instante: lo
// ejecuta la tarea de ciclo de vida del portal, porque levantar la radio es un
// RPC al C6 por SDIO (con espera de hasta 2 s) y bloquear ahi al hilo de LVGL
// congelaria la UI. Seguro de llamar desde un callback de LVGL.
//
// OJO: apagar el Wi-Fi deja al display mini SIN telemetria (la recibe por UDP
// broadcast sobre este mismo AP).
void config_server_request_wifi_apply(void);

// Levanta el portal HTTP si estaba parado por el auto-off. Igual que la
// anterior: solo encola, no bloquea. Usar en vez de config_server_start()
// desde LVGL o desde handlers de evento (monta SPIFFS y lee NVS).
void config_server_request_start(void);
