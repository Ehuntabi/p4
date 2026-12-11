/* apunte_campos.c — ver apunte_campos.h: parseo y topes de los numeros de un
 * apunte a mano, sin LVGL, sin NVS y sin tarjeta (se prueba en host). */

#include "data/apunte_campos.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Mas largo que cualquier numero creible: corta antes de desbordar el buffer
 * del parser y devuelve false (un texto larguisimo no puede tumbar el apunte). */
#define NUMERO_TEXTO_MAX 24

bool apunte_numero(const char *texto, double *out)
{
    if (!texto || !out) return false;

    char buf[NUMERO_TEXTO_MAX];
    size_t k = 0;
    for (const char *p = texto; *p; p++) {
        char c = *p;
        if (c == ' ' || c == '\t') continue;      /* 104 , 12 tambien vale */
        if (c == ',') c = '.';                    /* la coma de aqui */
        if (k + 1 >= sizeof buf) return false;    /* no cabe: no es un numero */
        buf[k++] = c;
    }
    buf[k] = 0;
    if (k == 0) return false;

    errno = 0;
    char *fin = NULL;
    const double d = strtod(buf, &fin);
    /* fin != buf  -> algo se ha leido
     * *fin == 0   -> y TODO el texto era el numero (nada de "12abc")
     * errno == 0  -> ni desbordamiento ni basura (1e999 da ERANGE) */
    if (errno != 0 || !fin || fin == buf || *fin != 0) return false;
    if (!isfinite(d)) return false;

    *out = d;
    return true;
}

bool apunte_fecha_creible(unsigned long epoch)
{
    return (long long)epoch >= APUNTE_EPOCH_MIN;
}

bool apunte_campo_vale(apunte_campo_t campo, double v)
{
    if (!isfinite(v)) return false;
    switch (campo) {
        case APUNTE_CAMPO_IMPORTE: return v > 0.0 && v <= APUNTE_IMPORTE_MAX;
        case APUNTE_CAMPO_LITROS:  return v > 0.0 && v <= APUNTE_LITROS_MAX;
        case APUNTE_CAMPO_KM:      return v >= 0.0 && v <= APUNTE_KM_MAX;
        case APUNTE_CAMPO_PRECIO:  return v > 0.0 && v <= APUNTE_PRECIO_MAX;
        case APUNTE_CAMPO_CUANTAS:
            /* Entero de 1 a 99: 2,5 bombonas no existen, y el redondeo se hace
             * en el que llama (aqui solo se dice si el valor vale). */
            return v >= (double)APUNTE_CUANTAS_MIN && v <= (double)APUNTE_CUANTAS_MAX &&
                   v == (double)(long)v;
    }
    return false;
}

const char *apunte_campo_nombre(apunte_campo_t campo)
{
    switch (campo) {
        case APUNTE_CAMPO_IMPORTE:  return "El importe";
        case APUNTE_CAMPO_LITROS:   return "Los litros";
        case APUNTE_CAMPO_KM:       return "Los kilómetros";
        case APUNTE_CAMPO_PRECIO:   return "El precio";
        case APUNTE_CAMPO_CUANTAS:  return "Las bombonas";
    }
    return "El dato";
}

const char *apunte_campo_limite(apunte_campo_t campo)
{
    switch (campo) {
        case APUNTE_CAMPO_IMPORTE:
        case APUNTE_CAMPO_PRECIO:
            return "tiene que ser mayor que 0 y no pasar de 100.000";
        case APUNTE_CAMPO_LITROS:
            return "tienen que ser mayores que 0 y no pasar de 2.000";
        case APUNTE_CAMPO_KM:
            return "tienen que ser kilómetros, de 0 a 2.000.000";
        case APUNTE_CAMPO_CUANTAS:
            return "tienen que ser un número entero de 1 a 99";
    }
    return "no vale";
}
