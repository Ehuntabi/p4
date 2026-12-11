/* test_apunte_archivo.c — prueba en HOST el archivo completo de apuntes
 * (/sdcard/vehiculo/apuntes.csv). Lo que fija:
 *   - la fila de cada tipo, con las columnas vacias donde no hay dato (y 0
 *     quiere decir "no se anoto", no "cero euros");
 *   - que una coma o un salto en el texto no descuadre la fila;
 *   - que "ya esta" se mire por fecha + tipo (la clave de todo el proyecto) y
 *     no se confunda con la cabecera ni con otra fila con la misma fecha.
 */
#include <stdio.h>
#include <string.h>

#include "data/apunte_archivo.h"

static int fallos, pruebas;

static void ok(const char *que)
{
    pruebas++;
    printf("  ok    %s\n", que);
}

static void mal(const char *que, const char *detalle)
{
    pruebas++;
    fallos++;
    printf("  FALLO %s%s%s\n", que, detalle ? " -> " : "", detalle ? detalle : "");
}

static void fila_igual(const char *que, const apunte_archivo_t *a, const char *esperado)
{
    char out[256];
    const int r = apunte_archivo_fila(out, sizeof out, a);
    if (r < 0) { mal(que, "no cabe"); return; }
    if (strcmp(out, esperado) == 0) ok(que);
    else {
        char d[320];
        snprintf(d, sizeof d, "esperado '%s' obtenido '%s'", esperado, out);
        mal(que, d);
    }
}

int main(void)
{
    printf("test_apunte_archivo: el archivo de todos los apuntes\n");

    /* Un repostaje completo. */
    const apunte_archivo_t rep = {
        .fecha = "2026-12-06 16:38:07", .tipo = "repostaje",
        .importe = 104.12, .litros = 69.0, .km = 125680,
        .cuantas = 0, .precio = 0.0, .moneda = "EUR",
    };
    fila_igual("repostaje: las ocho columnas",
               &rep,
               "2026-12-06 16:38:07,repostaje,104.12,69.00,125680,,,EUR\n");

    /* Una compra de bombona: importe/litros/km vacios, cuantas y precio. */
    const apunte_archivo_t compra = {
        .fecha = "2026-10-30 19:09:00", .tipo = "bombona",
        .importe = 0.0, .litros = 0.0, .km = 0.0,
        .cuantas = 2, .precio = 39.80, .moneda = "EUR",
    };
    fila_igual("bombona: solo cuantas y precio",
               &compra,
               "2026-10-30 19:09:00,bombona,,,,2,39.80,EUR\n");

    /* Un apunte sin importes (un cambio de bombona). */
    const apunte_archivo_t cambio = {
        .fecha = "2026-11-05 18:00:00", .tipo = "bombona_cambio",
    };
    fila_igual("cambio: todo vacio menos fecha y tipo",
               &cambio,
               "2026-11-05 18:00:00,bombona_cambio,,,,,,\n");

    /* Una coma o un salto en el texto no puede descuadrar la fila. */
    const apunte_archivo_t sucio = {
        .fecha = "2026-12-01 10:00:00", .tipo = "otro\nraro,con coma",
        .importe = 1.5, .moneda = "E,UR",
    };
    fila_igual("texto con coma o salto: se limpia (no descuadra)",
               &sucio,
               "2026-12-01 10:00:00,otro raro con coma,1.50,,,,,E UR\n");

    /* No cabe: dice que no en vez de cortar a medias. */
    {
        char pequeño[12];
        if (apunte_archivo_fila(pequeño, sizeof pequeño, &rep) < 0) ok("no cabe: devuelve -1");
        else mal("no cabe", "devuelve >= 0");
    }

    /* ── ¿Ya esta? ──────────────────────────────────────────────────────── */
    const char *cont =
        APUNTE_ARCHIVO_CABECERA
        "2026-12-06 16:38:07,repostaje,104.12,69.00,125680,,,EUR\n"
        "2026-10-30 19:09:00,bombona,,,2,39.80,,EUR\n";
    const size_t clen = strlen(cont);

    if (apunte_archivo_ya_esta(cont, clen, "2026-12-06 16:38:07", "repostaje"))
        ok("el apunte esta: se encuentra");
    else mal("el apunte esta", "no lo encuentra");

    if (!apunte_archivo_ya_esta(cont, clen, "2026-12-06 16:38:07", "bombona"))
        ok("misma fecha, otro tipo: NO esta (la clave lleva el tipo)");
    else mal("misma fecha otro tipo", "lo confunde");

    if (!apunte_archivo_ya_esta(cont, clen, "2026-12-07 16:38:07", "repostaje"))
        ok("otra fecha: NO esta");
    else mal("otra fecha", "lo confunde");

    if (!apunte_archivo_ya_esta(cont, clen, "fecha_hora", "tipo"))
        ok("la cabecera no cuenta como apunte");
    else mal("la cabecera", "la cuenta");

    if (!apunte_archivo_ya_esta("", 0, "2026-12-06 16:38:07", "repostaje"))
        ok("fichero vacio: no esta");
    else mal("fichero vacio", "lo encuentra");

    printf("\n%d pruebas de apunte_archivo, %d fallos\n", pruebas, fallos);
    return fallos ? 1 : 0;
}
