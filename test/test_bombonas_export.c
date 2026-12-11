/* test_bombonas_export.c — prueba en HOST el CSV de /data/bombonas.csv.
 *
 * QUE SE COMPRUEBA (y por que):
 *  1. La cabecera exacta: es el contrato con quien abra el fichero (hoja de
 *     calculo, análisis). Si cambia una coma, el que lo lee se entera tarde.
 *  2. La mezcla por fecha: cambios (NVS) y compras (tarjeta) intercalados.
 *  3. La duracion: dias entre un cambio y el anterior; el PRIMER cambio va sin
 *     dias (no se sabe cuando empezo la bombona que se quito).
 *  4. El orden del mismo dia: el cambio antes que la compra.
 *  5. Moneda vacia -> EUR; y la que venga se respeta.
 *  6. Un buffer que no da para todo: se corta por filas ENTERAS, termina en 0 y
 *     NO se sale del buffer (centinela detrás).
 *  7. Una fecha sin reloj (epoch < 1e9) deja la columna vacia, no un 1970.
 *
 * Fechas: se construyen con mktime en la zona que se fija aqui (Europe/Madrid),
 * no con numeros a mano, para que el test siga diciendo lo mismo en verano y en
 * invierno.
 */
#include <stdio.h>
#include <stdlib.h>   /* setenv: la zona horaria del test */
#include <string.h>
#include <time.h>

#include "data/bombonas_export.h"

static int fallos = 0;
static int pruebas = 0;

static void ok(const char *que)
{
    pruebas++;
    printf("  ok    %s\n", que);
}

static void mal(const char *que, const char *esperado, const char *obtenido)
{
    pruebas++;
    fallos++;
    printf("  FALLO %s\n        esperado: %s\n        obtenido: %s\n",
           que, esperado, obtenido);
}

static void igual(const char *que, const char *esperado, const char *obtenido)
{
    if (strcmp(esperado, obtenido) == 0) ok(que);
    else mal(que, esperado, obtenido);
}

/* epoch de una fecha LOCAL en la zona que fija main(). mktime con isdst=-1 elige
 * la hora legal que toque. */
static uint32_t cuando(int anno, int mes, int dia, int hora, int min)
{
    struct tm tm = { 0 };
    tm.tm_year = anno - 1900;
    tm.tm_mon = mes - 1;
    tm.tm_mday = dia;
    tm.tm_hour = hora;
    tm.tm_min = min;
    tm.tm_isdst = -1;
    return (uint32_t)mktime(&tm);
}

static void compra(bombona_compra_t *c, uint32_t epoch, unsigned cuantas,
                   const char *moneda, double precio)
{
    memset(c, 0, sizeof *c);
    c->epoch = epoch;
    c->cuantas = cuantas;
    snprintf(c->moneda, sizeof c->moneda, "%s", moneda);
    c->precio = precio;
}

