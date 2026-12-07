/* test_gas_frigo_logica.c — la deteccion de quemador del gas, en el PC.
 *
 * Lo que se vigila: que la onda se detecte por subida/bajada y no por umbrales
 * absolutos (invierno/verano), que el ruido no cambie el estado, que 12 V/220 V
 * fuercen OFF, que un cambio de modo no cuente el calor residual, que una
 * temperatura invalida (-127/-126 y el power-on de 85,0 C) no invente un
 * quemador encendido y que solo se sumen los tramos con bajada real. */
#include <stdio.h>
#include <math.h>
#include "data/gas_frigo_logica.h"

static int fallos;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FALLO: %s\n", msg); fallos++; } } while (0)

/* Los casos 1-5 no miran el tiempo: un sample cada 3 s, como en la placa. */
static bool paso(gas_detector_t *d, float t, bool electrico)
{
    return gas_detector_paso(d, t, 3000u, electrico);
}

int main(void)
{
    gas_detector_t d;

    /* 1) Arranca apagado y con 2 C de subida se enciende; con 2 C de bajada
     *    desde el maximo se apaga. La meseta mantiene el estado. */
    gas_detector_init(&d, 30.0f);
    CHECK(!paso(&d, 30.0f, false), "arranca apagado");
    CHECK(!paso(&d, 31.0f, false), "1 C no enciende");
    CHECK(paso(&d, 32.0f, false), "2 C enciende");
    CHECK(paso(&d, 40.0f, false), "sube con el quemador");
    CHECK(paso(&d, 39.0f, false), "1 C de bajada no apaga");
    CHECK(!paso(&d, 38.0f, false), "2 C justos desde el maximo (40) apagan");
    CHECK(!paso(&d, 37.0f, false), "sigue apagado");
    CHECK(!paso(&d, 36.0f, false), "sigue apagado bajando");

    /* 2) Onda de invierno mas baja: el mismo criterio, sin umbrales absolutos. */
    gas_detector_init(&d, 10.0f);
    CHECK(!paso(&d, 10.5f, false), "invierno: ruido no enciende");
    CHECK(paso(&d, 12.1f, false), "invierno: +2.1 C enciende");
    CHECK(paso(&d, 18.0f, false), "invierno: sigue encendido");
    CHECK(!paso(&d, 15.9f, false), "invierno: -2.1 C apaga");

    /* 3) Ruido de +-0.5 C alrededor de una meseta: no cambia el estado. */
    gas_detector_init(&d, 45.0f);
    CHECK(paso(&d, 47.0f, false), "entra en ON con la meseta alta");
    for (int i = 0; i < 10; i++) {
        float n = (i & 1) ? 47.4f : 46.6f;
        CHECK(paso(&d, n, false), "el ruido no apaga");
    }

    /* 4) 12 V/220 V: fuerza OFF; al volver al gas no cuenta el residual. */
    gas_detector_init(&d, 30.0f);
    CHECK(paso(&d, 33.0f, false), "quemador ON antes de pasar a 220 V");
    CHECK(!paso(&d, 45.0f, true), "con 220 V no hay quemador");
    CHECK(!paso(&d, 44.0f, true), "sigue sin quemador");
    CHECK(!paso(&d, 43.0f, false), "al volver al gas, el residual no enciende");
    CHECK(!paso(&d, 42.0f, false), "sigue apagado");
    CHECK(!paso(&d, 41.0f, false), "sigue apagado (bajando)");
    CHECK(!paso(&d, 40.0f, false), "no enciende con el residual: sigue apagado");

    /* 5) Sonda invalida: OFF y no se inventa nada. */
    gas_detector_init(&d, 40.0f);
    CHECK(!paso(&d, -127.0f, false), "-127 no enciende");
    CHECK(!paso(&d, -126.0f, false), "sigue sin dato");
    CHECK(!paso(&d, -30.0f, false), "vuelve el dato pero aun no hay flanco");
    CHECK(paso(&d, -28.0f, false), "subida de 2 desde el minimo -> ON");

    /* 5b) 85,0 C EXACTOS es el power-on del DS18B20 (registro 0x0550), no una
     *     temperatura: se rechaza igual que -127 (A2-06, auditoria 07-dic-2026). */
    gas_detector_init(&d, 40.0f);
    CHECK(!paso(&d, 85.0f, false), "85,0 (power-on del DS18B20) no enciende");
    CHECK(!paso(&d, 85.0f, false), "85,0 sigue sin ser un dato");
    CHECK(!paso(&d, 41.0f, false), "vuelve el dato pero aun no hay flanco de 2 C");
    CHECK(paso(&d, 43.0f, false), "con dato bueno, +2 C si enciende");

    /* 6) A8-N1 (auditoria del 07-dic-2026): un ON que no acaba en una bajada
     *    REAL no suma gas. Con el frigo apagado las aletas suben al ambiente y
     *    antes eso se contaba como quemador horas y horas. */
    gas_detector_init(&d, 30.0f);
    CHECK(!gas_detector_confirmado_ms(&d), "sin tramo no hay nada confirmado");
    CHECK(paso(&d, 32.0f, false), "el ambiente calienta las aletas: detector ON");
    for (int i = 0; i < 60; i++) paso(&d, 32.0f, false);   /* 3 min encendido */
    CHECK(gas_detector_confirmado_ms(&d) == 0,
          "un ON sin bajada posterior NO se suma todavia");

    /* La bajada real cierra el ciclo y entonces si se confirma el tramo. */
    CHECK(!paso(&d, 29.9f, false), "bajada de 2,1 C: OFF real");
    {
        const uint32_t conf = gas_detector_confirmado_ms(&d);
        CHECK(conf > 0, "al cerrar el ciclo se confirma el tramo ON");
        CHECK(conf == 61u * 3000u, "se confirma el tramo completo (61 muestras de 3 s)");
        CHECK(gas_detector_confirmado_ms(&d) == 0, "recoger lo confirmado lo pone a cero");
    }

    /* 7) Forzar OFF por 12 V/220 V DESCARTA el tramo: no se puede confirmar. */
    gas_detector_init(&d, 30.0f);
    CHECK(paso(&d, 33.0f, false), "ON antes de pasar a 220 V");
    for (int i = 0; i < 60; i++) paso(&d, 33.0f, false);
    CHECK(!paso(&d, 33.0f, true), "220 V fuerza OFF");
    CHECK(gas_detector_confirmado_ms(&d) == 0,
          "el tramo cortado por 220 V se descarta, no se suma");

    /* 8) Un tramo larguisimo (calor ambiental de la nevera apagada) se
     *    descarta aunque algun dia baje: pasa de la cota de plausibilidad. */
    gas_detector_init(&d, 30.0f);
    CHECK(paso(&d, 32.0f, false), "ON ambiental");
    for (int i = 0; i < 200; i++)
        gas_detector_paso(&d, 32.0f, 60000u, false);   /* 200 min encendido */
    CHECK(!gas_detector_paso(&d, 29.0f, 60000u, false), "baja al cabo de horas");
    CHECK(gas_detector_confirmado_ms(&d) == 0,
          "el tramo de mas de 3 h se descarta por implausible");

    if (fallos) { printf("test_gas_frigo_logica: %d FALLO(S)\n", fallos); return 1; }
    printf("test_gas_frigo_logica: OK (onda por pendiente, ruido, 12V/220V, sonda invalida y solo ciclos cerrados)\n");
    return 0;
}
