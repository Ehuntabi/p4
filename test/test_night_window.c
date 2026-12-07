/* La ventana del modo nocturno sin placa: es logica de horas pura.
 *
 * Lo que importa: inicio==fin (24 h, decision del 09-sep-2026 -- main.c decia
 * "nunca" hasta el 01-dic-2026), una franja normal, el cruce de medianoche y
 * los bordes (la hora de fin NO entra). */
#include <stdbool.h>
#include <stdio.h>

#include "../main/night_window.h"
#include "../main/alarma_logica.h"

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

    /* ── A1-N4 (auditoria del 07-dic-2026): la capa de noche de las ALARMAS
     * no hereda el "inicio==fin = las 24 h" del brillo. Si lo heredara, las
     * alarmas de nivel no pitarian nunca y la pantalla diria "silencio
     * nocturno" a mediodia. */
    comprueba("alarma: 12:00 con inicio==fin NO es de noche",
              night_window_contains_alarma(12, 12, 12), false);
    comprueba("alarma: 00:00 con inicio==fin NO es de noche",
              night_window_contains_alarma(0, 12, 12), false);
    comprueba("alarma: 23:00 en 22-7 si es de noche",
              night_window_contains_alarma(23, 22, 7), true);
    comprueba("alarma: 07:00 en 22-7 NO es de noche",
              night_window_contains_alarma(7, 22, 7), false);

    /* Y el efecto que de verdad importa, con night_window + alarma_nivel_eval:
     * con inicio==fin la alarma de nivel PITA a mediodia; con una franja
     * normal de noche se calla; y al hacerse de dia vuelve a pitar. */
    alarma_nivel_t a;
    bool act = false, sil = false, pit = false;

    alarma_nivel_init(&a);
    const bool noche_24h = night_window_contains_alarma(12, 12, 12);
    alarma_nivel_eval(&a, true, noche_24h, 1000, &act, &sil, &pit);
    alarma_nivel_eval(&a, true, noche_24h, 61000, &act, &sil, &pit);
    comprueba("inicio==fin a mediodia: la alarma de nivel pita", pit, true);

    alarma_nivel_init(&a);
    const bool noche_normal = night_window_contains_alarma(23, 22, 7);
    alarma_nivel_eval(&a, true, noche_normal, 1000, &act, &sil, &pit);
    alarma_nivel_eval(&a, true, noche_normal, 61000, &act, &sil, &pit);
    comprueba("franja 22-7 a las 23:00: la alarma de nivel se calla", pit, false);

    const bool de_dia = night_window_contains_alarma(7, 22, 7);
    alarma_nivel_eval(&a, true, de_dia, 62000, &act, &sil, &pit);
    comprueba("a las 07:00 (fin de franja) vuelve a pitar", pit, true);

    if (fallos) {
        printf("night_window: %d FALLOS\n", fallos);
        return 1;
    }
    printf("night_window: OK (24 h del brillo, franja normal, bordes y capa de alarmas)\n");
    return 0;
}
