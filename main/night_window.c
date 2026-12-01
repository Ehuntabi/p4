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

bool night_is_now(bool enabled, uint8_t start_h, uint8_t end_h)
{
    if (!enabled) return false;
    const time_t ahora = time(NULL);
    if (ahora < 1000000000L) return false;   /* RTC sin hora valida */
    struct tm tm_local;
    localtime_r(&ahora, &tm_local);
    return night_window_contains(tm_local.tm_hour, start_h, end_h);
}
