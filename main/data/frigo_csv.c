/* frigo_csv.c - el parser puro de una linea del registro del frigo.
 *
 * Ver la cabecera (frigo_csv.h) para el formato y para el porque de que viva
 * fuera de log_browser.c. Aqui no hay ESP-IDF: solo C, asi que se compila tal
 * cual en el PC (test/test_frigo_csv.c).
 */
#include "data/frigo_csv.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Tokeniza una linea CSV en hasta `max_campos` campos. Acepta campos vacios
 * ("a,,c"), que es como el datalogger deja una sonda sin dato. Modifica `linea`
 * in-place poniendo '\0' en las comas y quitando el salto de linea del final. */
static int split_csv(char *linea, char *campos[], int max_campos)
{
    int n = 0;
    char *p = linea;
    campos[n++] = p;
    while (*p && n < max_campos) {
        if (*p == ',') {
            *p = 0;
            campos[n++] = p + 1;
        }
        p++;
    }
    if (n > 0) {
        char *ultimo = campos[n - 1];
        size_t len = strlen(ultimo);
        while (len > 0 && (ultimo[len - 1] == '\n' || ultimo[len - 1] == '\r'))
            ultimo[--len] = 0;
    }
    return n;
}

/* "AAAA-MM-DD HH:MM:SS" -> hh:mm, leyendo los digitos por posicion (hora en
 * 11-12, ':' en 13, minuto en 14-15). Se comprueban los digitos y el separador,
 * o sea que un fichero raro se rechaza igual que con sscanf pero sin pagar
 * sscanf (una vez por linea). */
static bool parse_hhmm(const char *ts, int *hh, int *mm)
{
    if (!ts) return false;
    if (ts[11] < '0' || ts[11] > '9' || ts[12] < '0' || ts[12] > '9') return false;
    if (ts[13] != ':') return false;
    if (ts[14] < '0' || ts[14] > '9' || ts[15] < '0' || ts[15] > '9') return false;
    const int h = (ts[11] - '0') * 10 + (ts[12] - '0');
    const int m = (ts[14] - '0') * 10 + (ts[15] - '0');
    if (h > 23 || m > 59) return false;
    *hh = h;
    *mm = m;
    return true;
}

/* Nivel del termostato de la 9a columna. Se valida el rango: un valor que no sea
 * 0..4 se trata como "sin dato" (-1) en vez de meterse en la grafica. */
static int parse_termo(const char *campo)
{
    if (!campo || !*campo) return -1;
    char *fin = NULL;
    const long v = strtol(campo, &fin, 10);
    if (!fin || *fin != 0) return -1;
    if (v < 0 || v > 4) return -1;
    return (int)v;
}

bool frigo_csv_linea(const char *linea, frigo_log_entry_t *out)
{
    if (!linea || !out) return false;
    /* Copia: split_csv escribe sobre la linea, y la del llamante (log_browser)
     * se reutiliza para la siguiente. */
    char buf[256];
    const size_t n = strlen(linea);
    if (n >= sizeof buf) return false;   /* una linea asi no es del datalogger */
    memcpy(buf, linea, n + 1);

    char *campos[9] = {0};
    const int nf = split_csv(buf, campos, 9);
    if (nf < 5) return false;            /* ni siquiera las 5 columnas de siempre */
    if (!parse_hhmm(campos[0], &out->hh, &out->mm)) return false;   /* cabecera o basura */

    out->t_aletas = campos[1][0] ? strtof(campos[1], NULL) : NAN;
    out->t_congel = campos[2][0] ? strtof(campos[2], NULL) : NAN;
    out->t_exter  = campos[3][0] ? strtof(campos[3], NULL) : NAN;
    out->fan_pct  = campos[4][0] ? atoi(campos[4]) : 0;
    out->excedente_solar = (nf >= 6 && campos[5][0]) ? atoi(campos[5]) : 0;
    out->min_solar_hoy   = (nf >= 7 && campos[6][0]) ? atoi(campos[6]) : -1;
    out->gas_hoy_g       = (nf >= 8 && campos[7][0]) ? strtof(campos[7], NULL) : -1.0f;
    out->termo           = (nf >= 9) ? parse_termo(campos[8]) : -1;
    return true;
}
