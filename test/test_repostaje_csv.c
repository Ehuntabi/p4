/* test_repostaje_csv.c — el parser de repostajes.csv, en el PC.
 *
 * Lo que se vigila aqui es lo que no se ve en pantalla hasta que ya esta mal:
 * que la cabecera de OTRO tipo de apunte (peajes, bombonas) no se confunda con
 * la de repostajes, que las columnas se busquen por nombre y no por posicion
 * (la cabina manda los campos en el orden que quiere), que un repostaje viejo
 * sin km no invente 0 km, y que una fecha imposible no entre en el historico.
 * Compila con main/data/repostaje_csv.c y main/data/bombona_csv.c (de donde
 * sale el parser de fecha, que es el mismo para todos los apuntes). */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdint.h>

#include "data/repostaje_csv.h"

static int fallos;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FALLO: %s\n", msg); fallos++; } \
} while (0)

int main(void)
{
    repostaje_csv_cabecera_t cab;
    repostaje_t r;

    /* 1) La cabecera normal, en el orden en que la manda la cabina. */
    CHECK(repostaje_csv_cabecera("fecha_hora,moneda,importe,litros,km,calculado", &cab),
          "la cabecera de repostajes se acepta");
    CHECK(cab.col_fecha == 0 && cab.col_moneda == 1 && cab.col_importe == 2 &&
          cab.col_litros == 3 && cab.col_km == 4, "las columnas se encuentran por nombre");

    /* 2) Cabeceras de otros apuntes que NO son repostajes. */
    CHECK(!repostaje_csv_cabecera("fecha_hora,importe,moneda", &cab),
          "la cabecera de peajes NO se confunde con repostajes");
    CHECK(!repostaje_csv_cabecera("fecha_hora,cuantas,moneda,precio", &cab),
          "la cabecera de bombonas NO se confunde con repostajes");
    CHECK(!repostaje_csv_cabecera("fecha_hora,evento,detalle", &cab),
          "la cabecera de eventos.csv NO se confunde con repostajes");

    /* 3) Columnas en otro orden. */
    CHECK(repostaje_csv_cabecera("litros,km,fecha_hora,importe,moneda", &cab),
          "una cabecera reordenada se acepta");
    CHECK(repostaje_csv_fila("45.30,123456,2026-11-12 10:20:30,78.50,EUR", &cab, &r),
          "la fila reordenada se lee");
    CHECK(r.litros > 45.2f && r.litros < 45.4f, "litros en su columna");
    CHECK(r.km == 123456u, "km en su columna");
    CHECK(r.importe > 78.4f && r.importe < 78.6f, "importe en su columna");
    CHECK(strcmp(r.moneda, "EUR") == 0, "moneda en su columna");

    /* 4) El formato principal y la fecha local. */
    CHECK(repostaje_csv_cabecera("fecha_hora,moneda,importe,litros,km,calculado", &cab),
          "cabecera base");
    CHECK(repostaje_csv_fila("2026-11-12 10:20:30,EUR,78.5,45.3,123456,1.733 EUR/L", &cab, &r),
          "fila completa");
    struct tm tm_l;
    memset(&tm_l, 0, sizeof tm_l);
    tm_l.tm_year = 2026 - 1900; tm_l.tm_mon = 11 - 1; tm_l.tm_mday = 12;
    tm_l.tm_hour = 10; tm_l.tm_min = 20; tm_l.tm_sec = 30; tm_l.tm_isdst = -1;
    CHECK(r.epoch == (uint32_t)mktime(&tm_l), "la fecha se convierte al epoch local");

    /* 4b) El repostaje REAL que mando el dueno el 06-dic-2026, tal cual lo
     * escribe el portal: 104.12 EUR, 69 L, 125680 km -> 1,509 EUR/L. */
    CHECK(repostaje_csv_fila("2026-12-06 16:38:07,EUR,104.12,69,125680,1.509 EUR/L",
                             &cab, &r), "el repostaje real se lee");
    CHECK(r.km == 125680u, "el repostaje real: km");
    CHECK(r.litros > 68.99f && r.litros < 69.01f, "el repostaje real: litros");
    CHECK(r.importe > 104.11f && r.importe < 104.13f, "el repostaje real: importe");
    CHECK(r.importe / r.litros > 1.508f && r.importe / r.litros < 1.510f,
          "el repostaje real da 1,509 EUR/L");

    /* 5) Repostaje VIEJO, sin columna km: km a 0 (sin dato), no inventado. */
    repostaje_csv_cabecera_t viejo;
    CHECK(repostaje_csv_cabecera("fecha_hora,moneda,importe,litros", &viejo),
          "una cabecera sin km tambien vale");
    CHECK(repostaje_csv_fila("2026-05-01 08:00:00,EUR,60,40", &viejo, &r),
          "fila sin km");
    CHECK(r.km == 0u && r.litros > 39.9f && r.litros < 40.1f, "sin km no se inventa");

    /* 6) Campos vacios: los numeros a 0, la fila no se tira si queda algo. */
    CHECK(repostaje_csv_fila("2026-05-01 08:00:00,,,40,", &cab, &r),
          "litros sin importe ni km");
    CHECK(r.importe == 0.0f && r.litros > 39.9f, "lo que falta vale 0");
    CHECK(!repostaje_csv_fila("2026-05-01 08:00:00,,,,", &cab, &r),
          "una fila sin ningun dato no es un repostaje");
    CHECK(!repostaje_csv_fila("2026-05-01 08:00:00,EUR,0,0,0,", &cab, &r),
          "todo a cero tampoco");

    /* 7) Cabecera en medio del fichero (csv_por_tipo la reescribe si cambian
     * los campos): se salta, no se lee como una fila. */
    CHECK(!repostaje_csv_fila("fecha_hora,moneda,importe,litros,km", &cab, &r),
          "una cabecera en medio no es una fila");

    /* 8) Fechas imposibles o incompletas. */
    CHECK(!repostaje_csv_fila("2026-02-31 10:00:00,EUR,10,10,100", &cab, &r),
          "31 de febrero no vale");
    CHECK(!repostaje_csv_fila("2026-11-12,EUR,10,10,100", &cab, &r),
          "sin hora no vale");
    CHECK(!repostaje_csv_fila("2026-11-12 25:00:00,EUR,10,10,100", &cab, &r),
          "hora 25 no vale");

    /* 9) Valores fuera de rango: se dejan a 0, no se rechaza la fila entera. */
    CHECK(repostaje_csv_fila("2026-11-12 10:00:00,EUR,78.5,5000,123456,", &cab, &r),
          "litros absurdos no tiran la fila");
    CHECK(r.litros == 0.0f && r.importe > 78.4f, "el litro absurdo queda a 0");

    if (fallos) {
        printf("test_repostaje_csv: %d FALLO(S)\n", fallos);
        return 1;
    }
    printf("test_repostaje_csv: OK (cabecera por nombre, otros apuntes no "
           "confundidos, km opcional y fechas imposibles)\n");
    return 0;
}
