/* test_texto_utf8.c — prueba en HOST el saneador de UTF-8.
 *
 * POR QUE (12-dic-2026): la app no pudo leer /data/viajes porque UN nombre de
 * carpeta de la tarjeta tenia un byte suelto y la pagina entera (declarada
 * charset=utf-8) dejaba de decodificarse. Lo que se fija aqui:
 *   - el texto ASCII y el UTF-8 valido salen intactos;
 *   - un byte suelto (Latin-1), una secuencia truncada o una sobrecarga se
 *     sustituyen por '?', sin colar bytes invalidos;
 *   - los sustitutos UTF-16 y lo que pasa de U+10FFFF tambien se sustituyen;
 *   - el buffer corto no desborda y siempre queda terminado en NUL.
 */
#include <stdio.h>
#include <string.h>

#include "data/texto_utf8.h"

static int fallos, pruebas;

static void ok(const char *que)
{
    pruebas++;
    printf("  ok    %s\n", que);
}

static void mal(const char *que)
{
    pruebas++;
    fallos++;
    printf("  FALLO %s\n", que);
}

/* Sanea 'in' y compara con 'esperado' (y que el tamano devuelto cuadre). */
static void prueba(const char *nombre, const char *in, const char *esperado)
{
    char out[64];
    memset(out, 0xAA, sizeof out);
    const size_t n = texto_utf8_sanea(in, out, sizeof out);
    if (strcmp(out, esperado) != 0) {
        mal(nombre);
        return;
    }
    if (n != strlen(esperado)) {
        mal(nombre);
        return;
    }
    /* El resto del buffer no se toca (no se escribe mas alla del NUL). */
    for (size_t i = n + 1; i < sizeof out; i++) {
        if ((unsigned char)out[i] != 0xAA) { mal(nombre); return; }
    }
    ok(nombre);
}

int main(void)
{
    printf("== texto_utf8_sanea ==\n");

    prueba("ASCII entero", "viaje 2026-12-01", "viaje 2026-12-01");
    prueba("acento UTF-8 valido (n con tilde)", "Pe\xc3\xb1" "a", "Pe\xc3\xb1" "a");
    prueba("simbolos UTF-8 validos", "\xc2\xb0\xe2\x82\xac", "\xc2\xb0\xe2\x82\xac");
    prueba("emoji de 4 bytes", "\xf0\x9f\x98\x80", "\xf0\x9f\x98\x80");
    prueba("Latin-1 suelto (0xE9) -> ?", "caf\xe9", "caf?");
    prueba("0xFF suelto -> ?", "a\xff b", "a? b");
    prueba("secuencia truncada al final -> ?", "fin\xc3", "fin?");
    prueba("sobrecarga de 2 bytes -> ? por byte", "\xc0\xaf", "??");
    prueba("sustituto UTF-16 -> ?", "\xed\xa0\x80", "???");
    prueba("sobrecarga de 4 bytes -> ? por byte", "\xf0\x80\x80\x80", "????");
    prueba("continuacion invalida -> ? y sigue", "\xc3\x41", "?A");
    prueba("cadena vacia", "", "");
    prueba("mixto: bueno + malo + bueno", "a\xc3\xb1" "\xe9z", "a\xc3\xb1" "?z");

    /* NULL y buffer cero no revientan. */
    {
        char out[4];
        if (texto_utf8_sanea(NULL, out, sizeof out) == 0 && out[0] == '\0')
            ok("in NULL devuelve cadena vacia");
        else
            mal("in NULL devuelve cadena vacia");
        if (texto_utf8_sanea("algo", NULL, 10) == 0)
            ok("out NULL devuelve 0");
        else
            mal("out NULL devuelve 0");
        if (texto_utf8_sanea("algo", out, 0) == 0)
            ok("out_len 0 devuelve 0");
        else
            mal("out_len 0 devuelve 0");
    }

    /* Buffer corto: no desborda y termina en NUL. */
    {
        char out[3];
        memset(out, 0xAA, sizeof out);
        const size_t n = texto_utf8_sanea("abcdef", out, sizeof out);
        if (n == 2 && strcmp(out, "ab") == 0 && out[2] == '\0')
            ok("buffer corto truncado y con NUL");
        else
            mal("buffer corto truncado y con NUL");
    }
    /* Y que un caracter de 3 bytes no se parta por la mitad. */
    {
        char out[4];
        memset(out, 0xAA, sizeof out);
        const size_t n = texto_utf8_sanea("a\xe2\x82\xac", out, sizeof out);
        if (n == 1 && strcmp(out, "a") == 0)
            ok("no parte una secuencia de 3 bytes a la mitad");
        else
            mal("no parte una secuencia de 3 bytes a la mitad");
    }

    printf("\n%d pruebas, %d fallos\n", pruebas, fallos);
    return fallos == 0 ? 0 : 1;
}
