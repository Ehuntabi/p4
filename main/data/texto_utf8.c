#include "data/texto_utf8.h"

#include <string.h>

/* Longitud de la secuencia UTF-8 valida que empieza en s, o 0 si ahi no hay
 * ninguna. No lee mas alla del NUL: cada byte siguiente se mira solo cuando el
 * anterior ya ha dicho que forma parte de la secuencia. */
static size_t secuencia_valida(const unsigned char *s)
{
    const unsigned char c = s[0];
    if (c < 0x80) return 1;

    const unsigned char c1 = s[1];
    if (c1 == 0) return 0;                       /* truncada al final */
    if (c >= 0xC2 && c <= 0xDF)                  /* 2 bytes; C0/C1 = sobrecarga */
        return (c1 >> 6) == 2 ? 2 : 0;

    const unsigned char c2 = s[2];
    if (c2 == 0) return 0;
    if (c >= 0xE0 && c <= 0xEF) {                /* 3 bytes */
        if ((c1 >> 6) != 2 || (c2 >> 6) != 2) return 0;
        if (c == 0xE0 && c1 < 0xA0) return 0;    /* sobrecarga */
        if (c == 0xED && c1 > 0x9F) return 0;    /* sustitutos UTF-16 */
        return 3;
    }

    const unsigned char c3 = s[3];
    if (c3 == 0) return 0;
    if (c >= 0xF0 && c <= 0xF4) {                /* 4 bytes */
        if ((c1 >> 6) != 2 || (c2 >> 6) != 2 || (c3 >> 6) != 2) return 0;
        if (c == 0xF0 && c1 < 0x90) return 0;    /* sobrecarga */
        if (c == 0xF4 && c1 > 0x8F) return 0;    /* > U+10FFFF */
        return 4;
    }
    return 0;                                    /* 80..C1 y F5..FF: nunca validos */
}

size_t texto_utf8_sanea(const char *in, char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) return 0;
    size_t o = 0;
    if (in != NULL) {
        for (size_t i = 0; in[i] != '\0'; ) {
            const size_t n = secuencia_valida((const unsigned char *)in + i);
            if (n == 0) {
                if (o + 1 >= out_len) break;     /* hueco para el byte y el NUL */
                out[o++] = '?';
                i++;
            } else {
                if (o + n >= out_len) break;     /* hueco para la secuencia y el NUL */
                memcpy(out + o, in + i, n);
                o += n;
                i += n;
            }
        }
    }
    out[o] = '\0';
    return o;
}
