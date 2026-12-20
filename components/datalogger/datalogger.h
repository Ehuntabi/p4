#pragma once
#include "esp_err.h"
#include "frigo.h"
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* 288 = 24 h a una muestra cada 5 min (14-dic-2026). Con 200 eran 16 h 40 min
 * y, sin tarjeta, se perdia lo mas viejo del dia. El anillo vive en PSRAM
 * (9,6 KB -> 13,8 KB; sizeof entry = 48 B), asi que no quita RAM interna. */
#define DATALOGGER_MAX_ENTRIES  288

/* Formato del CSV del frigo, en UN solo sitio: lo escriben el volcado a la SD
 * (datalogger_flush), el CSV de RAM que sirve el portal (datalogger_get_csv),
 * la cabecera de relleno del portal cuando no hay datos y el simulador; y lo
 * leen el visor del firmware, la app y el analizador del PC.
 *
 * El 13-sep-2026 la columna min_solar_hoy se anadio solo a uno de los dos
 * escritores: los ficheros de la tarjeta -- que son el log de verdad -- se
 * quedaron sin el dato, y ademas con una cabecera de seis columnas para filas
 * de siete. Con la cabecera y la fila definidas aqui, o cambian las dos o no
 * cambia ninguna.
 *
 * La columna nueva va SIEMPRE al final: los lectores que van por indice
 * (log_browser exige nf >= 5 y usa fields[0..5]) siguen funcionando igual.
 *
 * gas_hoy_g (08-dic-2026): gramos de gas estimados en el dia hasta esta
 * muestra, con el MISMO acumulador que enseña la pantalla de Temperaturas
 * (gas_frigo_resumen). Se repite en cada fila a proposito: el total del dia es
 * la ULTIMA fila, y asi el CSV de la tarjeta guarda el consumo diario mas alla
 * de los 30 dias de historico de la NVS. -1 = sin dato (reloj sin hora, o la
 * P4 acaba de arrancar). */
#define DATALOGGER_CSV_HEADER \
    "timestamp,T_Aletas,T_Congelador,T_Exterior,fan_pct,excedente_solar,min_solar_hoy,gas_hoy_g,termo\n"
#define DATALOGGER_CSV_ROW "%s,%s,%s,%s,%d,%d,%u,%.1f,%d\n"

typedef struct {
    char timestamp[24];
    float T_Aletas;
    float T_Congelador;
    float T_Exterior;
    uint8_t fan_percent;
    bool    excedente_solar;   /* 1 = frigo alimentado por excedente solar en esa muestra */
    uint16_t min_solar_hoy;    /* minutos acumulados hoy alimentado por solar (hasta esta muestra) */
    float   gas_hoy_g;         /* gramos de gas estimados hoy hasta esta muestra; -1 = sin dato */
    int8_t  termo;             /* nivel del termostato 0..4; -1 = sin apuntar */
                               /* (13-dic-2026: se apunta a mano desde la app) */
} datalogger_entry_t;

esp_err_t datalogger_init(void);

/* Metricas del volcado a la SD (para /api/perf): cuantas veces se ha volcado,
 * cuanto tardo el ultimo, el maximo visto y cuantos fallaron. */
#include <stdint.h>
uint32_t datalogger_volcados(void);
uint32_t datalogger_volcado_fallos(void);
int64_t  datalogger_ultimo_volcado_us(void);
int64_t  datalogger_max_volcado_us(void);
/* 'gas_hoy_g' = gramos de gas estimados hoy (gas_frigo_resumen); -1 si aun no
 * hay dato. Se guarda en la fila para que el consumo diario quede en la SD. */
esp_err_t datalogger_log(const frigo_state_t *frigo, float gas_hoy_g);
int datalogger_get_count(void);
const datalogger_entry_t *datalogger_get_entry(int index);
char *datalogger_get_csv(void);
/* true = se volco todo lo pendiente. */
bool datalogger_flush(void);

/* Handle de la tarea de vuelco a SD. Solo para la medicion de
 * uxTaskGetStackHighWaterMark (ver stack_watch.c) -- nadie mas la necesita. */
TaskHandle_t datalogger_flush_task_handle(void);

/* Cierra los ficheros y DESMONTA la tarjeta para poder sacarla sin corromperla.
 * Despues de esto no se escribe mas hasta reiniciar. */
esp_err_t datalogger_close_sd(void);

/* true si la tarjeta sigue montada. */
bool datalogger_sd_montada(void);

/* true cuando datalogger_init() ya intento el montaje (aunque fallara). La UI
 * arranca antes de init_sd_rtc_frigo(); el diagnostico de sd_diag usa esto
 * para no confundir "aun no se ha montado" con "no monto". */
bool datalogger_sd_init_done(void);

/* --- Estado de la tarjeta, para AVISAR en pantalla ---------------------------
 *
 * Antes esto solo salia por el log serie: si la tarjeta no montaba al arrancar,
 * o si empezaba a fallar al escribir, la sesion se quedaba sin registro (CSV del
 * frigo, historicos, logs) y el usuario no se enteraba. Y como la SD NO se puede
 * remontar en caliente (ver la cabecera de datalogger.c: tocar el reloj del
 * controlador con la radio viva rompe el enlace del C6), lo unico que queda es
 * decirlo claro y pedir un reinicio. */
typedef enum {
    DL_SD_OK = 0,       /* montada y escribiendo */
    DL_SD_NO_MONTADA,   /* no monto al arrancar: hay que reiniciar para reintentar */
    DL_SD_SOLTADA,      /* se solto a proposito (Ajustes -> Soltar tarjeta) */
    DL_SD_FALLOS,       /* montada pero las escrituras fallan (llena o estropeada) */
} datalogger_sd_estado_t;

datalogger_sd_estado_t datalogger_sd_estado(void);

/* Escrituras fallidas SEGUIDAS (0 si la ultima fue bien). */
int datalogger_sd_fallos_seguidos(void);

/* Espacio libre/total de la tarjeta en MB, cacheado por la tarea de vuelco (se
 * refresca una vez por minuto). La UI lo lee de aqui en vez de llamar a
 * f_getfree() desde la tarea de LVGL, que recorre la FAT entera. */
void datalogger_sd_espacio(uint32_t *libre_mb, uint32_t *total_mb, bool *valido);

/* Latido de watchdog para flush_task (mismo patron que
 * frigo_set_heartbeat_cb): este componente no puede incluir main/watchdog.h
 * directamente, asi que quien registra el callback (main.c) es quien conoce
 * wd_task_t. NULL = sin vigilar (comportamiento de siempre). */
typedef void (*datalogger_heartbeat_cb_t)(void);
void datalogger_set_heartbeat_cb(datalogger_heartbeat_cb_t cb);
