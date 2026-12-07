/* test_gas_frigo_logica.c — la deteccion de quemador del gas, en el PC.
 *
 * Lo que se vigila: que la onda se detecte por subida/bajada y no por umbrales
 * absolutos (invierno/verano), que el ruido no cambie el estado, que 12 V/220 V
 * fuercen OFF, que un cambio de modo no cuente el calor residual y que una
 * temperatura invalida no invente un quemador encendido. */
#include <stdio.h>
#include <math.h>
#include "data/gas_frigo_logica.h"

static int fallos;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FALLO: %s\n", msg); fallos++; } } while (0)

int main(void)
{
    gas_detector_t d;

    /* 1) Arranca apagado y con 2 C de subida se enciende; con 2 C de bajada
     *    desde el maximo se apaga. La meseta mantiene el estado. */
    gas_detector_init(&d, 30.0f);
    CHECK(!gas_detector_paso(&d, 30.0f, false), "arranca apagado");
    CHECK(!gas_detector_paso(&d, 31.0f, false), "1 C no enciende");
    CHECK(gas_detector_paso(&d, 32.0f, false), "2 C enciende");
    CHECK(gas_detector_paso(&d, 40.0f, false), "sube con el quemador");
    CHECK(gas_detector_paso(&d, 39.0f, false), "1 C de bajada no apaga");
    CHECK(!gas_detector_paso(&d, 38.0f, false), "2 C justos desde el maximo (40) apagan");
    CHECK(!gas_detector_paso(&d, 37.0f, false), "sigue apagado");
    CHECK(!gas_detector_paso(&d, 36.0f, false), "sigue apagado bajando");

    /* 2) Onda de invierno mas baja: el mismo criterio, sin umbrales absolutos. */
    gas_detector_init(&d, 10.0f);
    CHECK(!gas_detector_paso(&d, 10.5f, false), "invierno: ruido no enciende");
    CHECK(gas_detector_paso(&d, 12.1f, false), "invierno: +2.1 C enciende");
    CHECK(gas_detector_paso(&d, 18.0f, false), "invierno: sigue encendido");
    CHECK(!gas_detector_paso(&d, 15.9f, false), "invierno: -2.1 C apaga");

    /* 3) Ruido de +-0.5 C alrededor de una meseta: no cambia el estado. */
    gas_detector_init(&d, 45.0f);
    CHECK(gas_detector_paso(&d, 47.0f, false), "entra en ON con la meseta alta");
    for (int i = 0; i < 10; i++) {
        float n = (i & 1) ? 47.4f : 46.6f;
        CHECK(gas_detector_paso(&d, n, false), "el ruido no apaga");
    }

    /* 4) 12 V/220 V: fuerza OFF; al volver al gas no cuenta el residual. */
    gas_detector_init(&d, 30.0f);
    CHECK(gas_detector_paso(&d, 33.0f, false), "quemador ON antes de pasar a 220 V");
    CHECK(!gas_detector_paso(&d, 45.0f, true), "con 220 V no hay quemador");
    CHECK(!gas_detector_paso(&d, 44.0f, true), "sigue sin quemador");
    CHECK(!gas_detector_paso(&d, 43.0f, false), "al volver al gas, el residual no enciende");
    CHECK(!gas_detector_paso(&d, 42.0f, false), "sigue apagado");
    CHECK(!gas_detector_paso(&d, 41.0f, false), "sigue apagado (bajando)");
    CHECK(!gas_detector_paso(&d, 40.0f, false), "no enciende con el residual: sigue apagado");

    /* 5) Sonda invalida: OFF y no se inventa nada. */
    gas_detector_init(&d, 40.0f);
    CHECK(!gas_detector_paso(&d, -127.0f, false), "-127 no enciende");
    CHECK(!gas_detector_paso(&d, -126.0f, false), "sigue sin dato");
    CHECK(!gas_detector_paso(&d, -30.0f, false), "vuelve el dato pero aun no hay flanco");
    CHECK(gas_detector_paso(&d, -28.0f, false), "subida de 2 desde el minimo -> ON");

    if (fallos) { printf("test_gas_frigo_logica: %d FALLO(S)\n", fallos); return 1; }
    printf("test_gas_frigo_logica: OK (onda por pendiente, ruido, 12V/220V y sonda invalida)\n");
    return 0;
}
