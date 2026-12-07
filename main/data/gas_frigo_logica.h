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
 * Esto se prueba en el PC (test/test_gas_frigo_logica.c): es donde se cuelan
 * los fallos de histéresis, ruido y cambios de modo. */

#include <stdbool.h>

#define GAS_UMBRAL_C 2.0f   /* subida/bajada que cuenta como flanco del quemador */

typedef struct {
    bool  on;       /* estado actual del quemador */
    float min;      /* minimo desde el ultimo OFF */
    float max;      /* maximo desde el ultimo ON */
} gas_detector_t;

void gas_detector_init(gas_detector_t *d, float t_inicial);

/* Un sample. Devuelve true si el quemador esta encendido en este instante.
 * 'electrico' = el frigo va con 12 V o 220 V: no hay quemador, se fuerza OFF. */
bool gas_detector_paso(gas_detector_t *d, float t_aletas, bool electrico);
