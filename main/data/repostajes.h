#pragma once
/* Historico de REPOSTAJES de la autocaravana, en la NVS.
 *
 * Los repostajes los apunta el cuaderno de la cabina y llegan a la P4 como un
 * apunte "repostaje" (portal/config_server_viaje.c, op_registro): ahi se
 * escribe su fila en <carpeta>/repostajes.csv (la del viaje o
 * /sdcard/vehiculo) y ADEMAS, desde el 06-dic-2026, se guarda una copia aqui.
 * Asi el historico se puede enseñar aunque la tarjeta falle o se cambie, que
 * es lo mismo que se hizo con las compras de bombona.
 *
 * La primera vez tras actualizar se leen los CSV que ya hubiera en la tarjeta
 * (vehiculo y todos los viajes) y se vuelcan a la NVS. A partir de ahi la
 * fuente es la NVS y la tarjeta solo se toca para esa importacion inicial.
 *
 * Se guardan los MAX mas recientes, ordenados del mas nuevo al mas viejo,
 * igual que se pintan en la pantalla. MAX es 40 y no 80 por la NVS: la
 * particion de la P4 son 16 KB (504 entradas, ver la auditoria M8) y el blob
 * se guarda entero aunque haya menos repostajes, asi que cada entrada de mas
 * se paga siempre. 40 es lo mismo que guarda el historico de compras de
 * bombona y cubre varios anos de viajes. */

#include <stdbool.h>
#include <stdint.h>
#include "repostaje_csv.h"

/* 40 (11-dic-2026: se probo con 80 y NO se puede sin mover antes los locales a
 * la PSRAM: construir_json() y la importacion llevan una copia de esta
 * estructura en la pila, y con 80 apuntes (~1,9 KB) la tarea de 8 KB se
 * desbordaba -- "Stack protection fault" en placa). 40 son ~10 meses a un
 * repostaje por semana y mas de 3 anos a dos por mes. Lo que se cae del anillo
 * sigue en /sdcard/vehiculo/apuntes.csv, que es el archivo completo. */
#define REPOSTAJES_MAX 40

typedef struct {
    /* 'n' va PRIMERO porque es lo que se guarda en la NVS junto a las filas
     * usadas (ver repostajes.c): asi el blob crece con el historico y un
     * cambio futuro de REPOSTAJES_MAX no deja ilegible lo ya guardado. */
    int n;                           /* cuantos hay en v */
    repostaje_t v[REPOSTAJES_MAX];   /* del mas nuevo al mas viejo */
    bool sd_ok;                      /* false si fallo la importacion inicial */
} repostajes_t;

/* Carga lo guardado en NVS. Llamar una vez al arrancar. */
void repostajes_init(void);

/* Apunta un repostaje en la NVS. La llama el portal cuando el apunte ya esta
 * guardado en la tarjeta. 'epoch' es la hora LOCAL del apunte (la misma del
 * CSV). Devuelve false si era nuevo y la NVS no lo pudo guardar (no se adopta
 * en RAM); true si ya estaba, si no aplica o si se guardo. */
bool repostajes_apuntar(uint32_t epoch, uint32_t km, float litros,
                        float importe, const char *moneda);

/* ¿Esta ese apunte en la NVS? Mira SOLO la copia en RAM (no toca la tarjeta ni
 * la NVS), asi que vale para preguntarlo justo despues de apuntar y desde
 * cualquier tarea. Existe para el dia que la tarjeta falla: el apunte se guarda
 * igual en la placa y hay que poder decir si de verdad entro (11-dic-2026). */
bool repostajes_tiene(uint32_t epoch);

/* Copia la lista que hay en RAM, SIN tocar la tarjeta ni la NVS (nada de
 * importar). Para quien ya esta leyendo la SD y solo quiere lo que la placa
 * tiene guardado (Gastos, /data/bombonas.csv). */
void repostajes_copia(repostajes_t *out);

/* Devuelve el historico (NVS, importando de la SD la primera vez). */
void repostajes_cargar(repostajes_t *out);

/* Borra del historico el apunte de esa fecha (epoch local). Lo pide el duenno
 * desde el 10-dic-2026: se colaron en la NVS tres apuntes de banco de agosto
 * (372 EUR que no existen) y el historico se lee de la NVS, no del CSV, asi que
 * no habia forma de quitarlos sin borrar la NVS entera.
 *
 * Borra la entrada de la NVS, quita su fila de /sdcard/vehiculo/repostajes.csv
 * y deja una LAPIDA (tipo, epoch) para que no vuelva desde el CSV DE UN VIAJE ni
 * desde la otra placa (ver historicos_borrados.h: el borrado tiene que viajar, o
 * el apunte resucita al cambiar la tarjeta). Devuelve false si no habia ninguna
 * entrada con esa fecha, y entonces NO se apunta lapida: no se borro nada. */
bool repostajes_borrar(uint32_t epoch);
