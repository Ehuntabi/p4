#pragma once
/* bombonas_export.h — el CSV de /data/bombonas.csv, en una funcion pura.
 *
 * POR QUE ESTA APARTE (11-dic-2026): el endpoint lo generaba todo dentro del
 * handler, y eso no se puede probar sin placa. Aqui solo hay datos que entran y
 * texto que sale: ni NVS, ni tarjeta, ni httpd. Asi la mezcla de las dos
 * fuentes, la duracion de cada bombona y el formato de las fechas se prueban en
 * host (test/test_bombonas_export.c), que es donde se cazan los fallos de
 * verdad: un cambio de orden o una columna de mas no rompe la compilacion y en
 * la placa solo se ve abriendo el fichero.
 *
 * Columnas (las mismas siempre, para que lo abra una hoja de calculo):
 *
 *   fecha_hora,tipo,dias,cuantas,moneda,precio
 *   ...cambio,,,              -> un cambio: dias = los que duro la anterior
 *   ...compra,,N,EUR,19.90    -> una compra: dias vacio
 */

#include <stdbool.h>
#include <stddef.h>

#include "data/bombonas.h"      /* bombonas_t y bombona_compra_t (ambos puros) */

#ifdef __cplusplus
extern "C" {
#endif

/* La cabecera que lleva el fichero. Expuesta para que el test y quien consuma
 * el CSV no la escriban a mano. */
#define BOMBONAS_EXPORT_CABECERA "fecha_hora,tipo,dias,cuantas,moneda,precio\n"

/* Escribe el CSV completo en [out] (con su 0 final).
 *
 * - Los dos arrays tienen que venir ordenados del mas VIEJO al mas NUEVO; los
 *   cambios salen del anillo de la NVS y las compras del CSV de la tarjeta, y
 *   el llamador ya los deja asi (qsort en las compras).
 * - Si una fecha no es creible (epoch < 1e9) la fila sale con la fecha vacia:
 *   la columna queda vacia y la fila se sigue leyendo, que es mejor que
 *   inventarse un dia.
 * - Nunca escribe MEDIA fila: si la siguiente no cabe, para y lo dice con
 *   [cortado]. Devuelve los bytes escritos (sin contar el 0).
 */
size_t bombonas_export_csv(const bombonas_t *b,
                           const bombona_compra_t *compras, int nc,
                           char *out, size_t n, bool *cortado);

#ifdef __cplusplus
}
#endif
