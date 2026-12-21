/* senso4s_estado.h — ultimo anuncio Senso4s valido, con marca de frescura.
 *
 * La P4 recibe los anuncios en la tarea NimBLE; el portal (httpd) y la UI
 * leen el resumen desde aqui. Hay un solo Senso4s "activo": el ultimo que
 * anuncie (la furgo lleva una bombona en uso). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "senso4s.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Un anuncio vale como "fresco" si se ha oido en este margen. El Senso4s
 * repite el mismo anuncio cada 500 ms aunque el dato no cambie; 60 s es
 * margen de sobra para un corte breve de radio y evita mostrar como actual
 * una lectura que ya no llega. */
#define SENSO4S_FRESCO_MS 60000u

typedef struct {
    bool     seen;          /* se ha oido al menos un anuncio valido */
    bool     fresh;         /* visto en los ultimos SENSO4S_FRESCO_MS */
    uint32_t age_s;         /* segundos desde el ultimo anuncio; 0 si nunca */
    char     mac[18];       /* "AA:BB:CC:DD:EE:FF" (D6..D11) */
    bool     plus;          /* modelo Plus (alertas activas) */
    int      level_pct;     /* 0..100; -1 si no hay lectura valida */
    uint8_t  battery_pct;   /* 0..100 */
    uint8_t  usage_mode;    /* 1..5 */
    uint8_t  anomalies;     /* bits SENSO4S_ALERTA_* */
    uint8_t  error_code;    /* SENSO4S_ERROR_* */
} senso4s_estado_t;

void senso4s_estado_init(void);

/* Aplica un anuncio ya parseado. Devuelve true si cambio algun dato visible
 * (y entonces lo registra en el log). Renueva la frescura siempre. */
bool senso4s_estado_aplicar(const senso4s_adv_t *adv);

/* Copia el estado actual. Si nunca se ha visto un anuncio, seen=false y
 * fresh=false; el resto queda a cero y level_pct=-1. */
void senso4s_estado_get(senso4s_estado_t *out);

#ifdef __cplusplus
}
#endif
