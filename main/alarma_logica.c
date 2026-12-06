/* alarma_logica.c — maquina de estados pura de la alarma de nivel.
 * Ver alarma_logica.h (el porque y la tabla de tiempos). */
#include "alarma_logica.h"

#include <string.h>

void alarma_nivel_init(alarma_nivel_t *a)
{
    if (a) memset(a, 0, sizeof(*a));
}

void alarma_nivel_eval(alarma_nivel_t *a, bool condicion, bool noche,
                       uint32_t ahora_ms, bool *activa, bool *silenciada,
                       bool *pitido)
{
    if (!a) return;
    /* lv_tick_get() puede devolver 0 en el primer tick del arranque. Se
     * normaliza para que "0" siga significando "sin marca". */
    if (ahora_ms == 0) ahora_ms = 1;

    if (condicion) {
        a->salida_desde_ms = 0;
        if (a->entrada_desde_ms == 0) a->entrada_desde_ms = ahora_ms;
        if (!a->activa &&
            (ahora_ms - a->entrada_desde_ms) >= ALARMA_NIVEL_ENTRADA_MS) {
            a->activa = true;
        }
    } else {
        a->entrada_desde_ms = 0;
        if (a->activa) {
            /* La condicion ha dejado de cumplirse, pero el episodio NO se da
             * por terminado hasta que pasan 10 min: el chapoteo en el limite
             * no despeja la alarma ni borra el acuse. */
            if (a->salida_desde_ms == 0) a->salida_desde_ms = ahora_ms;
            if ((ahora_ms - a->salida_desde_ms) >= ALARMA_NIVEL_SALIDA_MS) {
                a->activa = false;
                a->silenciada = false;   /* episodio nuevo = vuelve a sonar */
                a->salida_desde_ms = 0;
                a->ultimo_pitido_ms = 0;
            }
        } else {
            /* Nunca ha estado activa: no hay nada que mantener ni que acusar. */
            a->salida_desde_ms = 0;
            a->silenciada = false;
        }
    }

    /* El acuse solo tiene sentido con el episodio activo. */
    if (!a->activa) a->silenciada = false;

    bool pitar = a->activa && !a->silenciada && !noche;
    bool pit = false;
    if (pitar) {
        if (a->ultimo_pitido_ms == 0 ||
            (ahora_ms - a->ultimo_pitido_ms) >= ALARMA_NIVEL_PITIDO_MS) {
            a->ultimo_pitido_ms = ahora_ms;
            pit = true;
        }
    } else {
        /* Silenciada o de noche: al volver a sonar (o al hacerse de dia) pita
         * enseguida, no cuando se cumplan los 5 min desde el ultimo pitido. */
        a->ultimo_pitido_ms = 0;
    }

    if (activa)     *activa     = a->activa;
    if (silenciada) *silenciada = a->silenciada;
    if (pitido)     *pitido     = pit;
}

void alarma_nivel_silenciar(alarma_nivel_t *a)
{
    if (!a || !a->activa || a->silenciada) return;
    a->silenciada = true;
    a->ultimo_pitido_ms = 0;
}

void alarma_nivel_alternar(alarma_nivel_t *a)
{
    if (!a || !a->activa) return;
    a->silenciada = !a->silenciada;
    a->ultimo_pitido_ms = 0;   /* al volver a sonar, ya */
}

bool alarma_nivel_activa(const alarma_nivel_t *a)
{
    return a ? a->activa : false;
}

bool alarma_nivel_silenciada(const alarma_nivel_t *a)
{
    return a ? a->silenciada : false;
}
