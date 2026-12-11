/* bombonas_export.c — junta los cambios y las compras de bombona en un CSV.
 * Ver bombonas_export.h: aqui no hay NVS, ni tarjeta, ni httpd, para que se
 * pueda probar en host. */

#include "data/bombonas_export.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* "YYYY-MM-DD HH:MM:SS" en hora local, que es como lo apunta la cabina y como
 * se teclea en el portal. Una fecha que no llega a 2001 (reloj sin poner) se
 * deja vacia: un 1970 en el historico parece un dato. */
static void pon_fecha(char *dst, size_t n, uint32_t epoch)
{
    if (n) dst[0] = 0;
    if (epoch < 1000000000u) return;
    time_t t = (time_t)epoch;
    struct tm tm;
    if (!localtime_r(&t, &tm)) return;
    strftime(dst, n, "%Y-%m-%d %H:%M:%S", &tm);
}

/* Mete la fila ya formateada y avanza. Devuelve false si no cabe ENTERA (y
 * entonces no escribe nada de ella). */
static bool meter(char *out, size_t n, size_t *pos, const char *fila, int rc)
{
    if (rc <= 0) return false;                      /* snprintf roto */
    const size_t len = (size_t)rc;
    if (*pos + len >= n) return false;              /* deja sitio al 0 final */
    memcpy(out + *pos, fila, len);
    *pos += len;
    out[*pos] = 0;
    return true;
}

size_t bombonas_export_csv(const bombonas_t *b,
                           const bombona_compra_t *compras, int nc,
                           char *out, size_t n, bool *cortado)
{
    if (cortado) *cortado = false;
    if (!out || n == 0) return 0;
    out[0] = 0;

    size_t pos = 0;
    if (!meter(out, n, &pos, BOMBONAS_EXPORT_CABECERA,
               (int)strlen(BOMBONAS_EXPORT_CABECERA))) {
        if (cortado) *cortado = true;               /* ni la cabecera cabe */
        return 0;
    }

    const int nb = b ? (int)b->n : 0;
    const int ncambios = nb < 0 ? 0 : (nb > BOMBONAS_MAX ? BOMBONAS_MAX : nb);
    const int ncompras = (compras && nc > 0) ? nc : 0;

    int ic = 0;   /* siguiente cambio */
    int ip = 0;   /* siguiente compra */
    while (ic < ncambios || ip < ncompras) {
        /* Los dos arrays vienen ordenados del mas viejo al mas nuevo. Si caen
         * el mismo dia, el cambio va primero: la bombona se puso antes de ir a
         * comprar la siguiente. */
        const bool toca_cambio = (ip >= ncompras) ||
            (ic < ncambios && (uint32_t)b->cambios[ic] <= compras[ip].epoch);

        char fecha[24];
        char fila[160];
        int rc;

        if (toca_cambio) {
            pon_fecha(fecha, sizeof fecha, b->cambios[ic]);
            /* Los dias que duro la bombona ANTERIOR: el cambio que se apunta
             * ahora es el que cierra la que estaba puesta. La primera del
             * historico no tiene duracion (no sabemos cuando empezo). */
            long dias = -1;
            if (ic > 0) dias = (long)((b->cambios[ic] - b->cambios[ic - 1]) / 86400u);
            if (dias >= 0) {
                rc = snprintf(fila, sizeof fila, "%s,cambio,%ld,,\n", fecha, dias);
            } else {
                rc = snprintf(fila, sizeof fila, "%s,cambio,,,\n", fecha);
            }
            ic++;
        } else {
            pon_fecha(fecha, sizeof fecha, compras[ip].epoch);
            rc = snprintf(fila, sizeof fila, "%s,compra,,%u,%s,%.2f\n",
                          fecha, (unsigned)compras[ip].cuantas,
                          compras[ip].moneda[0] ? compras[ip].moneda : "EUR",
                          (double)compras[ip].precio);
            ip++;
        }

        if (!meter(out, n, &pos, fila, rc)) {
            if (cortado) *cortado = true;
            break;
        }
    }
    return pos;
}
