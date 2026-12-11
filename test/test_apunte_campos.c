/* test_apunte_campos.c — prueba en HOST los numeros de un apunte a mano.
 *
 * Los mismos numeros se teclean en tres sitios (portal, app y pantalla de la
 * P4). Si el parseo o los topes se separan, un apunte entra por una puerta y no
 * por otra; eso no rompe la compilacion y en la placa solo se ve cuando alguien
 * teclea. Aqui se fija:
 *   - la coma decimal ("104,12") y el punto ("104.12"), y los espacios;
 *   - que lo que NO es un numero se rechaza (vacio, letras, dos comas, "12abc",
 *     desbordamiento, NaN);
 *   - los rangos de cada campo, con el borde exacto por los dos lados;
 *   - que cuantas exige entero (2,5 bombonas no existen).
 */
#include <stdio.h>
#include <string.h>

#include "data/apunte_campos.h"

static int fallos = 0;
static int pruebas = 0;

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

static void numero_ok(const char *texto, double esperado)
{
    double v = -12345.0;
    char detalle[96];
    if (!apunte_numero(texto, &v)) {
        snprintf(detalle, sizeof detalle, "'%s' deberia valer", texto);
        mal("parseo de numeros", detalle);
        return;
    }
    if (v < esperado - 1e-9 || v > esperado + 1e-9) {
        snprintf(detalle, sizeof detalle, "'%s' -> %.6f, se esperaba %.6f", texto, v, esperado);
        mal("parseo de numeros", detalle);
        return;
    }
    ok(texto);
}

static void numero_mal(const char *texto)
{
    double v = 0.0;
    char detalle[96];
    if (apunte_numero(texto, &v)) {
        snprintf(detalle, sizeof detalle, "'%s' NO deberia valer (dio %.6f)", texto, v);
        mal("parseo de numeros", detalle);
        return;
    }
    ok(texto);
}

static void vale(apunte_campo_t c, double v, bool esperado)
{
    char que[96];
    const bool r = apunte_campo_vale(c, v);
    snprintf(que, sizeof que, "%s %g %s", apunte_campo_nombre(c), v,
             esperado ? "vale" : "no vale");
    if (r == esperado) ok(que);
    else mal(que, "la prueba dice lo contrario");
}

int main(void)
{
    /* ── De texto a numero ───────────────────────────────────────────────── */
    numero_ok("104,12", 104.12);
    numero_ok("104.12", 104.12);
    numero_ok("  19,90  ", 19.9);
    numero_ok("104 , 12", 104.12);      /* espacios sueltos en medio */
    numero_ok("0", 0.0);
    numero_ok("125680", 125680.0);
    numero_ok("-3", -3.0);              /* el signo se parsea; el rango lo rechaza */
    numero_ok("1e3", 1000.0);

    numero_mal("");
    numero_mal("   ");
    numero_mal("abc");
    numero_mal("1,2,3");
    numero_mal("12abc");
    numero_mal("104,12 EUR");
    numero_mal("1e999");                /* desbordamiento: ERANGE */
    numero_mal("nan");
    numero_mal("inf");
    numero_mal("1234567890123456789012345678901234567890");   /* no cabe */

    /* ── Importe: > 0 y <= 100.000 ───────────────────────────────────────── */
    vale(APUNTE_CAMPO_IMPORTE, 104.12, true);
    vale(APUNTE_CAMPO_IMPORTE, 0.01, true);
    vale(APUNTE_CAMPO_IMPORTE, APUNTE_IMPORTE_MAX, true);
    vale(APUNTE_CAMPO_IMPORTE, 0.0, false);
    vale(APUNTE_CAMPO_IMPORTE, -1.0, false);
    vale(APUNTE_CAMPO_IMPORTE, APUNTE_IMPORTE_MAX + 0.01, false);

    /* ── Litros: > 0 y <= 2.000 ──────────────────────────────────────────── */
    vale(APUNTE_CAMPO_LITROS, 69.0, true);
    vale(APUNTE_CAMPO_LITROS, APUNTE_LITROS_MAX, true);
    vale(APUNTE_CAMPO_LITROS, 0.0, false);
    vale(APUNTE_CAMPO_LITROS, APUNTE_LITROS_MAX + 1.0, false);

    /* ── Km: >= 0 y <= 2.000.000 (0 es "no se sabe", no un error) ────────── */
    vale(APUNTE_CAMPO_KM, 0.0, true);
    vale(APUNTE_CAMPO_KM, 125680.0, true);
    vale(APUNTE_CAMPO_KM, APUNTE_KM_MAX, true);
    vale(APUNTE_CAMPO_KM, -1.0, false);
    vale(APUNTE_CAMPO_KM, APUNTE_KM_MAX + 1.0, false);

    /* ── Precio de la bombona: > 0 y <= 100.000 ──────────────────────────── */
    vale(APUNTE_CAMPO_PRECIO, 19.9, true);
    vale(APUNTE_CAMPO_PRECIO, 0.0, false);
    vale(APUNTE_CAMPO_PRECIO, APUNTE_PRECIO_MAX + 1.0, false);

    /* ── Cuantas: ENTERO de 1 a 99 ───────────────────────────────────────── */
    vale(APUNTE_CAMPO_CUANTAS, 1, true);
    vale(APUNTE_CAMPO_CUANTAS, 99, true);
    vale(APUNTE_CAMPO_CUANTAS, 0, false);
    vale(APUNTE_CAMPO_CUANTAS, 100, false);
    vale(APUNTE_CAMPO_CUANTAS, 2.5, false);
    vale(APUNTE_CAMPO_CUANTAS, -1, false);

    /* ── La fecha: de 2020 en adelante (por debajo, la NVS lo tira sin decirlo) */
    if (apunte_fecha_creible(1577836800UL)) ok("2020-01-01 vale");
    else mal("2020-01-01 vale", "lo rechaza");
    if (!apunte_fecha_creible(1577836799UL)) ok("un segundo antes de 2020 no vale");
    else mal("un segundo antes de 2020 no vale", "lo acepta");
    if (!apunte_fecha_creible(978307200UL)) ok("2001 no vale (la NVS lo tiraria)");
    else mal("2001 no vale", "lo acepta");
    if (apunte_fecha_creible(1765000000UL)) ok("una fecha de 2025 vale");
    else mal("una fecha de 2025 vale", "lo rechaza");

    /* ── Los textos, que son los que lee el duenno en la pantalla ────────── */
    for (int c = APUNTE_CAMPO_IMPORTE; c <= APUNTE_CAMPO_CUANTAS; c++) {
        const char *nombre = apunte_campo_nombre((apunte_campo_t)c);
        const char *limite = apunte_campo_limite((apunte_campo_t)c);
        if (nombre[0] && limite[0] &&
            strcmp(nombre, "El dato") != 0 && strcmp(limite, "no vale") != 0) {
            ok(nombre);
        } else {
            mal("nombre y limite de cada campo", apunte_campo_nombre((apunte_campo_t)c));
        }
    }
    /* Ningun acento roto en la salida: el panel solo tiene los glifos de la
     * fuente es; "kilometros" con tilde tiene que ser UTF-8 valido (dos bytes),
     * y eso se ve en que la cadena mide mas que en ASCII. */
    if (strstr(apunte_campo_nombre(APUNTE_CAMPO_KM), "ó") != NULL) {
        ok("los textos van en UTF-8 (con tilde, no 'kilometros')");
    } else {
        mal("los textos van en UTF-8", "falta la tilde de 'kilómetros'");
    }

    printf("\n%d pruebas de apunte_campos, %d fallos\n", pruebas, fallos);
    return fallos ? 1 : 0;
}
