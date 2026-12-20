#pragma once

/* Registro persistente del ultimo fallo de SD que enciende el triangulo rojo
 * del indicador (datalogger o escrituras del viaje). Vive en NVS, no en la SD:
 * si la tarjeta falla o se corta la alimentacion, el fallo sigue ahi para el
 * siguiente arranque.
 *
 * El modulo se llama desde la tarea de LVGL (el timer del icono SD), pero las
 * escrituras NVS las hace una tarea propia: no se mete flash en el render.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "datalogger.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Carga el registro anterior, lo deja en el log de arranque y crea la tarea
 * que persiste. Llamar una vez despues de nvs_flash_init() y antes de la UI. */
void sd_diag_init(void);

/* Handle de la tarea interna de guardado (para stack_watch). */
TaskHandle_t sd_diag_task_handle(void);

/* Observar el estado que pinta el icono SD. Llamar periodicamente (timer de
 * 1 s). Detecta la entrada/salida del triangulo rojo sin escribir en NVS en
 * cada llamada: solo en transiciones y con la causa nueva. */
void sd_diag_observar(datalogger_sd_estado_t estado_sd,
                      int fallos_datalogger,
                      uint32_t fallos_viaje);

/* Resumen de una linea para la pantalla ("Ult. fallo SD: ..."). Devuelve false
 * si todavia no hay ningun fallo registrado. */
bool sd_diag_resumen(char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
