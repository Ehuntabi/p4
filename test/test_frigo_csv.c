/* test_frigo_csv.c — el parser de una linea del registro del frigo, en el PC.
 *
 * Lo que se vigila aqui es lo que no se ve hasta que la grafica sale mal: que
 * las columnas del final (sol, gas y termostato) sean OPCIONALES (un CSV viejo
 * no las trae y no puede leerse como ceros), que el nivel del termostato solo
 * entre si es 0..4, y que la cabecera y las lineas rotas no cuenten.
 *
 * Compila con main/data/frigo_csv.c: sin SD, sin NVS y sin placa. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "data/frigo_csv.h"

static int fallos;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FALLO: %s\n", msg); fallos++; } \
} while (0)

static bool parse(const char *linea, frigo_log_entry_t *e)
{
    memset(e, 0xEE, sizeof *e);   /* basura: el parser tiene que rellenarlo todo */
    return frigo_csv_linea(linea, e);
}

int main(void)
{
    frigo_log_entry_t e;

    /* 1) La linea de ahora, con las nueve columnas. */
    CHECK(parse("2026-12-14 07:05:00,-18.5,-17.2,9.8,50,1,120,540.5,2", &e),
          "la linea completa se lee");
    CHECK(e.hh == 7 && e.mm == 5, "hh:mm del timestamp");
    CHECK(fabsf(e.t_aletas + 18.5f) < 0.01f, "T_Aletas");
    CHECK(fabsf(e.t_congel + 17.2f) < 0.01f, "T_Congelador");
    CHECK(fabsf(e.t_exter - 9.8f) < 0.01f, "T_Exterior");
    CHECK(e.fan_pct == 50, "fan_pct");
    CHECK(e.excedente_solar == 1, "excedente_solar");
    CHECK(e.min_solar_hoy == 120, "min_solar_hoy");
    CHECK(fabsf(e.gas_hoy_g - 540.5f) < 0.01f, "gas_hoy_g");
    CHECK(e.termo == 2, "termo");

    /* 2) Formato viejo de 5 columnas: las de despues NO son ceros. */
    CHECK(parse("2026-12-01 12:00:00,-20.0,-18.0,5.0,0", &e), "linea vieja de 5");
    CHECK(e.excedente_solar == 0, "sin columna de sol: 0");
    CHECK(e.min_solar_hoy == -1, "sin columna de sol: -1 (no 0)");
    CHECK(fabsf(e.gas_hoy_g + 1.0f) < 0.01f, "sin columna de gas: -1");
    CHECK(e.termo == -1, "sin columna de termostato: -1");

    /* 3) Ocho columnas (gas si, termostato no). */
    CHECK(parse("2026-12-01 12:00:00,-20.0,-18.0,5.0,0,0,0,12.0", &e),
          "linea de 8 columnas");
    CHECK(e.termo == -1, "8 columnas: termo sin dato");

    /* 4) Sondas sin dato: campos vacios -> NAN (el hueco de la grafica). */
    CHECK(parse("2026-12-01 12:00:00,,-18.0,,0,0,0,0,0", &e), "linea con huecos");
    CHECK(isnan(e.t_aletas), "T_Aletas vacia es NAN");
    CHECK(!isnan(e.t_congel), "T_Congelador si esta");
    CHECK(isnan(e.t_exter), "T_Exterior vacia es NAN");
    CHECK(e.termo == 0, "nivel 0 es valido y no es 'sin dato'");

    /* 5) El termostato solo admite 0..4; lo demas es "sin dato". */
    CHECK(parse("2026-12-01 12:00:00,0,0,0,0,0,0,0,4", &e) && e.termo == 4,
          "nivel 4");
    CHECK(parse("2026-12-01 12:00:00,0,0,0,0,0,0,0,5", &e) && e.termo == -1,
          "nivel 5 fuera de rango: -1");
    CHECK(parse("2026-12-01 12:00:00,0,0,0,0,0,0,0,-1", &e) && e.termo == -1,
          "-1 del CSV: sin dato");
    CHECK(parse("2026-12-01 12:00:00,0,0,0,0,0,0,0,", &e) && e.termo == -1,
          "columna vacia: sin dato");
    CHECK(parse("2026-12-01 12:00:00,0,0,0,0,0,0,0,x", &e) && e.termo == -1,
          "texto en el nivel: sin dato");
    CHECK(parse("2026-12-01 12:00:00,0,0,0,0,0,0,0, 3", &e) && e.termo == 3,
          "un espacio delante no rompe el nivel");

    /* 6) Lo que NO es una fila: cabecera, lineas cortas y timestamp roto. */
    CHECK(!parse("timestamp,T_Aletas,T_Congelador,T_Exterior,fan_pct,"
                 "excedente_solar,min_solar_hoy,gas_hoy_g,termo", &e),
          "la cabecera no cuenta como fila");
    CHECK(!parse("2026-12-01 12:00:00,-18.0", &e), "menos de 5 columnas: fuera");
    CHECK(!parse("", &e), "linea vacia: fuera");
    CHECK(!parse("2026-12-01,X:05:00,-18,0,0", &e), "timestamp roto: fuera");
    CHECK(!parse("2026-12-01 25:00:00,-18,0,0,0", &e), "hora 25: fuera");

    /* 7) Salto de linea de Windows: el ultimo campo no se lleva el \r. */
    CHECK(parse("2026-12-01 12:00:00,0,0,0,0,0,0,0,1\r\n", &e) && e.termo == 1,
          "CRLF al final");

    /* 8) Una linea absurdamente larga no se intenta (mejor un hueco que una
     * lectura a medias). */
    {
        char larga[400];
        memset(larga, 'x', sizeof larga - 1);
        larga[sizeof larga - 1] = 0;
        CHECK(!parse(larga, &e), "linea de 399 bytes: fuera");
    }

    if (fallos) {
        printf("test_frigo_csv: %d FALLOS\n", fallos);
        return 1;
    }
    printf("test_frigo_csv: OK\n");
    return 0;
}
