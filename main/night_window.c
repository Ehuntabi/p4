#include "night_window.h"

#include <time.h>

bool night_window_contains(int now_h, uint8_t start_h, uint8_t end_h)
{
    /* Inicio==Fin = las 24 h, no "nunca". Es la decision del 09-sep-2026 (el
     * usuario llego ahi con los botones +/- y el modo nocturno se quedo mudo,
     * pareciendo roto). main.c tenia la lectura contraria hasta el 01-dic-2026:
     * ver el comentario de night_window.h. */
    if (start_h == end_h) return true;
    if (start_h < end_h)  return now_h >= start_h && now_h < end_h;
    /* Cruza medianoche (p. ej. 22 -> 7). */
    return now_h >= start_h || now_h < end_h;
}

/* La hora local, o false si el RTC todavia no tiene hora valida (epoch
 * anterior a 2001). Comun a las dos variantes de night_is_now. */
static bool hora_local(int *hora)
{
    const time_t ahora = time(NULL);
    if (ahora < 1000000000L) return false;
    struct tm tm_local;
    localtime_r(&ahora, &tm_local);
    *hora = tm_local.tm_hour;
    return true;
}

bool night_is_now(bool enabled, uint8_t start_h, uint8_t end_h)
{
    int h;
    if (!enabled || !hora_local(&h)) return false;
    return night_window_contains(h, start_h, end_h);
}

bool night_window_contains_alarma(int now_h, uint8_t start_h, uint8_t end_h)
{
    /* inicio==fin = las 24 h para el BRILLO (09-sep), pero NO para callar el
     * pitido: con las 24 h, las alarmas de nivel no pitarian NUNCA y la
     * pantalla diria "silencio nocturno" a mediodia (A1-N4, auditoria del
     * 07-dic-2026). Para la capa de noche de las alarmas, inicio==fin es
     * "sin franja nocturna". */
    if (start_h == end_h) return false;
    return night_window_contains(now_h, start_h, end_h);
}

bool night_is_now_alarma(bool enabled, uint8_t start_h, uint8_t end_h)
{
    int h;
    if (!enabled || !hora_local(&h)) return false;
    return night_window_contains_alarma(h, start_h, end_h);
}
