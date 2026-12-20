#pragma once
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
/* HISTORICOS PORTABLES EN LA TARJETA: repostajes, compras de bombona y cambios
 * de bombona, en un JSON que viaja con la SD de una placa a otra.
 *
 * POR QUE (10-dic-2026): los tres historicos viven en la NVS de cada placa, y
 * los CSV de la tarjeta solo se importan UNA vez (ver repostajes.h y
 * bombonas.h). Al cambiar la tarjeta de placa -- o al grabar una placa nueva --
 * el historico que estaba en la NVS se quedaba en la placa vieja. Este fichero
 * es la copia que si viaja:
 *
 *   - `historicos_sd_exportar()` vuelca los tres historicos a
 *     /sdcard/vehiculo/historicos.json. Cada apunte o borrado de repostajes.c y
 *     bombonas.c pide la exportacion con `historicos_sd_pedir_exportar()`, y la
 *     tarea "hist_sd" reescribe el fichero en cuanto puede: asi sigue a la NVS
 *     sin que el duenno tenga que acordarse de nada.
 *   - `historicos_sd_importar()` SUMA a la NVS lo que traiga la tarjeta, sin
 *     duplicar (la clave es epoch + tipo de apunte). Se llama al arrancar,
 *     despues de montar la SD y de cargar la NVS, y tambien desde el portal.
 *
 * Forma exacta del fichero (version 2, 10-dic-2026). El epoch es el de siempre:
 * la hora LOCAL del apunte, la misma del CSV y de la NVS. NO se pasa a UTC a
 * proposito: el historico se enseña por dias locales y convertirlo lo cambiaria
 * de dia al cruzar husos, ademas de no cuadrar con el de la otra placa.
 *
 *   {"v":2,
 *    "repostajes":[{"epoch":1234567890,"km":124302,"litros":72.63,
 *                   "importe":119.04,"moneda":"EUR"}],
 *    "bombonas_compras":[{"epoch":1234567890,"cuantas":1,"precio":19.9,
 *                         "moneda":"EUR"}],
 *    "bombonas_cambios":[1234567890,1234567891],
 *    "borrados":[{"tipo":"repostaje","epoch":1234567888}]}
 *
 * "borrados" son las LAPIDAS: los apuntes que se han borrado a mano, de los
 * tipos "repostaje", "bombona_compra" y "bombona_cambio". Viajan para que el
 * borrado llegue a la otra placa y para que no vuelva desde el CSV de un viaje
 * (ver historicos_borrados.h). Un fichero v1 (sin esa clave) se lee como si la
 * lista estuviera vacia; siempre se escribe en v2.
 *
 * Nada de esto es imprescindible para arrancar: si la tarjeta falla, se avisa
 * en el log (y el portal contesta 500) y la pantalla sigue con la NVS. */

#include <stdbool.h>
#include <stddef.h>   /* size_t del buffer de historicos_sd_texto_json() */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Vuelca los tres historicos a /sdcard/vehiculo/historicos.json.
 *
 * Escritura ATOMICA: se escribe historicos.json.tmp y se publica con rename(),
 * todo bajo el cerrojo del bus SD (camera_sd_bus_lock(3000)), igual que
 * csv_quitar_fila() en repostajes.c. Un corte de corriente a medias deja el
 * fichero anterior intacto, nunca uno truncado.
 *
 * Devuelve false si no hay tarjeta usable, si no cabe el texto o si falla la
 * escritura/el rename. En ese caso la bandera de "hay cambios pendientes" se
 * queda puesta y la tarea de guardado lo reintenta cada 5 s. */
bool historicos_sd_exportar(void);

/* Lee /sdcard/vehiculo/historicos.json y SUMA a la NVS lo que falte, sin
 * duplicar (clave: epoch + tipo). *nuevas recibe cuantos apuntes se han
 * anadido (0 si el fichero no existe, que NO es un error: una tarjeta recien
 * formateada no tiene historicos).
 *
 * Respeta las LAPIDAS de las dos direcciones: se salta los apuntes borrados a
 * mano (aqui y en la importacion de los CSV), y las lapidas que traiga el
 * fichero se apuntan en esta placa y borran de su NVS el apunte que ya
 * estuviera. Ver historicos_borrados.h.
 *
 * Si tras importar hay apuntes nuevos o lapidas nuevas se reexporta, para que el
 * fichero quede completo tambien con lo que ya tenia esta placa.
 *
 * Devuelve false solo si la tarjeta falla de verdad (no montada, soltada, con
 * escrituras fallando, fichero ilegible o version que no se entiende): es lo
 * que el portal convierte en 500. */
bool historicos_sd_importar(int *nuevas);

/* Como fue la ULTIMA importacion, leido de la NVS (namespace "hist_sd"): *n
 * recibe cuantos apuntes trajo (0 si no habia nada) y *epoch cuando se hizo esa
 * recogida (0 si nunca se ha leido la tarjeta en esta placa).
 *
 * POR QUE EXISTE (10-dic-2026): hasta ahora el resultado de la importacion de
 * arranque solo salia por el log, o sea que el duenno se enteraba con el cable
 * puesto. Con esto la pantalla (Ajustes -> Autocaravana) puede enseñar
 * "Ultima recogida de la tarjeta: N apuntes (dd/mm HH:MM)" sin abrir la SD ni
 * volver a importar nada.
 *
 * No hace falta tarjeta ni cerrojo: son dos numeros de la NVS que
 * historicos_sd_importar() apunta al terminar (tambien cuando fueron 0). Si la
 * tarjeta fallo, NO se apunta: eso no es una recogida y la ultima buena se
 * conserva. El epoch es el del reloj del sistema (UTC); la pantalla lo pasa a
 * hora local. Se puede llamar desde cualquier tarea. */
void historicos_sd_ultima(int *n, uint32_t *epoch);

/* El JSON tal cual, para la descarga del portal (GET /data/historicos.json):
 * el contenido de /sdcard/vehiculo/historicos.json y, si el fichero no esta (o
 * esta vacio), el que se generaria ahora mismo con lo que hay en la NVS.
 *
 * OJO: generar NO es exportar. Aqui no se escribe en la tarjeta a proposito:
 * exportar reescribiria el fichero con la NVS de ESTA placa y borraria lo que
 * traiga de otra y aun no se haya importado (eso es /api/historicos/recuperar).
 *
 * *len recibe el tamano. El buffer lo libera quien llama con heap_caps_free().
 * NULL si no hay tarjeta usable y no se puede generar (el portal contesta 500). */
char *historicos_sd_texto_json(size_t *len);

/* Pide una exportacion DIFERIDA (bandera de "hay cambios" + aviso a la tarea
 * "hist_sd"). La llaman repostajes.c y bombonas.c despues de apuntar o borrar.
 *
 * No bloquea ni toca la tarjeta a proposito: quien apunta puede ser la tarea
 * del httpd ligero (un apunte de la cabina) o la de LVGL (un boton de esta
 * pantalla), y ninguna de las dos puede quedarse esperando a la SD ni pagar la
 * importacion unica de los CSV que pueden acabar haciendo los lectores del
 * historico. El fichero se reescribe en cuanto la tarea de guardado puede. */
void historicos_sd_pedir_exportar(void);

/* Handle de la tarea "hist_sd" (para stack_watch). */
TaskHandle_t historicos_sd_task_handle(void);

#ifdef __cplusplus
}
#endif
