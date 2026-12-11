/* apunte_archivo.c — ver apunte_archivo.h. Sin ESP-IDF ni stdio de ficheros:
 * solo texto que entra y texto que sale (se prueba en host). */

#include "data/apunte_archivo.h"

#include <stdio.h>
#include <string.h>

/* Un campo de texto va sin comas ni saltos (si los llevara, se cambian por un
 * espacio): una coma de mas descuadraria todas las columnas de esa fila. */
static void texto_limpio(char *out, size_t n, const char *in)
{
    size_t k = 0;
    if (!n) return;
    for (const char *p = in ? in : ""; *p && k + 1 < n; p++) {
        char c = *p;
        if (c == ',' || c == '\n' || c == '\r' || c == '"') c = ' ';
        out[k++] = c;
    }
    out[k] = 0;
}

/* Un numero que puede ser "no se anoto": 0 se escribe vacio, que en este
 * proyecto significa "no hay dato" (distinto de 0). */
static void numero(char *out, size_t n, double v, int decimales)
{
    if (!n) return;
    if (v <= 0.0) { out[0] = 0; return; }
    snprintf(out, n, "%.*f", decimales, v);
}

int apunte_archivo_fila(char *out, size_t n, const apunte_archivo_t *a)
{
    if (!out || n == 0 || !a || !a->fecha || !a->tipo) return -1;

    char tipo[32], moneda[8], importe[24], litros[24], km[24], precio[24];
    char cuantas[8];
    texto_limpio(tipo, sizeof tipo, a->tipo);
    texto_limpio(moneda, sizeof moneda, a->moneda);
    numero(importe, sizeof importe, a->importe, 2);
    numero(litros, sizeof litros, a->litros, 2);
    numero(km, sizeof km, a->km, 0);
    numero(precio, sizeof precio, a->precio, 2);
    if (a->cuantas) snprintf(cuantas, sizeof cuantas, "%u", a->cuantas);
    else cuantas[0] = 0;

    const int r = snprintf(out, n, "%s,%s,%s,%s,%s,%s,%s,%s\n",
                           a->fecha, tipo, importe, litros, km, cuantas, precio,
                           moneda);
    if (r < 0 || (size_t)r >= n) return -1;
    return r;
}

bool apunte_archivo_ya_esta(const char *contenido, size_t len,
                            const char *fecha, const char *tipo)
{
    if (!contenido || len == 0 || !fecha || !tipo || !fecha[0] || !tipo[0])
        return false;

    /* Se compara "fecha,tipo" al principio de cada linea: es lo que compone
     * apunte_archivo_fila() y no puede coincidir con la cabecera. */
    char clave[64];
    const int r = snprintf(clave, sizeof clave, "%s,%s,", fecha, tipo);
    if (r < 0 || (size_t)r >= sizeof clave) return false;
    const size_t nclave = (size_t)r;

    /* La PRIMERA linea es la cabecera: no se mira (si un dia una columna se
     * llamara como una fecha, no queremos que cuente como apunte). */
    const char *nl0 = memchr(contenido, '\n', len);
    size_t i = nl0 ? (size_t)(nl0 - contenido) + 1 : len;

    while (i + nclave <= len) {
        if (memcmp(contenido + i, clave, nclave) == 0) return true;
        const char *nl = memchr(contenido + i, '\n', len - i);
        if (!nl) break;
        i = (size_t)(nl - contenido) + 1;
    }
    return false;
}
