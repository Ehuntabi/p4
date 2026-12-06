/* test_bombona_csv.c — el parser de bombonas.csv, en el PC.
 *
 * Lo que se vigila aqui es lo que no se ve en pantalla hasta que ya esta mal:
 * que la cabecera de CAMBIOS (fecha_hora,dias_de_la_anterior) no se confunda
 * con la de COMPRAS, que las columnas se busquen por nombre y no por posicion
 * (la cabina puede cambiar el orden), y que una fecha imposible no entre en el
 * historico. Compila con main/data/bombona_csv.c; sin SD, sin NVS, sin placa. */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdint.h>

#include "data/bombona_csv.h"

static int fallos;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FALLO: %s\n", msg); fallos++; } \
} while (0)

int main(void)
{
    bombona_csv_cabecera_t cab;
    bombona_compra_t c;

    /* 1) La cabecera normal de compras. */
    CHECK(bombona_csv_cabecera("fecha_hora,cuantas,moneda,precio", &cab),
          "la cabecera de compras se acepta");
    CHECK(cab.col_fecha == 0 && cab.col_cuantas == 1 && cab.col_moneda == 2 &&
          cab.col_precio == 3, "las columnas se encuentran por nombre");

    /* 2) El CSV de CAMBIOS no es de compras, aunque se llame igual. */
    CHECK(!bombona_csv_cabecera("fecha_hora,dias_de_la_anterior", &cab),
          "la cabecera de cambios NO se confunde con la de compras");

    /* 3) Columnas en otro orden (la cabecera sale de las claves del apunte). */
    CHECK(bombona_csv_cabecera("fecha_hora,precio,moneda,cuantas", &cab),
          "una cabecera reordenada se acepta");
    CHECK(bombona_csv_fila("2026-10-11 17:20:00,51.8,EUR,2", &cab, &c),
          "la fila reordenada se lee");
    CHECK(c.cuantas == 2 && c.precio > 51.7f && c.precio < 51.9f &&
          strcmp(c.moneda, "EUR") == 0, "los valores van a su columna");

    /* 4) Formato principal, con la hora. El CSV escribe el precio con punto
     * (csv_texto normaliza "25,90"); la coma decimal que teclea el usuario no
     * llega al fichero. */
    CHECK(bombona_csv_cabecera("fecha_hora,cuantas,moneda,precio", &cab), "cabecera base");
    CHECK(bombona_csv_fila("2026-10-11 17:20:00,1,EUR,25.90", &cab, &c),
          "precio con decimales");
    CHECK(c.precio > 25.8f && c.precio < 26.0f, "el precio se lee");

    struct tm tm_l;
    memset(&tm_l, 0, sizeof tm_l);
    tm_l.tm_year = 2026 - 1900; tm_l.tm_mon = 10 - 1; tm_l.tm_mday = 11;
    tm_l.tm_hour = 17; tm_l.tm_min = 20; tm_l.tm_isdst = -1;
    CHECK(c.epoch == (uint32_t)mktime(&tm_l), "la fecha se convierte al epoch local");

    /* 5) Sin precio: sigue siendo una compra (no se inventa un importe). */
    CHECK(bombona_csv_fila("2026-10-11 17:20:00,2,EUR,", &cab, &c),
          "fila con precio vacio");
    CHECK(c.cuantas == 2 && c.precio == 0.0f, "el precio vacio es 0, no basura");

    /* 6) Fechas y filas que NO son una compra. */
    CHECK(!bombona_csv_fila("fecha_hora,cuantas,moneda,precio", &cab, &c),
          "una cabecera en medio del fichero no es una compra");
    CHECK(!bombona_csv_fila("2026-02-31 10:00:00,1,EUR,20", &cab, &c),
          "el 31 de febrero se rechaza");
    CHECK(bombona_csv_fila("2026-10-11 17:20:00,1,EUR,20", &cab, &c),
          "una fila buena se acepta");

    /* 7) La fecha se comprueba tambien sola. */
    uint32_t e = 0;
    CHECK(bombona_csv_hora("2026-10-11 17:20:00", &e) && e > 1000000000u,
          "fecha buena");
    CHECK(!bombona_csv_hora("2026-10-11", &e), "sin hora no vale");
    CHECK(!bombona_csv_hora("2026-13-01 10:00:00", &e), "mes 13 no vale");
    CHECK(!bombona_csv_hora("1999-01-01 10:00:00", &e), "antes de 2001 no vale");
    CHECK(!bombona_csv_hora("fecha desconocida", &e), "texto no vale");

    /* 8) Sin cantidad ni precio no es una cabecera de compras. */
    CHECK(!bombona_csv_cabecera("fecha_hora,algo", &cab), "faltan las columnas");

    /* 9) Una fila del diario de CAMBIOS colada bajo la cabecera de compras (paso
     * de verdad con las tarjetas viejas, que compartian fichero) NO es una
     * compra: no trae dinero ni moneda. */
    CHECK(bombona_csv_cabecera("fecha_hora,cuantas,moneda,precio", &cab), "cabecera de compras");
    CHECK(!bombona_csv_fila("2026-10-11 17:20:00,62.0", &cab, &c),
          "una fila de cambios no se confunde con una compra");

    if (fallos) {
        printf("test_bombona_csv: %d FALLO(S)\n", fallos);
        return 1;
    }
    printf("test_bombona_csv: OK (cabecera por nombre, cambios no confundidos, "
           "precio decimal y fechas imposibles)\n");
    return 0;
}
