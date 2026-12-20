/* gastos_logica.h - Suma de gastos por mes desde los CSV del frigo... no: del
 * viaje. Logica PURA (sin ESP-IDF): la usan el portal (/api/gastos) y el test
 * del PC (test/test_gastos.c).
 *
 * QUE HACE. Los apuntes del cuaderno se guardan, ademas de en eventos.csv, en
 * una hoja por tipo: repostajes.csv, peajes.csv, pernoctas.csv, aguas.csv,
 * bombonas.csv, mantenimientos.csv, itvs.csv. Cada fila empieza por
 * "fecha_hora" y las demas columnas son las claves que manda la cabina. Aqui
 * se leen esas hojas y se suman los IMPORTES en el mes que toca, con la MISMA
 * aritmetica que totales_sumar_en() de config_server_viaje.c:
 *
 *   repostaje      importe                      -> gasoil (y litros)
 *   peaje          importe                      -> peajes
 *   pernocta       precio*unidades + extras     -> areas
 *   agua           precio_agua+grises+wc        -> agua
 *   bombona        precio                       -> gas
 *   mantenimiento  coste                        -> mantenimiento (averias y
 *                                                  revisiones)
 *   itv            precio                       -> itv
 *
 * El ITV va en su saco (y no dentro de mantenimiento como en el resumen del
 * viaje) porque el usuario lo quiere ver aparte: el CSV lo separa solo.
 *
 * MONEDAS: se suman sin convertir y se marca 'varias' si aparece mas de una.
 * Es lo mismo que hace el resumen del viaje: un total de euros con francos
 * parece bueno y no lo es.
 *
 * Formato de los CSV (ver csv_car()): sin comillas, las comas de los textos ya
 * vienen cambiadas por ';', una fila por linea. Por eso el troceado es simple
 * (respetando campos vacios, que significan "no se anoto", distinto de 0). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define GASTOS_MAX_MESES 240   /* 20 anios; si sale uno mas, se descarta */

typedef struct {
    char   mes[8];              /* "AAAA-MM" */
    double gasoil_e, gasoil_l;
    double peajes_e;
    double areas_e;
    double agua_e;
    double gas_e;               /* bombonas */
    double manten_e;            /* averias y revisiones */
    double itv_e;
    double km;                  /* km de los viajes de ese mes (contadores) */
    int    n_gasoil, n_peajes, n_areas, n_agua, n_gas, n_manten, n_itv;
} gasto_mes_t;

typedef struct {
    gasto_mes_t meses[GASTOS_MAX_MESES];
    int  n;
    char moneda[8];
    bool varias;
} gastos_t;

/* Deja el acumulador a cero. */
void gastos_init(gastos_t *g);

/* Suma UNA hoja entera (el fichero abierto, desde el principio). 'tipo' es el
 * nombre sin la 's' del fichero: "repostaje", "peaje", "pernocta", "agua",
 * "bombona", "mantenimiento", "itv". Devuelve false si el fichero esta vacio,
 * no tiene la cabecera esperada o el tipo no es conocido; una hoja valida sin
 * filas (p. ej. peajes.csv de un viaje sin peajes) devuelve true. */
bool gastos_sumar_tipo(gastos_t *g, const char *tipo, FILE *f);

/* Suma los km de un contadores.csv al mes que se le pasa ("AAAA-MM", el del
 * viaje). Usa la ULTIMA fila con "km" (el acumulado del viaje). */
void gastos_sumar_km(gastos_t *g, const char *mes, FILE *f);

/* Devuelve el mes con ese nombre (lo crea si no existe), o NULL si ya no
 * caben mas. */
gasto_mes_t *gastos_mes(gastos_t *g, const char *mes);

/* Ordena los meses por nombre (para el JSON). */
void gastos_ordenar(gastos_t *g);

/* ── Lo que se apunto a mano y NO llego al CSV (11-dic-2026) ────────────────
 *
 * Cuando la tarjeta falla, el apunte a mano se guarda en la NVS (que es la
 * fuente de verdad) pero no se puede escribir su fila en el CSV del vehiculo.
 * Gastos suma los CSV, asi que ese importe desaparecia del total hasta que
 * alguien reconstruyera el CSV.
 *
 * Estas dos mitades resuelven eso sin tocar la tarjeta: primero se apuntan los
 * epochs que SI estan en los CSV (gastos_epoch_visto), y despues se suman los
 * de la NVS que no se hayan visto (gastos_add_*). Funciones puras: se prueban
 * en host. */

#define GASTOS_MAX_EPOCHS 512

/* Guarda el epoch de una fila leida, para no contarla dos veces. false si ya
 * estaba (o si la lista esta llena: entonces se dice que no para que el que
 * llama lo cuente como "no visto" y no pierda el importe). */
bool gastos_epoch_visto(uint32_t *vistos, int *n, int max, uint32_t epoch);

/* ¿Esta ese epoch entre los vistos? */
bool gastos_epoch_esta(const uint32_t *vistos, int n, uint32_t epoch);

/* Suma al mes [mes] ("AAAA-MM") un repostaje o una compra de bombona que solo
 * estaba en la NVS. Mismo criterio que las filas del CSV: importe y litros
 * cuentan para gasoil, el precio de la bombona para gas. La moneda, igual. */
void gastos_add_repostaje(gastos_t *g, const char *mes, double importe,
                          double litros, const char *moneda);
void gastos_add_bombona(gastos_t *g, const char *mes, double precio,
                        const char *moneda);
