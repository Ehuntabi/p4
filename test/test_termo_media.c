/* test_termo_media.c — prueba en HOST la media del congelador por nivel de
 * termostato.
 *
 * POR QUE (13-dic-2026): el nivel del termostato se apunta a mano y con el se
 * quiere saber "que temperatura media coge el congelador con este ajuste" y
 * comparar niveles. Lo que se fija aqui:
 *   - la media, el minimo, el maximo, las muestras y las horas de cada nivel;
 *   - que un nivel sin datos NO invente una media;
 *   - que la sonda sin dato (-127) y los valores absurdos no cuenten;
 *   - que al cambiar de dia se vacie (la media es del dia);
 *   - que el nivel fuera de 0..4 se ignore y que dt no se dispare.
 */
#include <math.h>
#include <stdio.h>

#include "data/termo_media.h"

static int fallos, pruebas;

static void ok(const char *que) { pruebas++; printf("  ok    %s\n", que); }
static void mal(const char *que) { pruebas++; fallos++; printf("  FALLO %s\n", que); }

static int cerca(float a, float b) { return fabsf(a - b) < 0.001f; }

int main(void)
{
    printf("== termo_media ==\n");

    termo_media_t t;
    termo_media_reset(&t, 2026120);

    float media, mn, mx;
    uint32_t n;
    double horas;

    /* Sin datos: false y no toca las salidas. */
    media = 123.0f;
    if (!termo_media_nivel(&t, 2, &media, &mn, &mx, &n, &horas) && media == 123.0f)
        ok("un nivel sin datos no inventa media");
    else
        mal("un nivel sin datos no inventa media");

    /* Tres muestras a nivel 2: -12.0, -14.0 y -10.0 -> media -12.0. */
    termo_media_anyade(&t, 2026120, 2, -12.0f, 2.0);
    termo_media_anyade(&t, 2026120, 2, -14.0f, 2.0);
    termo_media_anyade(&t, 2026120, 2, -10.0f, 2.0);
    if (termo_media_nivel(&t, 2, &media, &mn, &mx, &n, &horas) &&
        cerca(media, -12.0f) && cerca(mn, -14.0f) && cerca(mx, -10.0f) &&
        n == 3 && fabs(horas - (6.0 / 3600.0)) < 1e-9)
        ok("media, minimo, maximo, muestras y horas de 3 muestras");
    else
        mal("media, minimo, maximo, muestras y horas de 3 muestras");

    /* Un nivel distinto no se mezcla. */
    termo_media_anyade(&t, 2026120, 4, -20.0f, 2.0);
    if (termo_media_nivel(&t, 4, &media, NULL, NULL, &n, NULL) && cerca(media, -20.0f) && n == 1)
        ok("cada nivel lleva su cuenta");
    else
        mal("cada nivel lleva su cuenta");

    /* Sonda sin dato, absurdo y NaN no cuentan. */
    termo_media_anyade(&t, 2026120, 2, -127.0f, 2.0);
    termo_media_anyade(&t, 2026120, 2, 150.0f, 2.0);
    termo_media_anyade(&t, 2026120, 2, NAN, 2.0);
    if (termo_media_nivel(&t, 2, &media, NULL, NULL, &n, NULL) && n == 3)
        ok("sonda sin dato, absurdo y NaN no cuentan");
    else
        mal("sonda sin dato, absurdo y NaN no cuentan");

    /* Nivel fuera de rango: se ignora (no escribe fuera del array). */
    termo_media_anyade(&t, 2026120, 9, -5.0f, 2.0);
    termo_media_anyade(&t, 2026120, 255, -5.0f, 2.0);
    if (termo_media_nivel(&t, 2, &media, NULL, NULL, &n, NULL) && n == 3)
        ok("un nivel fuera de 0..4 se ignora");
    else
        mal("un nivel fuera de 0..4 se ignora");

    /* dt negativo no resta horas; dt enorme se acota a 60 s. */
    termo_media_reset(&t, 2026120);
    termo_media_anyade(&t, 2026120, 1, -8.0f, -5.0);
    termo_media_anyade(&t, 2026120, 1, -8.0f, 100000.0);
    if (termo_media_nivel(&t, 1, NULL, NULL, NULL, NULL, &horas) &&
        fabs(horas - (60.0 / 3600.0)) < 1e-9)
        ok("dt se acota (negativo 0, enorme 60 s)");
    else
        mal("dt se acota (negativo 0, enorme 60 s)");

    /* Cambio de dia: se vacia todo y empieza el dia nuevo. */
    termo_media_anyade(&t, 2026121, 3, -16.0f, 2.0);
    if (!termo_media_nivel(&t, 2, NULL, NULL, NULL, NULL, NULL) &&
        termo_media_nivel(&t, 3, &media, NULL, NULL, &n, NULL) &&
        cerca(media, -16.0f) && n == 1 && t.dia == 2026121)
        ok("al cambiar de dia se vacia el acumulador");
    else
        mal("al cambiar de dia se vacia el acumulador");

    /* reset explicito. */
    termo_media_reset(&t, 2026122);
    if (!termo_media_nivel(&t, 3, NULL, NULL, NULL, NULL, NULL) && t.dia == 2026122)
        ok("reset deja el acumulador vacio");
    else
        mal("reset deja el acumulador vacio");

    /* La instancia global arranca en el primer dia que se le da. */
    termo_media_global_anyade(2026125, 0, -6.0f, 2.0);
    termo_media_t g;
    termo_media_global_get(&g);
    if (g.dia == 2026125 && termo_media_nivel(&g, 0, &media, NULL, NULL, NULL, NULL) &&
        cerca(media, -6.0f))
        ok("la instancia global arranca el dia de la primera muestra");
    else
        mal("la instancia global arranca el dia de la primera muestra");

    printf("\n%d pruebas, %d fallos\n", pruebas, fallos);
    return fallos == 0 ? 0 : 1;
}
