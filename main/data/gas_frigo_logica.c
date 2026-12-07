#include "gas_frigo_logica.h"

/* Una temperatura fuera de este rango es el centinela de "sin dato" (-127) o
 * una lectura corrupta (85 C es el power-on del DS18B20). No se usa. */
static bool temp_valida(float t) { return t >= -120.0f && t <= 125.0f; }

void gas_detector_init(gas_detector_t *d, float t_inicial)
{
    if (!d) return;
    d->on = false;
    d->min = temp_valida(t_inicial) ? t_inicial : 0.0f;
    d->max = d->min;
}

bool gas_detector_paso(gas_detector_t *d, float t_aletas, bool electrico)
{
    if (!d) return false;
    if (!temp_valida(t_aletas) || electrico) {
        /* Sin sonda o con 12 V/220 V: no hay quemador. Se reapunta el detector
         * al valor actual para que, al volver al gas, haga falta un flanco de
         * verdad y no cuente el calor residual del otro modo. */
        d->on = false;
        if (temp_valida(t_aletas)) d->min = d->max = t_aletas;
        return false;
    }
    if (!d->on) {
        if (t_aletas < d->min) d->min = t_aletas;
        if (t_aletas >= d->min + GAS_UMBRAL_C) {
            d->on = true;
            d->max = t_aletas;
        }
    } else {
        if (t_aletas > d->max) d->max = t_aletas;
        if (t_aletas <= d->max - GAS_UMBRAL_C) {
            d->on = false;
            d->min = t_aletas;
        }
    }
    return d->on;
}
