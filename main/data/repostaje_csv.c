/* repostaje_csv.c — parser puro de repostajes.csv. Ver repostaje_csv.h. */
#include "repostaje_csv.h"
#include "bombona_csv.h"     /* apunte_csv_hora(): mismo formato de fecha */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Igual que el parser de bombonas: los valores son fechas, numeros y una
 * moneda de 3 letras; los textos libres no llegan a este fichero. */
#define CAMPO_MAX 48

static void recorta(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\r' || s[n - 1] == '\n' ||
                 s[n - 1] == ' '  || s[n - 1] == '\t')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, strlen(s + i) + 1);
}

/* Parte la linea por comas. No se entrecomilla nada a proposito: csv_texto()
 * sustituye las comas de los valores por ';', asi que una coma es SIEMPRE
 * separador en estos CSV. */
static int parte(const char *linea, char campos[][CAMPO_MAX], int max)
{
    int n = 0;
    const char *p = linea;
    while (n < max) {
        const char *c = strchr(p, ',');
        size_t len = c ? (size_t)(c - p) : strlen(p);
        if (len >= CAMPO_MAX) len = CAMPO_MAX - 1;
        memcpy(campos[n], p, len);
        campos[n][len] = 0;
        recorta(campos[n]);
        n++;
        if (!c) break;
        p = c + 1;
    }
    return n;
}

static bool es_nombre(const char *campo, const char *nombre)
{
    return strcmp(campo, nombre) == 0;
}

/* Numero no negativo del CSV. La cabina teclea con coma ("12,50") pero el
 * portal normaliza a punto al escribir; se aceptan las dos por si la fila la
 * escribio una version vieja. Un valor fuera de rango se deja a 0 (no se
 * rechaza la fila entera: los demas campos siguen valiendo). */
static float numero_de_campo(const char *txt, double tope)
{
    if (!txt || !txt[0]) return 0.0f;
    char num[CAMPO_MAX];
    snprintf(num, sizeof num, "%s", txt);
    for (char *p = num; *p; p++) if (*p == ',') *p = '.';
    char *fin = NULL;
    double d = strtod(num, &fin);
    if (!fin || fin == num || !(d >= 0.0) || d > tope) return 0.0f;
    return (float)d;
}

/* Entero no negativo (km). Se lee como double y se redondea: la cabina manda
 * los km como texto de 6 cifras sin decimales, pero un POST a mano puede
 * mandar "1234.5" y no vale la pena rechazar la fila por eso. */
static uint32_t entero_de_campo(const char *txt, double tope)
{
    if (!txt || !txt[0]) return 0;
    char num[CAMPO_MAX];
    snprintf(num, sizeof num, "%s", txt);
    char *fin = NULL;
    double d = strtod(num, &fin);
    if (!fin || fin == num || !(d >= 0.0) || d > tope) return 0;
    return (uint32_t)(d + 0.5);
}

bool repostaje_csv_cabecera(const char *linea, repostaje_csv_cabecera_t *out)
{
    if (!linea || !out) return false;
    char campos[REPOSTAJE_CSV_MAX_COLS][CAMPO_MAX];
    int n = parte(linea, campos, REPOSTAJE_CSV_MAX_COLS);
    if (n < 2) return false;

    repostaje_csv_cabecera_t c = {
        .n_cols = n, .col_fecha = -1, .col_km = -1,
        .col_litros = -1, .col_importe = -1, .col_moneda = -1,
    };
    for (int i = 0; i < n; i++) {
        if (es_nombre(campos[i], "fecha_hora"))  c.col_fecha   = i;
        else if (es_nombre(campos[i], "km"))     c.col_km      = i;
        else if (es_nombre(campos[i], "litros")) c.col_litros  = i;
        else if (es_nombre(campos[i], "importe") ||
                 es_nombre(campos[i], "precio")) c.col_importe = i;
        else if (es_nombre(campos[i], "moneda")) c.col_moneda  = i;
    }

    /* Lo minimo para que esto sea un repostaje: la fecha y los dos numeros que
     * lo definen. Una cabecera de peajes (fecha_hora,importe,moneda) o de
     * bombonas (fecha_hora,cuantas,precio) no pasa por aqui. */
    if (c.col_fecha < 0 || c.col_litros < 0 || c.col_importe < 0) return false;
    *out = c;
    return true;
}

bool repostaje_csv_util(const repostaje_t *r)
{
    if (!r) return false;
    return r->epoch >= 1000000000u &&
           (r->litros > 0.0f || r->importe > 0.0f || r->km > 0);
}

bool repostaje_csv_fila(const char *linea, const repostaje_csv_cabecera_t *cab,
                        repostaje_t *out)
{
    if (!linea || !cab || !out) return false;
    char campos[REPOSTAJE_CSV_MAX_COLS][CAMPO_MAX];
    int n = parte(linea, campos, REPOSTAJE_CSV_MAX_COLS);
    if (n < 2 || cab->col_fecha < 0 || cab->col_fecha >= n) return false;
    /* Saltar una cabecera que aparezca en medio del fichero. */
    if (es_nombre(campos[cab->col_fecha], "fecha_hora")) return false;

    repostaje_t r;
    memset(&r, 0, sizeof r);
    if (!apunte_csv_hora(campos[cab->col_fecha], &r.epoch)) return false;

    if (cab->col_km >= 0 && cab->col_km < n)
        r.km = entero_de_campo(campos[cab->col_km], 2000000.0);
    if (cab->col_litros >= 0 && cab->col_litros < n)
        r.litros = numero_de_campo(campos[cab->col_litros], 2000.0);
    if (cab->col_importe >= 0 && cab->col_importe < n)
        r.importe = numero_de_campo(campos[cab->col_importe], 100000.0);
    if (cab->col_moneda >= 0 && cab->col_moneda < n) {
        size_t k = 0;
        for (const char *p = campos[cab->col_moneda];
             *p && k < sizeof(r.moneda) - 1; p++) {
            char ch = *p;
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9')) r.moneda[k++] = ch;
        }
        r.moneda[k] = 0;
    }

    if (!repostaje_csv_util(&r)) return false;
    *out = r;
    return true;
}
