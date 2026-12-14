#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOG_BROWSER_MAX_DATES   60
#define LOG_BROWSER_DATE_LEN    11   /* "YYYY-MM-DD" + NUL */

/* Rellena `dates_out` (orden ascendente) con las fechas YYYY-MM-DD encontradas
 * en `dir` como archivos YYYY-MM-DD.csv. Devuelve el numero de fechas. */
int  log_browser_list_dates(const char *dir,
                            char dates_out[][LOG_BROWSER_DATE_LEN],
                            int max);

/* Frigo: la entrada y el parser de UNA linea viven en data/frigo_csv.h/.c, que
 * es C puro y se prueba en el PC (test/test_frigo_csv.c). Aqui solo queda el
 * lector del fichero (SD, cerrojo del bus, fechas). */
#include "data/frigo_csv.h"

int  log_browser_load_frigo(const char *path,
                            frigo_log_entry_t *out, int max);

/* Bateria: entrada CSV "timestamp,source,mA,mA_max,mA_min,cV,pv_W". */
typedef struct {
    int     hh;
    int     mm;
    int32_t milli_amps;
    int32_t centi_volts;   /* 0 si el CSV no tiene columna de tension (formato viejo) */
} battery_log_entry_t;

/* Carga las BH_SRC_COUNT fuentes del CSV, cada una en su buffer: out[s] recibe
 * hasta `max` entradas de la fuente s y n_out[s] cuantas se leyeron. Un buffer
 * a NULL se salta (esa fuente no se parsea). Devuelve el total de entradas.
 *
 * OJO: tarda segundos (un dia son decenas de miles de lineas) y toma el cerrojo
 * de la SD. NO llamarla desde un callback de LVGL: con el cerrojo de LVGL
 * retenido >9 s el watchdog SW da la UI por congelada y reinicia la placa.
 * En la UI la llama bh_loader_task (main/ui.c). */
int  log_browser_load_battery(const char *path,
                              battery_log_entry_t *const *out, int max,
                              int *n_out);

/* true si la ULTIMA llamada a log_browser_list_dates/load_frigo/load_battery
 * se quedo a medias por un error real (tarjeta ocupada, open/read/cierre):
 * entonces lo devuelto es parcial y la pantalla lo marca como tal (#11 de la
 * auditoria SD del 12-dic-2026). Se reinicia al empezar cada llamada. Un
 * fichero que simplemente no existe (ENOENT) no es error. */
bool log_browser_hubo_error(void);

#ifdef __cplusplus
}
#endif
