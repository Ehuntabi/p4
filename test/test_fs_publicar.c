/* test_fs_publicar.c — prueba en HOST el ".tmp -> nombre bueno".
 *
 * QUE SE COMPRUEBA:
 *  1. Destino que NO existe: se renombra y queda el contenido nuevo.
 *  2. Destino que YA existe: se pisa (esto en Linux lo haria hasta un rename a
 *     pelo; el valor de la prueba es que el patron .bak + rename + restaurar
 *     deja el fichero bueno y SIN .bak detras).
 *  3. Si el .tmp no existe, la funcion devuelve false y NO se pierde el bueno
 *     (que es lo que no puede pasar cuando el que publica es el cierre de un
 *     viaje o el JSON de la tarjeta).
 *  4. Un .bak que quedara de un intento anterior se reaprovecha y no se queda
 *     ahi.
 *
 * OJO: la trampa de verdad -- el rename() de FatFs NO pisa el destino, cuando
 * en POSIX si -- aqui NO se puede reproducir. Lo que fija esta prueba es el
 * contrato del ayudante; el fallo de usar rename() a pelo lo vigila
 * test/auditar.sh.
 */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "data/fs_publicar.h"

static int fallos = 0;
static int pruebas = 0;

static void ok(const char *que)
{
    pruebas++;
    printf("  ok    %s\n", que);
}

static void mal(const char *que, const char *detalle)
{
    pruebas++;
    fallos++;
    printf("  FALLO %s%s%s\n", que, detalle ? " -> " : "", detalle ? detalle : "");
}

static void escribir(const char *ruta, const char *txt)
{
    FILE *f = fopen(ruta, "w");
    if (!f) return;
    fputs(txt, f);
    fclose(f);
}

/* Contenido del fichero, o "" si no se puede abrir. */
static void leer(const char *ruta, char *out, size_t n)
{
    out[0] = 0;
    FILE *f = fopen(ruta, "r");
    if (!f) return;
    if (!fgets(out, (int)n, f)) out[0] = 0;
    fclose(f);
    out[strcspn(out, "\r\n")] = 0;
}

static int existe(const char *ruta)
{
    struct stat st;
    return stat(ruta, &st) == 0;
}

int main(void)
{
    /* Ficheros sueltos en /tmp (sin subdirectorio: un mkdir de mas no aporta
     * nada a lo que se prueba). Se borran antes por si quedo algo. */
    const char *tmp = "/tmp/joint_fs_pub_dato.txt.tmp";
    const char *fin = "/tmp/joint_fs_pub_dato.txt";
    const char *bak = "/tmp/joint_fs_pub_dato.txt.bak";
    remove(tmp);
    remove(fin);
    remove(bak);

    char buf[64];

    /* 1) Primera vez: no hay destino. */
    escribir(tmp, "nuevo1\n");
    if (fs_publicar_tmp(tmp, fin) == FS_PUB_OK) ok("sin destino: publica");
    else mal("sin destino: publica", fs_publicar_texto(fs_publicar_tmp(tmp, fin)));
    leer(fin, buf, sizeof buf);
    if (strcmp(buf, "nuevo1") == 0) ok("sin destino: el contenido es el nuevo");
    else mal("sin destino: contenido", buf);
    if (!existe(tmp)) ok("sin destino: no deja el .tmp");
    else mal("sin destino: .tmp", "sigue ahi");

    /* 2) Destino que YA existe: es el caso que en FatFs rompia. */
    escribir(tmp, "nuevo2\n");
    if (fs_publicar_tmp(tmp, fin) == FS_PUB_OK) ok("con destino: publica");
    else mal("con destino: publica", "no devuelve OK");
    leer(fin, buf, sizeof buf);
    if (strcmp(buf, "nuevo2") == 0) ok("con destino: PISA el de antes");
    else mal("con destino: contenido", buf);
    if (!existe(bak)) ok("con destino: no deja el .bak");
    else mal("con destino: .bak", "sigue ahi");
    if (!existe(tmp)) ok("con destino: no deja el .tmp");
    else mal("con destino: .tmp", "sigue ahi");

    /* 3) Un .tmp que no existe: no puede cargarse el fichero bueno. */
    escribir(fin, "bueno\n");
    const fs_pub_resultado_t r3 = fs_publicar_tmp("/tmp/joint_fs_pub_no_existe.tmp", fin);
    if (r3 == FS_PUB_SIN_TMP) ok("sin .tmp: dice que no esta y no toca nada");
    else mal("sin .tmp", fs_publicar_texto(r3));
    leer(fin, buf, sizeof buf);
    if (strcmp(buf, "bueno") == 0) ok("sin .tmp: el bueno sigue intacto");
    else mal("sin .tmp: contenido", buf);

    /* 4) Un .bak de un intento anterior no estorba y no se queda. */
    escribir(bak, "basura\n");
    escribir(tmp, "nuevo3\n");
    if (fs_publicar_tmp(tmp, fin) == FS_PUB_OK) ok(".bak viejo: publica igual");
    else mal(".bak viejo: publica igual", "no devuelve OK");
    leer(fin, buf, sizeof buf);
    if (strcmp(buf, "nuevo3") == 0) ok(".bak viejo: contenido bueno");
    else mal(".bak viejo: contenido", buf);
    if (!existe(bak)) ok(".bak viejo: se limpia");
    else mal(".bak viejo: se limpia", "sigue ahi");

    /* 4b) Corte entre los dos rename: el bueno se quedo en .bak y se recupera. */
    remove(fin);
    escribir(bak, "rescatado\n");
    if (fs_publicar_recuperar(fin)) ok("corte a mitad: recupera el .bak");
    else mal("corte a mitad: recupera el .bak", "devuelve false");
    leer(fin, buf, sizeof buf);
    if (strcmp(buf, "rescatado") == 0) ok("corte a mitad: el contenido es el respaldo");
    else mal("corte a mitad: contenido", buf);
    if (!existe(bak)) ok("corte a mitad: el .bak ya no esta");
    else mal("corte a mitad: el .bak sigue", "sobra");
    /* Y con el bueno en su sitio no toca nada. */
    escribir(fin, "bueno\n");
    escribir(bak, "viejo\n");
    if (!fs_publicar_recuperar(fin)) ok("con el bueno en su sitio: no hace nada");
    else mal("con el bueno en su sitio: no hace nada", "devuelve true");
    leer(fin, buf, sizeof buf);
    if (strcmp(buf, "bueno") == 0) ok("con el bueno en su sitio: lo deja igual");
    else mal("con el bueno en su sitio: contenido", buf);

    /* 5) Nombres vacios: no se inventa nada. */
    if (fs_publicar_tmp("", fin) == FS_PUB_SIN_TMP &&
        fs_publicar_tmp(tmp, "") == FS_PUB_SIN_TMP) {
        ok("nombres vacios: no publica");
    } else {
        mal("nombres vacios: no publica", "devuelve OK");
    }

    printf("\n%d pruebas de fs_publicar, %d fallos\n", pruebas, fallos);
    return fallos ? 1 : 0;
}
