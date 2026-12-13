#pragma once
/* Parser PURO de una linea del registro del frigo
 * (/sdcard/frigo/AAAA-MM-DD.csv).
 *
 * Vive aparte de log_browser.c a proposito: asi se prueba en el PC
 * (test/test_frigo_csv.c) sin SD, sin NVS y sin FreeRTOS, que es donde se cuelan
 * los fallos de columnas. El resto de log_browser (abrir el fichero, el cerrojo
 * del bus de la SD, listar fechas) sigue en log_browser.c.
 *
 * Formato que escribe el datalogger (components/datalogger/datalogger.c):
 *
 *   timestamp,T_Aletas,T_Congelador,T_Exterior,fan_pct,
 *   excedente_solar,min_solar_hoy,gas_hoy_g,termo
 *
 * Las cuatro ultimas columnas son OPCIONALES: un CSV de antes de que existieran
 * (o una linea cortada) las deja fuera y se rellenan con 0/-1. El termostato
 * (`termo`) es el nivel 0..4 apuntado a mano; -1 = sin apuntar o sin columna.
 *
 * El timestamp es "AAAA-MM-DD HH:MM:SS" en hora local, escrito por el propio
 * proyecto; de el solo se sacan hh y mm (posiciones fijas 11..15). */

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int   hh;                /* hora local extraida del timestamp */
    int   mm;
    float t_aletas;          /* NAN si el campo venia vacio (sonda sin dato) */
    float t_congel;
    float t_exter;
    int   fan_pct;           /* % del ventilador que apunto el datalogger */
    int   excedente_solar;   /* 0/1; 0 si el CSV no tiene la columna (formato viejo) */
    int   min_solar_hoy;     /* minutos acumulados del dia con el frigo a 12V por
                              * excedente solar; -1 si el CSV no trae la columna */
    float gas_hoy_g;         /* gramos de gas estimados hoy hasta esa muestra;
                              * -1 si el CSV no trae la columna (formato viejo) */
    int   termo;             /* nivel del termostato 0..4 apuntado a mano;
                              * -1 si el CSV no trae la columna, si esa muestra
                              * es de cuando no habia nivel, o si el valor no
                              * es un nivel valido */
} frigo_log_entry_t;

/* Convierte una linea del CSV en una entrada. false si la linea no es una fila
 * valida: la cabecera, una linea con menos de 5 columnas o un timestamp que no
 * es "AAAA-MM-DD HH:MM:SS". No toca el fichero: la linea se copia dentro. */
bool frigo_csv_linea(const char *linea, frigo_log_entry_t *out);
