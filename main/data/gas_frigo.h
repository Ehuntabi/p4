#pragma once
/* Estimacion del gas consumido por el frigo, a partir de la onda de T_Aletas.
 *
 * El frigo trivalente, a gas, enciende y apaga el quemador por termostato. La
 * temperatura de aletas sube mientras el quemador esta encendido y baja cuando
 * se apaga. Contando el tiempo en ON (con la logica pura de
 * gas_frigo_logica.c) y descontando los ratos en 12 V (motor o excedente
 * solar) y 220 V, el consumo se estima con el dato del fabricante:
 *
 *     22,5 g/h de quemador encendido
 *
 * Se guarda un resumen diario en NVS (30 dias) con los segundos de quemador y
 * la temperatura exterior media del dia, para poder comparar invierno/verano.
 *
 * LIMITACIONES, que hay que decir en el manual y en la pantalla:
 *  - Solo cuenta mientras la P4 esta encendida (si se apaga, ese rato no se
 *    estima). No es un contador fiscal.
 *  - La deteccion tiene el error de muestreo: ~3 s por flanco en vivo (el CSV
 *    de 5 min solo se usa para el historico ya grabado).
 *  - Solo cuentan los tramos COMPLETOS (subida y bajada posterior). Un tramo
 *    que se queda encendido sin bajar no se suma, y si pasa de 3 h se descarta
 *    por implausible: con el gas de la nevera apagado las aletas suben al
 *    ambiente y antes se contaba como quemador (A8-N1, 07-dic-2026). El numero
 *    puede quedarse CORTO, nunca de mas por ese lado.
 *  - El 12 V por motor se detecta con el flag del DC-DC (dashboard_state) y el
 *    solar con frigo_solar_get_active(); el 220 V con el shore del NE185. Si
 *    alguno no esta disponible, se cuenta de mas: por eso el numero es
 *    "estimado". */

#include <stdint.h>
#include <stdbool.h>

#define GAS_FRIGO_DIAS 30
#define GAS_FRIGO_GH 22.5f          /* gramos/hora de quemador (fabricante) */

typedef struct {
    uint32_t fecha;                 /* YYYYMMDD local; 0 = sin hora */
    uint32_t on_seg;                /* segundos de quemador encendido */
    int32_t  ext_sum_dec;           /* suma de T_Exterior * 10 */
    uint16_t ext_n;                 /* muestras de exterior validas */
    uint16_t _pad;
} gas_dia_t;

typedef struct {
    float hoy_g;
    float ayer_g;
    float semana_g;                 /* ultimos 7 dias naturales con dato */
    float hoy_h;                    /* horas de quemador hoy */
    float ext_media;                /* exterior medio de hoy; solo si hay_ext */
    bool  hay_hoy;
    bool  hay_ayer;
    bool  hay_ext;
    bool  hay_sonda;                /* se ha visto alguna T_Aletas valida */
    bool  hay_datos;                /* hay algo que enseñar: sonda o historico */
} gas_frigo_resumen_t;

void gas_frigo_init(void);

/* Un sample del frigo. 't_aletas' y 't_exterior' en grados; 'electrico' =
 * el frigo va con 12 V (motor/solar) o 220 V, o sea que NO hay quemador. */
void gas_frigo_update(float t_aletas, float t_exterior, bool electrico);

/* Copia el resumen para la pantalla/portal (thread-safe). */
void gas_frigo_resumen(gas_frigo_resumen_t *out);

/* Dia concreto (YYYYMMDD), para la pantalla de Temperaturas al navegar por
 * dias pasados. false si no hay dato de ese dia. */
bool gas_frigo_dia(uint32_t fecha, gas_dia_t *out);
