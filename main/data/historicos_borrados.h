#pragma once
/* LAPIDAS de los historicos: los apuntes que se han borrado A MANO (10-dic-2026).
 *
 * EL PROBLEMA QUE RESUELVEN. La NVS es la fuente y la tarjeta es la copia, pero
 * un borrado solo quitaba el apunte de la NVS y de los CSV de /sdcard/vehiculo. Su
 * fila puede seguir en el repostajes.csv/bombonas.csv DE UN VIAJE, y esa si se
 * lee: la importacion unica de los CSV (repostajes.c, bombonas.c) recorre
 * /sdcard/viajes entera. Asi que en una placa con la NVS vacia -- o al cambiar
 * la tarjeta de placa -- el apunte borrado volvia a entrar, con el gasto que el
 * duenno habia quitado.
 *
 * LA LAPIDA ES EL RECIBO DEL BORRADO: un par (tipo, epoch), que es la misma
 * clave con la que se deduplica al importar. Se guarda en la NVS (namespace
 * propio "hist_del", para que borrar estos blobs no toque los historicos) y
 * viaja en /sdcard/vehiculo/historicos.json con la clave "borrados" (version 2
 * del fichero), para que el borrado llegue tambien a la otra placa. TODOS los
 * caminos de importacion -- los dos del JSON y los dos de los CSV -- la
 * consultan antes de dar un apunte por bueno.
 *
 * LO QUE CUESTA, Y SE ACEPTA: la lista es CORTA (64 por tipo). Cuando se llena
 * se descarta la lapida mas ANTIGUA y se dice por el log, con su consecuencia:
 * ese apunte, si su fila sigue en el CSV de un viaje, podria resucitar. Se
 * prefiere eso a una lista sin tope en una NVS de 16 KB que no se puede
 * recortar luego sin dejar lapidas huerfanas en las otras placas.
 *
 * OJO CON EL ORDEN DEL ENUM: sus valores son el INDICE del array de la NVS y el
 * de la tabla de nombres. No reordenarlo sin migrar lo guardado. */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Cuantas lapidas se guardan por tipo antes de tirar la mas antigua. 64 es un
 * tope de dedazo, no de uso normal: borrar tres apuntes al mes son 5 anos. */
#define HIST_LAPIDAS_POR_TIPO 64

typedef enum {
    HIST_LAPIDA_REPOSTAJE      = 0,
    HIST_LAPIDA_BOMBONA_COMPRA = 1,
    HIST_LAPIDA_BOMBONA_CAMBIO = 2,
    HIST_LAPIDA_TIPOS          = 3,   /* lleva la cuenta; no es un tipo */
} hist_lapida_tipo_t;

/* Carga la lista de la NVS. La llama main.c al arrancar (antes de la
 * importacion de los historicos); las demas funciones la llaman si no se ha
 * hecho, asi que usarla sin init tampoco se salta lapidas. */
void historicos_borrados_init(void);

/* Apunta que el apunte (tipo, epoch) se ha borrado a mano y lo guarda en la
 * NVS. Silenciosa si ya estaba (un borrado repetido no ocupa dos sitios). Si la
 * lista esta llena se descarta la mas antigua y se avisa por el log.
 *
 * La llaman repostajes_borrar(), bombonas_compra_borrar() y
 * bombonas_cambio_borrar(), y la importacion del JSON al recibir las lapidas
 * de la otra placa. */
void historicos_borrados_anotar(hist_lapida_tipo_t tipo, uint32_t epoch);

/* ¿Ese apunte se borro a mano? Es la pregunta que hace TODA importacion antes
 * de meter un apunte en la NVS. */
bool historicos_borrados_esta(hist_lapida_tipo_t tipo, uint32_t epoch);

/* Copia las lapidas de un tipo (de la mas NUEVA a la mas vieja) en 'out' y
 * devuelve cuantas hay. Para exportarlas al JSON. */
int historicos_borrados_lista(hist_lapida_tipo_t tipo, uint32_t *out, int max);

/* Nombre del tipo en el JSON ("repostaje", "bombona_compra", "bombona_cambio")
 * y el camino de vuelta (HIST_LAPIDA_TIPOS si el texto no es de los nuestros). */
const char *historicos_borrados_nombre(hist_lapida_tipo_t tipo);
hist_lapida_tipo_t historicos_borrados_tipo(const char *nombre);

#ifdef __cplusplus
}
#endif
