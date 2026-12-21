/* senso4s.h — parser puro del anuncio BLE de Senso4s Basic/Plus.
 *
 * Protocolo (documento oficial v1.0, 2025-09-08; ver tambien la integracion
 * Home Assistant ksanislo/senso4s_ble): el aparato emite cada 500 ms un
 * anuncio con company ID 0x09CC (o el antiguo 0x0059) y 12 bytes de datos:
 *   D1 [7:4] modelo/alertas: 0x8 = Basic; <0x8 = Plus con bits
 *            0x4=motion, 0x2=inclinacion, 0x1=temperatura.
 *   D1 [3:0] modo de uso 1..5 (1 BBQ, 2 camping, 3 caravana, 4 calefaccion,
 *            5 hogar). En Basic el modo caravana no existe.
 *   D2       nivel de gas en % (0..100), o codigo:
 *            0xFF sin calibrar/listo, 0xFE pilas agotadas, 0xFC error de
 *            configuracion, 0xF1..0xF7 alerta de arranque de ciclo.
 *   D3       no se usa.
 *   D4       bateria en % (0..100).
 *   D5       no se usa.
 *   D6..D11  MAC del aparato (para 0x0059 se contrasta con la direccion).
 *
 * Este fichero NO toca NimBLE, NVS ni LVGL: se prueba en el PC con
 * test/test_senso4s.c y lo llama el callback de anuncios de victron_ble.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SENSO4S_COMPANY_ID        0x09CC
#define SENSO4S_COMPANY_ID_LEGACY 0x0059

/* Alertas (mismos bits que los anuncios Plus; tambien en D2 0xF1..0xF7). */
#define SENSO4S_ALERTA_TEMPERATURA 0x01
#define SENSO4S_ALERTA_INCLINACION 0x02
#define SENSO4S_ALERTA_MOVIMIENTO  0x04

/* Codigos de error de D2. */
#define SENSO4S_ERROR_NINGUNO   0x00
#define SENSO4S_ERROR_SETUP     0xFC
#define SENSO4S_ERROR_BATERIA   0xFE
#define SENSO4S_ERROR_SIN_CAL   0xFF

typedef struct {
    bool    is_plus;
    int     level_pct;      /* 0..100; -1 si no hay lectura valida */
    uint8_t battery_pct;    /* 0..100 */
    uint8_t usage_mode;     /* 1..5 */
    uint8_t anomalies;      /* bits SENSO4S_ALERTA_* */
    uint8_t error_code;     /* SENSO4S_ERROR_* */
    uint8_t mac[6];         /* D6..D11 tal cual vienen en el anuncio */
} senso4s_adv_t;

/* Parsea manufacturer data (SIN el company ID, que se pasa aparte). [addr] es
 * la direccion del anunciante en el orden en que la da NimBLE; se usa para
 * validar los anuncios que solo traen el company ID antiguo 0x0059, que
 * comparte con otros productos Nordic. Devuelve false si no es un Senso4s. */
bool senso4s_parse_adv(uint16_t company_id, const uint8_t *data, size_t len,
                       const uint8_t addr[6], senso4s_adv_t *out);

#ifdef __cplusplus
}
#endif
