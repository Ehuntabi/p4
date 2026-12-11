#pragma once
/* fs_publicar.h — publicar un fichero escrito en .tmp con su nombre bueno,
 * PUDIENDO PISAR el que ya hubiera.
 *
 * POR QUE EXISTE (11-dic-2026, lo cazo una prueba en placa). El patron
 * ".tmp + rename()" se usa en media docena de sitios de este proyecto, pero el
 * rename() de FatFs NO PISA EL DESTINO: si el fichero bueno ya existe, devuelve
 * FR_EXIST y no hace nada. En un ordenador ese mismo codigo funciona (POSIX
 * rename pisa), asi que la bateria de host no lo ve, y falla EN SILENCIO:
 *
 *   - historicos.json de la tarjeta dejaba de actualizarse en cuanto el fichero
 *     existia (el apunte borrado seguia en el JSON, y al cambiar de placa
 *     volvia). Se reintentaba cada 5 s, escribiendo un .tmp y fallando siempre.
 *   - la fila borrada del historico de repostajes/bombonas se quedaba en el CSV
 *     del vehiculo.
 *
 * El patron bueno (el que ya usaba publicar_resumen() para el cierre del viaje)
 * es: apartar el original a .bak, poner el nuevo, y solo entonces borrar el
 * respaldo; si el segundo paso falla, se devuelve el original a su sitio. En
 * ningun momento se queda sin fichero bueno.
 *
 * Casos:
 *   - destino NO existe (tarjeta nueva, primera vez): un solo rename, que en
 *     FAT es atomico.
 *   - destino existe: .bak aparte, rename del nuevo, borrar el .bak.
 *   - falla a medias: se restaura el original y se dice por el log. */
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Que ha pasado. Es un codigo y no un bool para que quien llama pueda decir en
 * SU log que paso (el modulo no lleva esp_log.h a proposito: asi compila en
 * host y se prueba con gcc, como el resto de la logica pura). */
typedef enum {
    FS_PUB_OK = 0,
    FS_PUB_SIN_TMP,        /* el .tmp no se puede abrir: NO se ha tocado nada */
    FS_PUB_NO_RENOMBRAR,   /* no habia destino y el rename fallo */
    FS_PUB_NO_APARTAR,     /* el bueno no se pudo apartar: se queda como estaba */
    FS_PUB_NO_PONER,       /* el nuevo no entro: se devolvio el original */
} fs_pub_resultado_t;

/* Publica [tmp] como [final]. Con un resultado distinto de FS_PUB_OK, [final]
 * se queda con lo que tenia (o sin existir si no existia) y el .tmp se borra
 * para no dejar basura. */
fs_pub_resultado_t fs_publicar_tmp(const char *tmp, const char *final);

/* El resultado en castellano, para el log de quien llama. */
const char *fs_publicar_texto(fs_pub_resultado_t r);

/* RECUPERACION de un corte a mitad (11-dic-2026, arbitraje): entre
 * rename(final,bak) y rename(tmp,final) hay un instante en el que `final` no
 * existe. Si se corta la corriente ahi, el fichero bueno se queda en .bak. Esta
 * funcion, si `final` no esta y `final.bak` si, lo devuelve a su sitio. Se llama
 * al arrancar (con la tarjeta ya montada) para el JSON y los dos CSV, y tambien
 * al principio de fs_publicar_tmp por si acaso. Devuelve true si ha recuperado
 * algo. */
bool fs_publicar_recuperar(const char *final);

#ifdef __cplusplus
}
#endif
