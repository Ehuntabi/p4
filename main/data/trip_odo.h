/* Odómetro del viaje por GPS, en C puro (se prueba en el PC).
 *
 * Guarda el último punto bueno y decide cuánto sumar en cada muestra. Si se
 * pierde el fix, el ancla NO se tira: al recuperarlo se suma la recta entre
 * el último punto bueno y el primero nuevo, como estimación conservadora del
 * tramo sin señal (un túnel recto, un parking cubierto). En una curva se queda
 * corta, pero nunca inventa una velocidad: la recta es cota inferior del
 * camino recorrido. Si el hueco es demasiado largo (más de 30 min) o la
 * distancia implica más de 150 km/h de media, no se suma nada.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define TRIP_ODO_MIN_SATS       5
#define TRIP_ODO_MIN_M          15.0     /* deriva parado / ruido del receptor */
#define TRIP_ODO_MAX_SALTO_M    1000.0   /* en un intervalo normal de 5 s */
#define TRIP_ODO_GAP_MAX_S      30       /* intervalo normal; más = hueco */
#define TRIP_ODO_HUECO_MAX_S    1800     /* 30 min: túneles y parkings cubiertos */
#define TRIP_ODO_VEL_MAX_KMH    150.0    /* cordura para la media del hueco */

typedef enum {
    TRIP_ODO_NADA = 0,   /* sin fix, o primer punto del viaje */
    TRIP_ODO_SUMA,       /* sumar los metros (tramo normal) */
    TRIP_ODO_ESTIMADO,   /* sumar los metros (recta al recuperar el fix) */
    TRIP_ODO_PARADO,     /* menos de 15 m: no se suma y el ancla no se mueve */
    TRIP_ODO_SALTO,      /* más de 1 km en un intervalo normal: no se suma */
    TRIP_ODO_HUECO,      /* hueco no estimable: no se suma y se re-ancla */
} trip_odo_evento_t;

typedef struct {
    bool    ancla;       /* hay un último punto bueno */
    bool    hueco;       /* desde el último punto bueno ha habido fallo de fix */
    double  lat, lon;
    time_t  t;
    uint32_t n_muestras; /* intervalos normales con fix */
    uint32_t n_parado;
    uint32_t n_salto;
    uint32_t n_hueco;    /* huecos que no se pudieron estimar */
    uint32_t n_sin_fix;  /* muestras sin fix o con pocos satélites */
    uint32_t n_estimado; /* huecos estimados por recta */
    double  ult_d;       /* última distancia medida, para el diagnóstico */
    double  m_estimado;  /* metros sumados por estimación */
} trip_odo_t;

typedef struct {
    trip_odo_evento_t evento;
    double metros;         /* distancia entre el ancla y esta muestra */
    long   dt_s;           /* segundos desde el ancla */
    double vel_media_kmh;  /* solo informativa para el log */
} trip_odo_resultado_t;

void trip_odo_reset(trip_odo_t *o);

/* Procesa una muestra del GPS. Es la única entrada del odómetro; los umbrales
 * y el estado viven aquí. Devuelve lo que hay que sumar (o el motivo de no
 * sumar) para que trip_computer.c lo registre. */
trip_odo_resultado_t trip_odo_on_gps(trip_odo_t *o, bool fix, uint8_t satelites,
                                     double lat, double lon, time_t now);
