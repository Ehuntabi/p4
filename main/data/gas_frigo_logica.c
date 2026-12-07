#include "gas_frigo_logica.h"

/* Una temperatura fuera de este rango es el centinela de "sin dato" (-127) o
 * una lectura corrupta. Y 85,0 C EXACTOS es el valor de power-on del DS18B20
 * (el registro de temperatura sale a 0x0550 = 85,0 al arrancar): no es una
 * temperatura de este montaje y se rechaza. El comentario ya lo decia, pero el
 * rango lo aceptaba; A2-06 (auditoria del 07-dic-2026) lo hace de verdad. */
static bool temp_valida(float t)
{
    if (t == 85.0f) return false;
    return t >= -120.0f && t <= 125.0f;
}

void gas_detector_init(gas_detector_t *d, float t_inicial)
{
    if (!d) return;
    d->on = false;
    d->min = temp_valida(t_inicial) ? t_inicial : 0.0f;
    d->max = d->min;
    d->pendiente_ms = 0;
    d->confirmado_ms = 0;
}

bool gas_detector_paso(gas_detector_t *d, float t_aletas, uint32_t dt_ms,
                       bool electrico)
{
    if (!d) return false;
    if (!temp_valida(t_aletas) || electrico) {
        /* Sin sonda o con 12 V/220 V: no hay quemador. Se reapunta el detector
         * al valor actual para que, al volver al gas, haga falta un flanco de
         * verdad y no cuente el calor residual del otro modo. El tramo en
         * curso se DESCARTA (A8-N1): no puede confirmarse con una bajada real
         * y sumarlo seria contar gas que no se ha gastado. */
        d->on = false;
        d->pendiente_ms = 0;
        if (temp_valida(t_aletas)) d->min = d->max = t_aletas;
        return false;
    }
    if (!d->on) {
        if (t_aletas < d->min) d->min = t_aletas;
        if (t_aletas >= d->min + GAS_UMBRAL_C) {
            d->on = true;
            d->max = t_aletas;
            d->pendiente_ms = 0;   /* tramo nuevo: a la espera de bajada real */
        }
    } else {
        /* El intervalo que acaba de pasar fue con el quemador encendido. */
        if (dt_ms) d->pendiente_ms += dt_ms;
        if (t_aletas > d->max) d->max = t_aletas;
        if (t_aletas <= d->max - GAS_UMBRAL_C) {
            /* Bajada REAL: el tramo ya se puede contar. Si duro mas de lo
             * plausible para el termostato, se descarta: con la nevera apagada
             * el ambiente tambien acaba bajando de noche, y eso no es gas. */
            if (d->pendiente_ms <= GAS_TRAMO_MAX_MS) {
                d->confirmado_ms += d->pendiente_ms;
            }
            d->on = false;
            d->min = t_aletas;
            d->pendiente_ms = 0;
        }
    }
    return d->on;
}

uint32_t gas_detector_confirmado_ms(gas_detector_t *d)
{
    if (!d) return 0;
    const uint32_t ms = d->confirmado_ms;
    d->confirmado_ms = 0;
    return ms;
}
