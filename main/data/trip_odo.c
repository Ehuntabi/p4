#include "trip_odo.h"

#include <math.h>
#include <string.h>

/* Metros entre dos posiciones. Equirectangular, igual que tenía
 * trip_computer.c: en tramos cortos el error es despreciable y se ahorra la
 * trigonometría pesada. */
static double metros_entre(double lat1, double lon1, double lat2, double lon2)
{
    const double GRADO_M = 111320.0;
    const double PI = 3.14159265358979323846;
    double dlat = (lat2 - lat1) * GRADO_M;
    double dlon = (lon2 - lon1) * GRADO_M * cos(lat1 * PI / 180.0);
    return sqrt(dlat * dlat + dlon * dlon);
}

void trip_odo_reset(trip_odo_t *o)
{
    if (!o) return;
    memset(o, 0, sizeof(*o));
}

trip_odo_resultado_t trip_odo_on_gps(trip_odo_t *o, bool fix, uint8_t satelites,
                                     double lat, double lon, time_t now)
{
    trip_odo_resultado_t r = { .evento = TRIP_ODO_NADA };
    if (!o) return r;

    if (!fix || satelites < TRIP_ODO_MIN_SATS) {
        /* No se tira el ancla: es justo el último punto bueno antes del túnel. */
        if (o->ancla) o->hueco = true;
        o->n_sin_fix++;
        return r;
    }

    if (!o->ancla) {
        o->lat = lat; o->lon = lon; o->t = now;
        o->ancla = true; o->hueco = false;
        return r;
    }

    long dt = (long)(now - o->t);
    double d = metros_entre(o->lat, o->lon, lat, lon);
    o->ult_d = d;
    r.metros = d;
    r.dt_s = dt;
    r.vel_media_kmh = (dt > 0) ? (d * 3.6 / (double)dt) : 0.0;

    if (!o->hueco && dt <= TRIP_ODO_GAP_MAX_S) {
        /* Tramo normal: los mismos filtros de siempre. */
        o->n_muestras++;
        if (d >= TRIP_ODO_MIN_M && d <= TRIP_ODO_MAX_SALTO_M) {
            r.evento = TRIP_ODO_SUMA;
        } else if (d > TRIP_ODO_MAX_SALTO_M) {
            o->n_salto++;
            r.evento = TRIP_ODO_SALTO;
        } else {
            /* Estacionado: no se suma NI se mueve el ancla, para no arrastrar
             * el ruido metro a metro. */
            o->n_parado++;
            r.evento = TRIP_ODO_PARADO;
            return r;
        }
    } else {
        /* Hueco (sin fix, o un silencio largo entre dos muestras válidas):
         * estimar por la recta entre el último punto bueno y este. */
        if (dt > 0 && dt <= TRIP_ODO_HUECO_MAX_S &&
            d >= TRIP_ODO_MIN_M && r.vel_media_kmh <= TRIP_ODO_VEL_MAX_KMH) {
            o->n_estimado++;
            o->m_estimado += d;
            r.evento = TRIP_ODO_ESTIMADO;
        } else {
            o->n_hueco++;
            r.evento = TRIP_ODO_HUECO;
        }
    }

    /* Un tramo normal descartado por salto, o un hueco, se re-ancla aquí. El
     * caso PARADO ya salió arriba sin tocar el ancla. */
    o->lat = lat; o->lon = lon; o->t = now;
    o->ancla = true; o->hueco = false;
    return r;
}
