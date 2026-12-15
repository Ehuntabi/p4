/* test_trip_odo.c — prueba del odómetro GPS en el PC (trip_odo.c).
 *
 * Cubre lo que no se puede probar en la placa sin conducir por un túnel:
 *  - los tramos normales suman, y el filtro de 15 m / 1 km sigue igual;
 *  - al perder el fix NO se tira el ancla;
 *  - al recuperarlo se suma la RECTA entre el último punto bueno y el primero
 *    nuevo (estimación del túnel), con los topes de 30 min y 150 km/h;
 *  - un hueco demasiado largo, uno demasiado corto o una media imposible no
 *    suman nada y re-anclan;
 *  - el ancla de un PARADO no se mueve.
 *
 * Corre en el PC:
 *     gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_trip_odo \
 *         test/test_trip_odo.c main/data/trip_odo.c -lm
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "data/trip_odo.h"

static int fallos;
#define COMPROBAR(cond, ...) do { \
    if (cond) printf("  ok   "); else { printf("  FALLO "); fallos++; } \
    printf(__VA_ARGS__); printf("\n"); } while (0)

/* Latitud (con lon=0) que cae a `m` metros al norte del origen. */
static double lat_m(double m) { return m / 111320.0; }

static trip_odo_resultado_t paso(trip_odo_t *o, bool fix, uint8_t sats,
                                 double metros, time_t t)
{
    return trip_odo_on_gps(o, fix, sats, lat_m(metros), 0.0, t);
}

