/* texto_utf8.h — dejar un texto en UTF-8 VALIDO (puro, probado en host).
 *
 * POR QUE EXISTE (12-dic-2026): las paginas del portal se mandan con
 * "charset=utf-8", pero los nombres que vienen de la tarjeta (carpetas de viaje
 * en FAT) son BYTES, y si uno no forma UTF-8 valido la pagina entera deja de
 * poder decodificarse. Paso de verdad: la app no pudo leer /data/viajes
 * ("FormatException: Unexpected extension byte at offset 6116") porque UN
 * nombre de carpeta tenia un byte suelto; con la pagina invalida no se veia
 * NINGUN viaje, ni siquiera los buenos.
 *
 * El arreglo es sustituir las secuencias invalidas por '?' al pintarlas. Es
 * mejor un caracter raro en un nombre que una pagina que no se puede leer. */
#ifndef JOINT_TEXTO_UTF8_H
#define JOINT_TEXTO_UTF8_H

#include <stddef.h>

/* Copia 'in' en 'out' dejando solo UTF-8 valido: cada byte que no forma parte
 * de una secuencia valida se sustituye por '?'.
 *
 * Rechaza (y sustituye) las sobrecargas, los sustitutos UTF-16 y todo lo que
 * pase de U+10FFFF, igual que hace un decodificador UTF-8 estricto.
 *
 * 'out' SIEMPRE queda terminado en NUL (si out_len > 0). Devuelve la longitud
 * escrita, sin contar el NUL. Si out_len es 0 no escribe nada y devuelve 0. */
size_t texto_utf8_sanea(const char *in, char *out, size_t out_len);

#endif