int main(void)
{
    /* Zona fija: el test dice lo mismo en el CI (UTC) y en el portatil. */
    setenv("TZ", "Europe/Madrid", 1);
    tzset();

    char out[4096];
    bool cortado;

    /* 1) Sin nada: solo la cabecera. Sin esto, un historial vacio bajaria un
     *    fichero de 0 bytes y la hoja de calculo no sabria ni las columnas. */
    {
        bombonas_t b = { 0 };
        size_t n = bombonas_export_csv(&b, NULL, 0, out, sizeof out, &cortado);
        igual("vacio: solo la cabecera", BOMBONAS_EXPORT_CABECERA, out);
        if (n == strlen(BOMBONAS_EXPORT_CABECERA) && !cortado) ok("vacio: dice los bytes y no esta cortado");
        else mal("vacio: bytes/cortado", "cabecera y cortado=false", "otra cosa");
    }

    /* 2 y 3) Dos cambios y una compra en medio. El primero no tiene dias; el
     *    segundo son los dias que duro la bombona que se quito (20 dias). */
    {
        bombonas_t b = { 0 };
        b.n = 2;
        b.cambios[0] = cuando(2026, 10, 1, 9, 0);
        b.cambios[1] = cuando(2026, 10, 21, 18, 30);

        bombona_compra_t c[1];
        compra(&c[0], cuando(2026, 10, 10, 12, 0), 1, "EUR", 19.9);

        size_t n = bombonas_export_csv(&b, c, 1, out, sizeof out, &cortado);
        const char *esperado =
            BOMBONAS_EXPORT_CABECERA
            "2026-10-01 09:00:00,cambio,,,\n"
            "2026-10-10 12:00:00,compra,,1,EUR,19.90\n"
            "2026-10-21 18:30:00,cambio,20,,\n";
        igual("cambio / compra / cambio por fecha, con su duracion", esperado, out);
        if (n == strlen(esperado) && !cortado) ok("cuenta los bytes del CSV completo");
        else mal("bytes del CSV completo", "strlen(esperado)", "otra cosa");
    }

    /* 4) El mismo dia: primero el cambio (la bombona se pone antes de ir a
     *    comprar la siguiente). El orden no puede depender del orden en que se
     *    lean las dos fuentes. */
    {
        bombonas_t b = { 0 };
        b.n = 1;
        b.cambios[0] = cuando(2026, 11, 5, 18, 0);

        bombona_compra_t c[1];
        compra(&c[0], cuando(2026, 11, 5, 18, 0), 2, "EUR", 39.8);

        bombonas_export_csv(&b, c, 1, out, sizeof out, &cortado);
        const char *esperado =
            BOMBONAS_EXPORT_CABECERA
            "2026-11-05 18:00:00,cambio,,,\n"
            "2026-11-05 18:00:00,compra,,2,EUR,39.80\n";
        igual("misma fecha: el cambio va antes que la compra", esperado, out);
    }

    /* 5) Moneda vacia -> EUR (la cabina puede no ponerla); la que venga se
     *    respeta tal cual, sin traducirla. */
    {
        bombonas_t b = { 0 };
        bombona_compra_t c[2];
        compra(&c[0], cuando(2026, 9, 1, 8, 0), 1, "", 15.0);
        compra(&c[1], cuando(2026, 9, 2, 8, 0), 1, "USD", 20.0);

        bombonas_export_csv(&b, c, 2, out, sizeof out, &cortado);
        const char *esperado =
            BOMBONAS_EXPORT_CABECERA
            "2026-09-01 08:00:00,compra,,1,EUR,15.00\n"
            "2026-09-02 08:00:00,compra,,1,USD,20.00\n";
        igual("moneda vacia -> EUR y la que viene se respeta", esperado, out);
    }

    /* 6) Buffer corto: corta por filas enteras, termina en 0 y no se pasa. Se
     *    deja un centinela detras para pillar un byte de mas (eso corrompe
     *    memoria en la placa, no solo un fichero). */
    {
        enum { N = 80 };
        char buf[N + 8];
        memset(buf, 0xAA, sizeof buf);   /* centinela */

        bombonas_t b = { 0 };
        b.n = 3;
        b.cambios[0] = cuando(2026, 1, 1, 10, 0);
        b.cambios[1] = cuando(2026, 2, 1, 10, 0);
        b.cambios[2] = cuando(2026, 3, 1, 10, 0);

        size_t n = bombonas_export_csv(&b, NULL, 0, buf, N, &cortado);
        if (cortado) ok("buffer corto: lo dice (cortado=true)");
        else mal("buffer corto", "cortado=true", "cortado=false");

        if (n > 0 && n < N && buf[n] == 0) ok("buffer corto: cabe, lleva su 0 y cabe en N");
        else mal("buffer corto: limite", "n>0, n<N y buf[n]==0", "otra cosa");

        bool centinela = true;
        for (size_t i = N; i < sizeof buf; i++) if ((unsigned char)buf[i] != 0xAA) centinela = false;
        if (centinela) ok("buffer corto: no escribe ni un byte de mas");
        else mal("buffer corto: centinela", "intacto", "pisado");

        /* Y lo que si ha entrado son filas enteras (acaba en \n). */
        if (n > 0 && buf[n - 1] == '\n') ok("buffer corto: no deja media fila");
        else mal("buffer corto: fila completa", "acaba en \\n", "acaba a medias");
    }

    /* 7) Fecha sin reloj: columna vacia, fila legible. */
    {
        bombonas_t b = { 0 };
        b.n = 1;
        b.cambios[0] = 0;   /* el reloj nunca se puso en hora */

        bombonas_export_csv(&b, NULL, 0, out, sizeof out, &cortado);
        const char *esperado = BOMBONAS_EXPORT_CABECERA ",cambio,,,\n";
        igual("fecha sin reloj: la columna queda vacia (no un 1970)", esperado, out);
    }

    printf("\n%d pruebas de bombonas_export, %d fallos\n", pruebas, fallos);
    return fallos ? 1 : 0;
}
