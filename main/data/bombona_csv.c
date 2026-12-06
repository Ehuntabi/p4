/* bombona_csv.c — parser puro de bombonas.csv. Ver bombona_csv.h. */
#include "bombona_csv.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Un campo del CSV, ya sin espacios ni retorno de carro. 48 basta de sobra:
 * los valores son fechas, numeros y una moneda de 3 letras; los textos libres
 * no llegan a este fichero. */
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

/* Parte la linea por comas. Devuelve el numero de campos (hasta max). No se
 * entrecomilla nada a proposito: csv_texto() sustituye las comas de los
 * valores por ';', asi que una coma es SIEMPRE separador en estos CSV. */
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

/* Una sola implementacion para todos los CSV de apuntes: el formato lo
 * escribe el portal con strftime() identico para bombonas, repostajes, etc. */
bool apunte_csv_hora(const char *texto, uint32_t *epoch)
{
    if (!texto || !epoch) return false;
    int Y = 0, M = 0, D = 0, h = 0, m = 0, s = 0;
    int leidos = sscanf(texto, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &s);
    if (leidos < 5) return false;          /* sin hora: no vale como apunte */
    if (leidos == 5) s = 0;
    if (Y < 2001 || Y > 2100 || M < 1 || M > 12 || D < 1 || D > 31 ||
        h < 0 || h > 23 || m < 0 || m > 59 || s < 0 || s > 60) return false;

    /* mktime NORMALIZA las fechas imposibles (31 de febrero -> 3 de marzo) y
     * devuelve un epoch valido, asi que hay que comprobar el dia del mes
     * antes. Sin esto, una fila con la fecha mal tecleada entraba en el
     * historico como una compra mas, con la fecha corrida. */
    static const uint8_t dias[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int dm = dias[M - 1];
    if (M == 2 && ((Y % 4 == 0 && Y % 100 != 0) || Y % 400 == 0)) dm = 29;
    if (D > dm) return false;

    struct tm tm_l;
    memset(&tm_l, 0, sizeof tm_l);
    tm_l.tm_year = Y - 1900;
    tm_l.tm_mon  = M - 1;
    tm_l.tm_mday = D;
    tm_l.tm_hour = h;
    tm_l.tm_min  = m;
    tm_l.tm_sec  = s;
    tm_l.tm_isdst = -1;                    /* que decida la zona configurada */
    time_t t = mktime(&tm_l);
    /* 2001 otra vez: mktime devuelve -1 con una fecha imposible (31 de
     * febrero) y el epoch 0 con una que no se puede representar. */
    if (t < 1000000000L) return false;
    *epoch = (uint32_t)t;
    return true;
}

/* Alias historico: el parser de bombonas nacio antes que el generico y sus
 * pruebas usan este nombre. */
bool bombona_csv_hora(const char *texto, uint32_t *epoch)
{
    return apunte_csv_hora(texto, epoch);
}

static bool es_nombre(const char *campo, const char *nombre)
{
    return strcmp(campo, nombre) == 0;
}

bool bombona_csv_cabecera(const char *linea, bombona_csv_cabecera_t *out)
{
    if (!linea || !out) return false;
    char campos[BOMBONA_CSV_MAX_COLS][CAMPO_MAX];
    int n = parte(linea, campos, BOMBONA_CSV_MAX_COLS);
    if (n < 2) return false;

    bombona_csv_cabecera_t c = {
        .n_cols = n, .col_fecha = -1, .col_cuantas = -1,
        .col_moneda = -1, .col_precio = -1,
    };
    for (int i = 0; i < n; i++) {
        if (es_nombre(campos[i], "fecha_hora"))     c.col_fecha  = i;
        else if (es_nombre(campos[i], "cuantas") ||
                 es_nombre(campos[i], "bombonas"))  c.col_cuantas = i;
        else if (es_nombre(campos[i], "moneda"))    c.col_moneda = i;
        else if (es_nombre(campos[i], "precio") ||
                 es_nombre(campos[i], "importe"))   c.col_precio = i;
        /* El CSV de CAMBIOS es "fecha_hora,dias_de_la_anterior": si este campo
         * aparece, la linea es de cambios y NO es una cabecera de compras. */
        else if (es_nombre(campos[i], "dias_de_la_anterior")) return false;
    }

    /* Lo minimo para que una fila sea una compra: fecha y algo que medir
     * (cuantas o precio). Una cabecera con solo fecha_hora y otra cosa no se
     * usa: mejor no enseñar una compra inventada que enseñarla mal. */
    if (c.col_fecha < 0 || (c.col_cuantas < 0 && c.col_precio < 0)) return false;
    *out = c;
    return true;
}

bool bombona_csv_fila(const char *linea, const bombona_csv_cabecera_t *cab,
                      bombona_compra_t *out)
{
    if (!linea || !cab || !out) return false;
    char campos[BOMBONA_CSV_MAX_COLS][CAMPO_MAX];
    int n = parte(linea, campos, BOMBONA_CSV_MAX_COLS);
    if (n < 2 || cab->col_fecha < 0 || cab->col_fecha >= n) return false;
    /* Saltar una cabecera que aparezca en medio del fichero. */
    if (es_nombre(campos[cab->col_fecha], "fecha_hora")) return false;

    bombona_compra_t c;
    memset(&c, 0, sizeof c);
    if (!bombona_csv_hora(campos[cab->col_fecha], &c.epoch)) return false;

    c.cuantas = 1;
    if (cab->col_cuantas >= 0 && cab->col_cuantas < n &&
        campos[cab->col_cuantas][0]) {
        long v = strtol(campos[cab->col_cuantas], NULL, 10);
        if (v >= 1 && v <= 99) c.cuantas = (uint16_t)v;
    }

    if (cab->col_precio >= 0 && cab->col_precio < n &&
        campos[cab->col_precio][0]) {
        char num[CAMPO_MAX];
        snprintf(num, sizeof num, "%s", campos[cab->col_precio]);
        /* La cabina teclea "25,90": el CSV lo normaliza a "25.9" al escribirlo,
         * pero una version vieja o una fila a mano puede traer la coma. */
        for (char *p = num; *p; p++) if (*p == ',') *p = '.';
        char *fin = NULL;
        double d = strtod(num, &fin);
        if (fin && fin != num && d >= 0.0 && d < 100000.0) c.precio = (float)d;
    }

    if (cab->col_moneda >= 0 && cab->col_moneda < n) {
        size_t k = 0;
        for (const char *p = campos[cab->col_moneda];
             *p && k < sizeof(c.moneda) - 1; p++) {
            char ch = *p;
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9')) c.moneda[k++] = ch;
        }
        c.moneda[k] = 0;
    }

    /* Para que sea una COMPRA de verdad tiene que traer dinero o, al menos, la
     * moneda (una bombona de regalo). Esto es lo que descarta una fila del
     * diario de CAMBIOS que se hubiera colado bajo la cabecera de compras en
     * las tarjetas viejas (aquel fichero lo compartian los dos): lleva solo
     * fecha y dias, sin dinero ni moneda. */
    if (c.precio <= 0.0f && !c.moneda[0]) return false;

    *out = c;
    return true;
}