int main(void)
{
    trip_odo_t o;
    trip_odo_resultado_t r;

    printf("test_trip_odo (estimación de túneles)\n");

    /* 1. Primer punto: ancla, no suma. */
    trip_odo_reset(&o);
    r = paso(&o, true, 8, 0.0, 1000);
    COMPROBAR(r.evento == TRIP_ODO_NADA && o.ancla, "primer fix: ancla sin sumar");

    /* 2. Tramo normal de 5 s y 25 m: suma. */
    r = paso(&o, true, 8, 25.0, 1005);
    COMPROBAR(r.evento == TRIP_ODO_SUMA && fabs(r.metros - 25.0) < 0.01,
              "tramo normal: suma 25 m");
    COMPROBAR(o.n_muestras == 1 && o.n_estimado == 0, "cuenta como muestra normal");

    /* 3. Parado (<15 m): no suma y el ancla no se mueve. */
    r = paso(&o, true, 8, 15.0, 1010);          /* desde 25 -> 15 = 10 m */
    COMPROBAR(r.evento == TRIP_ODO_PARADO && o.t == 1005,
              "ruido de 10 m: PARADO y ancla quieta");

    /* Al moverse de verdad cuenta desde el ancla vieja (25 m, t=1005). */
    r = paso(&o, true, 8, 100.0, 1015);
    COMPROBAR(r.evento == TRIP_ODO_SUMA && fabs(r.metros - 75.0) < 0.01,
              "tras el PARADO cuenta desde el ancla vieja");

    /* 4. Pérdida de fix: el ancla se conserva. */
    trip_odo_reset(&o);
    paso(&o, true, 8, 0.0, 2000);
    paso(&o, true, 8, 100.0, 2005);
    r = paso(&o, false, 0, 100.0, 2010);
    COMPROBAR(r.evento == TRIP_ODO_NADA && o.ancla && o.hueco,
              "sin fix: conserva el último punto bueno");
    r = paso(&o, true, 4, 500.0, 2020);          /* fix=true pero 4 sats */
    COMPROBAR(r.evento == TRIP_ODO_NADA && o.hueco,
              "pocos satélites también es hueco");

    /* 5. Túnel de 60 s: estima la recta de 1.000 m entre 100 y 1.100 m. */
    r = paso(&o, true, 8, 1100.0, 2065);
    COMPROBAR(r.evento == TRIP_ODO_ESTIMADO && fabs(r.metros - 1000.0) < 0.01,
              "túnel de 60 s: estima 1000 m");
    COMPROBAR(r.dt_s == 60 && r.vel_media_kmh > 59.9 && r.vel_media_kmh < 60.1,
              "dt y velocidad media del hueco");
    COMPROBAR(o.n_estimado == 1 && fabs(o.m_estimado - 1000.0) < 0.01,
              "acumula el contador de estimados");
    COMPROBAR(!o.hueco && o.ancla, "tras el hueco queda re-anclado");

    /* 6. El siguiente tramo normal suma desde el punto de salida. */
    r = paso(&o, true, 8, 1120.0, 2070);
    COMPROBAR(r.evento == TRIP_ODO_SUMA && fabs(r.metros - 20.0) < 0.01,
              "después del túnel sigue contando normal");

    /* 7. Sin aviso previo de fix, pero con un silencio de 40 s (>30): estima. */
    trip_odo_reset(&o);
    paso(&o, true, 8, 0.0, 3000);
    r = paso(&o, true, 8, 100.0, 3040);
    COMPROBAR(r.evento == TRIP_ODO_ESTIMADO && fabs(r.metros - 100.0) < 0.01,
              "silencio de 40 s entre fixes válidos: también estima");

    /* 8. Hueco de 1801 s (>30 min): no estima, re-ancla. */
    trip_odo_reset(&o);
    paso(&o, true, 8, 0.0, 4000);
    paso(&o, false, 0, 0.0, 4010);
    r = paso(&o, true, 8, 1000.0, 5801);
    COMPROBAR(r.evento == TRIP_ODO_HUECO && o.n_hueco == 1 && o.n_estimado == 0,
              "hueco de más de 30 min: no suma");
    r = paso(&o, true, 8, 1020.0, 5806);
    COMPROBAR(r.evento == TRIP_ODO_SUMA && fabs(r.metros - 20.0) < 0.01,
              "tras el hueco no estimable re-ancla bien");

    /* 9. Media de más de 150 km/h: no suma. 5 km en 60 s = 300 km/h. */
    trip_odo_reset(&o);
    paso(&o, true, 8, 0.0, 5000);
    paso(&o, false, 0, 0.0, 5005);
    r = paso(&o, true, 8, 5000.0, 5060);
    COMPROBAR(r.evento == TRIP_ODO_HUECO && o.n_hueco == 1,
              "media de 300 km/h: hueco descartado");

    /* 10. Hueco de solo 10 m: por debajo del umbral no suma. */
    trip_odo_reset(&o);
    paso(&o, true, 8, 0.0, 6000);
    paso(&o, false, 0, 0.0, 6005);
    r = paso(&o, true, 8, 10.0, 6060);
    COMPROBAR(r.evento == TRIP_ODO_HUECO && o.n_hueco == 1,
              "hueco de 10 m: no suma (ruido)");

    /* 11. Tramo normal de más de 1 km en 5 s: SALTO, y después re-ancla. */
    trip_odo_reset(&o);
    paso(&o, true, 8, 0.0, 7000);
    r = paso(&o, true, 8, 1001.0, 7005);
    COMPROBAR(r.evento == TRIP_ODO_SALTO && o.n_salto == 1,
              "salto normal de 1001 m en 5 s: se descarta");
    r = paso(&o, true, 8, 1021.0, 7010);
    COMPROBAR(r.evento == TRIP_ODO_SUMA && fabs(r.metros - 20.0) < 0.01,
              "después del salto re-ancla y sigue");

    /* 12. Reset limpia todo. */
    trip_odo_reset(&o);
    COMPROBAR(!o.ancla && !o.hueco && o.n_estimado == 0 && o.m_estimado == 0.0 &&
              o.n_hueco == 0, "reset deja el estado a cero");

    printf("\n%s\n", fallos ? "test_trip_odo: FALLOS" : "test_trip_odo: OK");
    return fallos ? 1 : 0;
}
