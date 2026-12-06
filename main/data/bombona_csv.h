#pragma once
/* Parser PURO de las lineas de <carpeta>/bombonas.csv, el CSV donde la P4
 * apunta las COMPRAS de bombona que manda el cuaderno de la cabina.
 *
 * Vive aparte de bombonas.c a proposito: asi se prueba en el PC
 * (test/test_bombona_csv.c) sin NVS, sin SD y sin FreeRTOS, que es donde se
 * cuelan los fallos de cabecera y de columnas.
 *
 * OJO CON EL NOMBRE DEL FICHERO: hasta el 06-dic-2026 el CSV de COMPRAS (lo
 * escribe el portal al recibir un apunte) y el diario de CAMBIOS (lo escribia
 * bombonas_cambio() desde Ajustes) se llamaban igual en /sdcard/vehiculo y
 * compartian fichero. No tienen las mismas columnas: el de cambios es
 * "fecha_hora,dias_de_la_anterior". Los cambios van ahora a
 * bombonas_cambios.csv, pero una tarjeta vieja puede traer el fichero mezclado;
 * por eso el parser decide por la CABECERA y por el contenido de la fila, no
 * por el nombre: una cabecera sin precio ni cantidad se rechaza, y una fila sin
 * dinero ni moneda tampoco cuenta como compra.
 *
 * Formato de una compra (lo escribe config_server_viaje.c, csv_por_tipo):
 *   fecha_hora,cuantas,moneda,precio
 * La cabecera sale de las claves de "datos", asi que el ORDEN puede variar
 * entre versiones de la cabina; por eso se buscan las columnas por NOMBRE. Se
 * aceptan tambien los alias "bombonas" e "importe" de versiones viejas.
 *
 * La fecha del CSV esta en hora LOCAL, igual que la apunta la cabina. */

#include <stdbool.h>
#include <stdint.h>

#define BOMBONA_COMPRA_MONEDA_MAX 8   /* "EUR", "USD"... + NUL */
#define BOMBONA_CSV_MAX_COLS      16  /* mas columnas que estas no nos interesan */

typedef struct {
    uint32_t epoch;                            /* fecha/hora local del apunte */
    uint16_t cuantas;                          /* 1 si el CSV no la traia */
    float    precio;                           /* 0 si el CSV no lo traia */
    char     moneda[BOMBONA_COMPRA_MONEDA_MAX];
} bombona_compra_t;

typedef struct {
    int n_cols;
    int col_fecha;      /* indice de "fecha_hora", o -1 */
    int col_cuantas;    /* "cuantas" / "bombonas", o -1 */
    int col_moneda;     /* "moneda", o -1 */
    int col_precio;     /* "precio" / "importe", o -1 */
} bombona_csv_cabecera_t;

/* ¿La linea es una CABECERA de compras? Devuelve false para la cabecera del
 * registro de cambios y para cualquier linea que no sea una cabecera. */
bool bombona_csv_cabecera(const char *linea, bombona_csv_cabecera_t *out);

/* Convierte una fila de datos en una compra. false si no es una fecha buena o
 * si la linea es otra cabecera (el CSV puede tener una cabecera nueva en medio
 * si la cabina cambio los campos, ver csv_por_tipo). */
bool bombona_csv_fila(const char *linea, const bombona_csv_cabecera_t *cab,
                      bombona_compra_t *out);

/* "YYYY-MM-DD HH:MM:SS" en hora local -> epoch (>= 2001). false si no es una
 * fecha creible: un apunte con fecha inventada no puede ordenar el historico. */
bool bombona_csv_hora(const char *texto, uint32_t *epoch);

/* La MISMA funcion, con el nombre generico que usan los demas CSV de apuntes
 * (repostajes). El formato lo escribe el portal con strftime() igual para
 * todos, asi que se prueba una vez y sirve para todos. */
bool apunte_csv_hora(const char *texto, uint32_t *epoch);
