#pragma once
/* apunte_form.h — apuntar a mano un repostaje o una bombona DESDE LA P4.
 *
 * POR QUE EXISTE (11-dic-2026, lo pidio el duenno): el cuaderno de la cabina
 * solo sabe apuntar lo que pasa AHORA. Un repostaje del viaje de la semana
 * pasada, o la bombona que se compro de camino, se quedaban fuera del historico
 * para siempre. El portal y la app ya lo permitian desde el movil; esto es lo
 * mismo desde el propio panel, en el historico de repostajes y en el de
 * bombonas (boton "Anadir").
 *
 * Lo que se teclea acaba por el MISMO camino que el apunte del movil
 * (apunte_manual_guardar): la hoja del vehiculo en la tarjeta, el diario del
 * viaje y la NVS. Por eso el apunte sale en el historico de la P4, en Gastos y
 * viaja a la otra placa dentro de historicos.json.
 *
 * La escritura va en una TAREA propia: espera al cerrojo de la SD hasta 3 s y
 * aqui no se puede congelar la pantalla. El resultado se pinta al volver (error
 * en rojo dentro del formulario, o se cierra y se avisa). */
#include <stdbool.h>

#include "data/apunte_manual.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Abre el formulario modal. [on_guardado] se llama (una vez) cuando el apunte
 * se ha guardado de verdad, para que la pantalla de detras recargue la tabla.
 * Puede ser NULL. Solo hay un formulario a la vez: si ya esta abierto, no hace
 * nada. */
void ui_apunte_form_abrir(apunte_manual_tipo_t tipo, void (*on_guardado)(void));

/* Cierra el formulario si esta abierto. No guarda nada. */
void ui_apunte_form_cerrar(void);

/* true si el formulario esta abierto (p.ej. guardando, para no cerrar la
 * pantalla de detras). */
bool ui_apunte_form_abierto(void);

#ifdef __cplusplus
}
#endif
