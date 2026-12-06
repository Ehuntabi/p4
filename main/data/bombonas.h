#pragma once
#include <stdint.h>
#include <stdbool.h>

#include "data/bombona_csv.h"   /* bombona_compra_t: parser puro, probado en host */

#ifdef __cplusplus
extern "C" {
#endif

/* Registro de CAMBIOS de bombona, para saber cuanto dura cada una.
 *
 * Ojo con la distincion, que es el motivo de que esto exista: COMPRAR una
 * bombona es un gasto y ya lo apunta el cuaderno de la cabina ("bombona" en los
 * registros del viaje). CAMBIARLA es otra cosa y ocurre en otro momento --
 * puedes llevar una de repuesto meses en el hueco. Lo que mide la duracion es
 * el cambio, no la compra.
 *
 * Se guardan solo las fechas de cambio; la duracion de cada bombona es la resta
 * entre dos cambios consecutivos. Por eso la bombona EN CURSO no tiene duracion
 * todavia: se sabra cuando se cambie la siguiente. */

#define BOMBONAS_MAX 12   /* ~12 cambios de historico; a 2 meses cada una, 2 anos */

typedef struct {
    uint32_t cambios[BOMBONAS_MAX];  /* epoch de cada cambio, del mas VIEJO al mas nuevo */
    uint8_t  n;                      /* cuantos hay guardados */
} bombonas_t;

/* Carga lo guardado en NVS. Llamar una vez al arrancar. */
void bombonas_init(void);

/* Apunta un cambio de bombona AHORA. Devuelve false si el reloj todavia no
 * esta en hora (sin fecha buena, apuntarlo seria inventar un dato) o si no se
 * ha podido guardar. */
bool bombonas_cambio(void);

/* Copia el registro. Thread-safe. */
void bombonas_get(bombonas_t *out);

/* Deshace el ultimo cambio apuntado. Para el dedazo: si no se puede corregir,
 * un toque accidental estropea la estadistica para siempre. */
bool bombonas_deshacer(void);

/* Dias que lleva puesta la bombona actual, o -1 si no hay ningun cambio
 * apuntado todavia (o el reloj no esta en hora). */
int bombonas_dias_actual(void);

/* true si la bombona actual lleva MAS dias que la media de las anteriores, o
 * sea que por estadistica puede estar al caer. false si no hay media todavia
 * (hacen falta dos cambios) o si aun no ha llegado. */
bool bombonas_pasada(void);

/* Duracion media en dias de las bombonas YA terminadas, o -1 si aun no hay
 * ninguna terminada (hacen falta dos cambios para saber cuanto duro una). */
float bombonas_media_dias(void);

/* ── Historial de COMPRAS ──────────────────────────────────────────────────
 * Las compras las apunta el cuaderno de la cabina y llegan a la P4 como un
 * apunte "bombona", que se escribe en <carpeta>/bombonas.csv (la carpeta del
 * viaje, o /sdcard/vehiculo si llega sin viaje abierto). Aqui se LEEN todos
 * esos CSV para poder enseñar el historico en la P4.
 *
 * Se guardan las MAX mas recientes, ordenadas de la mas nueva a la mas vieja.
 * 'total' cuenta TODAS las encontradas, aunque no quepan, para que la pantalla
 * pueda decir "se ven las N mas recientes de M".
 *
 * OJO: hasta el 06-dic-2026 /sdcard/vehiculo/bombonas.csv lo compartian las
 * compras y el diario de CAMBIOS (bombonas_cambio), que ahora escribe
 * bombonas_cambios.csv. El lector sigue descartando la cabecera vieja por si la
 * tarjeta trae el fichero mezclado: ver bombona_csv.h. */
#define BOMBONAS_COMPRAS_MAX 40

typedef struct {
    bombona_compra_t v[BOMBONAS_COMPRAS_MAX];   /* de la mas nueva a la mas vieja */
    int  n;        /* cuantas hay en v */
    int  total;    /* cuantas se encontraron (>= n) */
    bool sd_ok;    /* false si no habia tarjeta o el bus estaba ocupado */
} bombonas_compras_t;

/* Lee el historico de compras de la SD. Tarda poco (unos pocos ficheros
 * pequenos) pero NO se debe llamar desde un callback de LVGL: toma el cerrojo
 * de la SD y, con la tarjeta mala, puede esperar. La pantalla lo llama desde
 * su tarea. */
void bombonas_compras_cargar(bombonas_compras_t *out);

#ifdef __cplusplus
}
#endif
