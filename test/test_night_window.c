/* La ventana del modo nocturno sin placa: es logica de horas pura.
 *
 * Lo que importa: inicio==fin (24 h, decision del 09-sep-2026 -- main.c decia
 * "nunca" hasta el 01-dic-2026), una franja normal, el cruce de medianoche y
 * los bordes (la hora de fin NO entra). */
#include <stdbool.h>
#include <stdio.h>

#include "../main/night_window.h"

static int fallos = 0;

static void comprueba(const char *que, bool obtenido, bool esperado)
{
    if (obtenido != esperado) {
        printf("  FALLO %s: %s (se esperaba %s)\n", que,
               obtenido ? "si" : "no", esperado ? "si" : "no");
        fallos++;
    }
}

int main(void)
{
    /* inicio == fin: las 24 h (el caso que main.c tenia al reves) */
    comprueba("00:00 en 0-0", night_window_contains(0, 0, 0), true);
    comprueba("12:00 en 0-0", night_window_contains(12, 0, 0), true);
    comprueba("23:00 en 0-0", night_window_contains(23, 0, 0), true);

    /* franja normal 22-23: entra a las 22 y NO a las 23 (fin exclusivo) */
    comprueba("21:00 en 22-23", night_window_contains(21, 22, 23), false);
    comprueba("22:00 en 22-23", night_window_contains(22, 22, 23), true);
    comprueba("23:00 en 22-23", night_window_contains(23, 22, 23), false);

    /* cruza medianoche 22-7 */
    comprueba("23:00 en 22-7", night_window_contains(23, 22, 7), true);
    comprueba("00:00 en 22-7", night_window_contains(0, 22, 7), true);
    comprueba("06:00 en 22-7", night_window_contains(6, 22, 7), true);
    comprueba("07:00 en 22-7", night_window_contains(7, 22, 7), false);
    comprueba("12:00 en 22-7", night_window_contains(12, 22, 7), false);

    /* franja de una hora 8-9 */
    comprueba("08:00 en 8-9", night_window_contains(8, 8, 9), true);
    comprueba("09:00 en 8-9", night_window_contains(9, 8, 9), false);

    /* night_is_now: el guard de "modo apagado" no depende del reloj; el de
     * "RTC sin hora valida" no se puede forzar desde aqui (time() es libc). */
    comprueba("apagado no es de noche", night_is_now(false, 0, 0), false);
    comprueba("encendido 0-0 si es de noche", night_is_now(true, 0, 0), true);

    if (fallos) {
        printf("night_window: %d FALLOS\n", fallos);
        return 1;
    }
    printf("night_window: 15 comprobaciones OK\n");
    return 0;
}
