/* termo_media.h — temperatura media del congelador por nivel de termostato.
 *
 * POR QUE (13-dic-2026, peticion del dueno): el frigo es trivalente y su
 * termostato es mecanico, con 4 LEDs (nivel 0..4). La P4 no tiene ninguna senal
 * suya, asi que el nivel se apunta A MANO desde la app (frigo_termo_set). Con
 * el nivel y la temperatura del congelador guardados muestra a muestra se puede
 * responder a "¿que temperatura media coge el congelador con este ajuste?" y
 * comparar ajustes (lo caro que sale cada nivel en gas).
 *
 * Se acumula por DIA local y por nivel, en RAM; el CSV del frigo guarda ademas
 * el nivel de cada muestra (columna `termo`) para poder analizarlo en el PC.
 * Este fichero es PURO (sin ESP-IDF): se prueba en host. */
#ifndef JOINT_TERMO_MEDIA_H
#define JOINT_TERMO_MEDIA_H

#include <stdbool.h>
#include <stdint.h>

#define TERMO_MEDIA_NIVELES 5   /* 0..4, los LEDs del termostato */

typedef struct {
    uint32_t n;        /* muestras validas de ese nivel */
    double   suma_tc;  /* suma de T_Congelador (para la media) */
    float    min_tc;
    float    max_tc;
    double   seg;      /* segundos acumulados en ese nivel */
    bool     hay;
} termo_media_nivel_t;

typedef struct {
    int dia;                                  /* dia local: (anyo)*1000 + yday */
    termo_media_nivel_t v[TERMO_MEDIA_NIVELES];
} termo_media_t;

/* Vacia el acumulador y lo pone en el dia indicado. */
void termo_media_reset(termo_media_t *t, int dia);

/* Anade una muestra al nivel `nivel` (0..4) del dia `dia`. Si el dia cambia, se
 * vacia primero. Ignora niveles fuera de rango, temperaturas imposibles
 * (< -120 = sonda sin dato, o >= 100) y acota dt_s a 0..60 (el frigo lee cada
 * 2 s; un dt enorme tras un paron no puede falsear las horas). */
void termo_media_anyade(termo_media_t *t, int dia, uint8_t nivel, float t_c, double dt_s);

/* Media/minimo/maximo/horas de un nivel. false si ese nivel no tiene muestras
 * (los punteros de salida pueden ser NULL). */
bool termo_media_nivel(const termo_media_t *t, uint8_t nivel,
                       float *media, float *min_c, float *max_c,
                       uint32_t *muestras, double *horas);

/* ── Instancia de la placa ────────────────────────────────────────────────
 * La alimenta frigo_update_cb (main.c) y la lee el portal. */
void termo_media_global_anyade(int dia, uint8_t nivel, float t_c, double dt_s);
void termo_media_global_get(termo_media_t *out);

#endif
