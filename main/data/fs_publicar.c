/* fs_publicar.c — ver fs_publicar.h: el rename() de FatFs no pisa el destino.
 *
 * Sin esp_log.h y sin nada de ESP-IDF a proposito: se compila y se prueba en
 * host con gcc (test/test_fs_publicar.c). El log lo pone quien llama, que es
 * quien sabe de que fichero habla. */

#include "data/fs_publicar.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

/* Sufijo del respaldo temporal. Corto: los nombres de aqui ya son largos
 * (/sdcard/vehiculo/historicos.json.bak), y FatFs admite 255 por componente. */
#define SUFIJO_BAK ".bak"

bool fs_publicar_recuperar(const char *final)
{
    if (!final || !final[0]) return false;
    char bak[256];
    if (snprintf(bak, sizeof(bak), "%s%s", final, SUFIJO_BAK) >= (int)sizeof(bak))
        return false;

    struct stat st;
    if (stat(final, &st) == 0) return false;      /* el bueno esta: nada que hacer */
    if (stat(bak, &st) != 0) return false;        /* tampoco hay respaldo */
    /* Se corto entre los dos rename: el bueno se quedo en .bak. */
    return rename(bak, final) == 0;
}

fs_pub_resultado_t fs_publicar_tmp(const char *tmp, const char *final)
{
    if (!tmp || !final || !tmp[0] || !final[0]) return FS_PUB_SIN_TMP;

    /* Si un intento anterior se corto entre los dos rename, se recupera antes de
     * nada (ver fs_publicar_recuperar). */
    fs_publicar_recuperar(final);

    struct stat st;
    if (stat(tmp, &st) != 0) return FS_PUB_SIN_TMP;

    if (stat(final, &st) != 0) {
        /* No existe todavia: un rename y listo (atomico en FAT). */
        if (rename(tmp, final) == 0) return FS_PUB_OK;
        remove(tmp);
        return FS_PUB_NO_RENOMBRAR;
    }

    char bak[256];
    if (snprintf(bak, sizeof(bak), "%s%s", final, SUFIJO_BAK) >= (int)sizeof(bak)) {
        /* Nombre imposible de respaldar: se intenta quitando el destino, que es
         * lo unico que queda. Menos seguro, pero mejor que no publicar. */
        remove(final);
        if (rename(tmp, final) == 0) return FS_PUB_OK;
        remove(tmp);
        return FS_PUB_NO_RENOMBRAR;
    }

    remove(bak);                      /* resto de un intento anterior */
    if (rename(final, bak) != 0) {    /* 1) apartar el original */
        remove(tmp);
        return FS_PUB_NO_APARTAR;
    }
    if (rename(tmp, final) != 0) {    /* 2) poner el nuevo */
        /* 3) devolver el original a su sitio. Si ESTO tambien falla, el bueno se
         * queda en el .bak: el proximo fs_publicar_recuperar() lo devuelve. */
        if (rename(bak, final) != 0) {
            remove(tmp);
            return FS_PUB_NO_PONER;
        }
        remove(tmp);
        return FS_PUB_NO_PONER;
    }
    /* 4) ya sobra el respaldo. Si no deja borrarse, el proximo intento lo
     * aparta otra vez y no rompe nada. */
    remove(bak);
    return FS_PUB_OK;
}

const char *fs_publicar_texto(fs_pub_resultado_t r)
{
    switch (r) {
        case FS_PUB_OK:           return "publicado";
        case FS_PUB_SIN_TMP:      return "no esta el .tmp (no se toca nada)";
        case FS_PUB_NO_RENOMBRAR: return "no se pudo renombrar";
        case FS_PUB_NO_APARTAR:   return "no se pudo apartar el bueno (se queda como estaba)";
        case FS_PUB_NO_PONER:     return "no entro el nuevo (se devolvio el original)";
    }
    return "fallo desconocido";
}
