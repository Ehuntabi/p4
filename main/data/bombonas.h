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

#define BOMBONAS_MAX 12   /* ~12 cambios; a 2 meses cada una, 2 anos. Lo que se
                           * cae del anillo sigue en vehiculo/apuntes.csv */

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

/* Apunta un cambio de bombona con una FECHA DADA (10-dic-2026): lo usa
 * historicos_sd.c al recuperar /sdcard/vehiculo/historicos.json de la tarjeta,
 * que puede traer cambios de otra placa y por tanto de cualquier dia.
 *
 * Mismo criterio que bombonas_cambio(): fecha creible, se adopta solo si la NVS
 * lo acepta (A2-05) y si el anillo esta lleno se va el mas antiguo -- pero aqui
 * la fecha no es "ahora", asi que se inserta EN SU SITIO (el anillo va del mas
 * viejo al mas nuevo). Devuelve true solo si era nueva y se ha guardado; false
 * si ya estaba (no duplica) o si no cabe por ser mas vieja que la mas antigua
 * guardada.
 *
 * A proposito NO escribe el CSV de cambios ni el diario del viaje: esos son el
 * registro de lo que ha pasado EN ESTA placa, y un apunte importado no se pulso
 * aqui (ademas, la tarjeta que trae el JSON ya tiene su propio diario). */
bool bombonas_cambio_poner(uint32_t epoch);

/* Como bombonas_cambio_poner(), pero para el importador de historicos_sd.c:
 * si el cambio entraba en el anillo y la NVS no lo pudo guardar, deja
 * *fallo_nvs = true y devuelve false. Asi el importador no lo confunde con
 * "ya estaba / demasiado viejo" y no reexporta el JSON borrandolo de la
 * tarjeta. */
bool bombonas_cambio_importar(uint32_t epoch, bool *fallo_nvs);

/* Copia el registro. Thread-safe. */
void bombonas_get(bombonas_t *out);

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
 * viaje, o /sdcard/vehiculo si llega sin viaje abierto).
 *
 * DESDE EL 06-DIC-2026 LA FUENTE ES LA NVS, no la tarjeta: cada compra que el
 * portal da por guardada se apunta tambien aqui (bombonas_compra_apuntar()), y
 * asi el historico sobrevive a cambiar la tarjeta. La primera vez que se abre
 * el historico tras actualizar se leen los CSV una sola vez y se vuelcan a la
 * NVS; a partir de ahi ya no se toca la tarjeta.
 *
 * Se guardan las MAX mas recientes, ordenadas de la mas nueva a la mas vieja. */
#define BOMBONAS_COMPRAS_MAX 40   /* a dos compras al ano, decadas */

typedef struct {
    bombona_compra_t v[BOMBONAS_COMPRAS_MAX];   /* de la mas nueva a la mas vieja */
    int  n;        /* cuantas hay en v */
    int  total;    /* = n; se conserva por compatibilidad con la pantalla */
    bool sd_ok;    /* false si fallo la importacion inicial de la tarjeta */
} bombonas_compras_t;

/* Apunta una COMPRA en la NVS. La llama el portal cuando el apunte "bombona"
 * ya esta guardado (tarjeta + totales). 'epoch' es la hora LOCAL del apunte,
 * la misma que la del CSV. Silenciosa si la fecha no es creible. */
/* Copia las compras de la NVS que hay en RAM, SIN leer la tarjeta. */
void bombonas_compras_copia(bombonas_compras_t *out);

/* ¿Esta esa compra en la NVS? Solo la copia en RAM (ver repostajes_tiene). */
bool bombonas_compra_tiene(uint32_t epoch);

bool bombonas_compra_apuntar(uint32_t epoch, unsigned cuantas, float precio,
                             const char *moneda);

/* Devuelve el historico de compras de la NVS. Si es la primera vez, importa
 * antes los CSV de la tarjeta. NO se debe llamar desde un callback de LVGL: la
 * importacion inicial toma el cerrojo de la SD y puede esperar. La pantalla lo
 * llama desde su tarea. */
void bombonas_compras_cargar(bombonas_compras_t *out);

/* Borra un CAMBIO de bombona del historico (NVS) por su fecha. El CSV de la
 * tarjeta NO se toca, a proposito: es el diario de lo que se pulso y
 * reescribirlo es mas peligroso que dejar una linea de mas. Lo pide el duenno
 * el 10-dic-2026: un apunte malo se quedaba para siempre.
 *
 * Deja una LAPIDA (ver historicos_borrados.h): el cambio borrado no puede
 * volver de la otra placa con la tarjeta. */
bool bombonas_cambio_borrar(uint32_t epoch);

/* Borra una COMPRA del historico (NVS) por su fecha, y su fila del
 * /sdcard/vehiculo/bombonas.csv si la tiene. Deja LAPIDA (tipo, epoch) para que
 * no vuelva desde el bombonas.csv DE UN VIAJE ni desde la otra placa: los CSV de
 * los viajes no se reescriben (son el diario de lo que paso), asi que la unica
 * forma de que un borrado aguante es que el borrado quede apuntado. */
bool bombonas_compra_borrar(uint32_t epoch);

/* Vuelve a leer los CSV de la tarjeta y SUMA a la NVS lo que falte (dedupe por
 * fecha). Existe porque la importacion de compras se hace una sola vez y, si el
 * viaje llego a la tarjeta despues, su compra no aparecia nunca (10-dic-2026).
 * Ya NO resucita lo borrado a mano: las compras que tienen lapida se saltan. */
bool bombonas_compras_reimportar(int *nuevas);

#ifdef __cplusplus
}
#endif
