#pragma once
/* apunte_archivo.h — el ARCHIVO de todos los apuntes, en la tarjeta (11-dic-2026).
 *
 * POR QUE EXISTE. Hasta hoy cada apunte vivia en dos sitios: la NVS de la placa
 * (un anillo de los ULTIMOS: 80 repostajes, 60 compras, 24 cambios) y un CSV en
 * la tarjeta. Pero el CSV no era uno:
 *
 *   - con un VIAJE ABIERTO, el apunte del cuaderno de la cabina se escribe en
 *     la carpeta de ese viaje (viajes/<fecha>_<destino>/repostajes.csv);
 *   - sin viaje, va a /sdcard/vehiculo.
 *
 * Asi que "el archivo del vehiculo" estaba repartido por tantas carpetas como
 * viajes, y el unico sitio con TODO junto era el anillo de la NVS: cuando se
 * llena, lo mas viejo se cae del anillo y solo queda en el CSV de su viaje. Si
 * esa tarjeta se pierde, esos apuntes se pierden con ella.
 *
 * Este archivo cierra ese agujero: /sdcard/vehiculo/apuntes.csv, UN fichero
 * append-only con TODOS los apuntes (cualquier tipo, con viaje o sin el), una
 * fila por apunte y sin repetir (la clave es fecha + tipo). No lo lee nadie
 * para calcular (Gastos sigue sumando los CSV de siempre, para no contar dos
 * veces): es el archivo del que se recupera y el que se lleva uno al PC.
 *
 * Aqui solo vive lo que se puede probar sin placa: componer la fila y decir si
 * ese apunte ya esta.
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Columnas fijas: las mismas para todos los tipos (lo que no aplica va vacio).
 * Asi el fichero se abre con cualquier hoja de calculo y no hay sorpresas si
 * un dia se anade un tipo. */
#define APUNTE_ARCHIVO_CABECERA \
    "fecha_hora,tipo,importe,litros,km,cuantas,precio,moneda\n"

typedef struct {
    const char *fecha;   /* "AAAA-MM-DD HH:MM:SS" local */
    const char *tipo;    /* "repostaje" / "bombona" / "pernocta" / ... */
    double importe;      /* 0 = no se anoto */
    double litros;       /* 0 = no se anoto */
    double km;           /* 0 = no se sabe */
    unsigned cuantas;    /* 0 = no se anoto */
    double precio;       /* 0 = no se anoto */
    const char *moneda;  /* "" = no se anoto */
} apunte_archivo_t;

/* Compone una fila (con su \n). Devuelve los bytes, o -1 si no cabe. */
int apunte_archivo_fila(char *out, size_t n, const apunte_archivo_t *a);

/* ¿Ese apunte ya esta en [contenido] (el fichero entero leido)? La clave es la
 * misma que la del resto del proyecto: fecha + tipo. */
bool apunte_archivo_ya_esta(const char *contenido, size_t len,
                            const char *fecha, const char *tipo);

#ifdef __cplusplus
}
#endif
