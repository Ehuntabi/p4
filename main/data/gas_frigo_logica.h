#pragma once
/* Logica PURA del estimador de gas del frigo (sin NVS, sin FreeRTOS, sin SD).
 *
 * El frigo trivalente, a gas, enciende y apaga el quemador por termostato. La
 * temperatura de aletas (T_Aletas) sube mientras el quemador esta encendido y
 * baja cuando se apaga: es una onda con mesetas. No se detecta por umbrales
 * absolutos (en invierno la onda esta mas baja), sino por CUANTO sube o baja
 * respecto al minimo/maximo desde el ultimo cambio:
 *
 *   - apagado: se guarda el minimo; si sube GAS_UMBRAL_C respecto a el, ON.
 *   - encendido: se guarda el maximo; si baja GAS_UMBRAL_C respecto a el, OFF.
 *
 * Asi vale igual con la onda de verano (30..50 C) que con la de invierno
 * (p. ej. 10..30 C). Las mesetas mantienen el estado. El estado se fuerza a OFF
 * mientras el frigo va con 12 V o 220 V (no hay quemador), y se reinicia el
 * minimo/maximo al valor actual para no contar el residual al cambiar de modo.
 *
 * SOLO CUENTAN LOS CICLOS CERRADOS (A8-N1, auditoria del 07-dic-2026). Con el
 * gas de la nevera apagado, las aletas se calientan al ambiente y una simple
 * subida de 2 C se colaba como quemador durante horas. Por eso el tramo ON no
 * se suma al nacer: se acumula en 'pendiente_ms' y solo se confirma cuando
 * llega una bajada REAL (cierre de ciclo). Si el tramo se fuerza a OFF por
 * 12 V/220 V o por perdida de la sonda, se DESCARTA. Y si dura mas de
 * GAS_TRAMO_MAX_MS (mas que cualquier ciclo del termostato) tambien se
 * descarta: seria calor ambiental, no quemador. El precio es quedarse corto
 * (un tramo que no llega a bajar no se cuenta), nunca contar de mas.
 *
 * Esto se prueba en el PC (test/test_gas_frigo_logica.c): es donde se cuelan
 * los fallos de histéresis, ruido y cambios de modo. */

#include <stdbool.h>
#include <stdint.h>

#define GAS_UMBRAL_C 2.0f   /* subida/bajada que cuenta como flanco del quemador */
/* Tope de plausibilidad de un tramo ON. Un ciclo real del termostato no dura
 * horas; por encima de esto se toma por calor ambiental (nevera apagada) y el
 * tramo no se cuenta aunque luego baje. */
#define GAS_TRAMO_MAX_MS (3u * 60u * 60u * 1000u)   /* 3 h */

typedef struct {
    bool     on;            /* estado actual del quemador */
    float    min;           /* minimo desde el ultimo OFF */
    float    max;           /* maximo desde el ultimo ON */
    uint32_t pendiente_ms;  /* ON de este tramo, a la espera de cierre real */
    uint32_t confirmado_ms; /* tramos ya cerrados, pendientes de recoger */
} gas_detector_t;

void gas_detector_init(gas_detector_t *d, float t_inicial);

/* Un sample. 'dt_ms' = tiempo desde el sample anterior (0 si hubo hueco y no
 * se debe contar). Devuelve true si el quemador esta encendido en este
 * instante. 'electrico' = el frigo va con 12 V o 220 V: no hay quemador, se
 * fuerza OFF y el tramo en curso se descarta. */
bool gas_detector_paso(gas_detector_t *d, float t_aletas, uint32_t dt_ms,
                       bool electrico);

/* Recoge los ms de quemador CONFIRMADOS (ciclos ya cerrados con su bajada) y
 * los pone a cero. Quien llama los suma a su contador del dia. */
uint32_t gas_detector_confirmado_ms(gas_detector_t *d);
