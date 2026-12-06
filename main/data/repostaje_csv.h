#pragma once
/* Parser PURO de las lineas de <carpeta>/repostajes.csv, el CSV donde la P4
 * apunta los REPOSTAJES que manda el cuaderno de la cabina.
 *
 * Vive aparte de repostajes.c a proposito: asi se prueba en el PC
 * (test/test_repostaje_csv.c) sin NVS, sin SD y sin FreeRTOS, que es donde se
 * cuelan los fallos de cabecera y de columnas.
 *
 * Formato de una fila (lo escribe config_server_viaje.c, csv_por_tipo):
 *   fecha_hora,moneda,importe,litros,km,calculado
 * La cabecera sale de las claves de "datos" EN EL ORDEN en que las manda la
 * cabina, asi que puede variar entre versiones; por eso las columnas se buscan
 * por NOMBRE y no por posicion. 'km' es del rediseno del 23-ago-2026: los
 * repostajes viejos no lo traen, y entonces se queda a 0 ("sin dato"), que no
 * es lo mismo que 0 km.
 *
 * NO se guarda el precio/litro del texto 'calculado': ese campo es una frase
 * ("1.459 EUR/L  -  9.8 L/100") pensada para la pantalla de la cabina, y
 * ademas puede venir de una version que lo formateara distinto. El precio por
 * litro bueno es importe/litros, que se calcula en la vista.
 *
 * La fecha del CSV esta en hora LOCAL, igual que la apunta la cabina. */

#include <stdbool.h>
#include <stdint.h>

#define REPOSTAJE_MONEDA_MAX   8   /* "EUR", "USD"... + NUL */
#define REPOSTAJE_CSV_MAX_COLS 20  /* mas columnas que estas no nos interesan */

typedef struct {
    uint32_t epoch;                          /* fecha/hora local del apunte */
    uint32_t km;                             /* 0 = el CSV no lo traia */
    float    litros;                         /* 0 = el CSV no lo traia */
    float    importe;                        /* 0 = el CSV no lo traia */
    char     moneda[REPOSTAJE_MONEDA_MAX];
} repostaje_t;

typedef struct {
    int n_cols;
    int col_fecha;      /* indice de "fecha_hora" */
    int col_km;         /* "km", o -1 */
    int col_litros;     /* "litros", o -1 */
    int col_importe;    /* "importe" / "precio", o -1 */
    int col_moneda;     /* "moneda", o -1 */
} repostaje_csv_cabecera_t;

/* ¿La linea es la CABECERA de repostajes? Exige fecha_hora, litros e importe:
 * asi no se confunde con la cabecera de otro tipo de apunte (peajes.csv,
 * bombonas.csv...) ni con la de eventos.csv del viaje. */
bool repostaje_csv_cabecera(const char *linea, repostaje_csv_cabecera_t *out);

/* Convierte una fila en un repostaje. false si no es una fecha buena, si la
 * linea es otra cabecera (puede haber una nueva en medio si la cabina cambio
 * los campos, ver csv_por_tipo) o si no trae NINGUN dato que enseñar. */
bool repostaje_csv_fila(const char *linea, const repostaje_csv_cabecera_t *cab,
                        repostaje_t *out);

/* ¿Hay algo que enseñar? (fecha buena y algun numero). La vista la usa para no
 * pintar filas vacias. */
bool repostaje_csv_util(const repostaje_t *r);
