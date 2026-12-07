#pragma once
/* La ventana horaria del modo nocturno, en UN solo sitio (01-dic-2026).
 *
 * Habia DOS helpers que contestaban la misma pregunta con semantica OPUESTA
 * cuando start_h == end_h: main.c decia "nunca" y settings_panel.c decia
 * "siempre" (este ultimo es el que se arreglo el 09-sep-2026: al poner
 * inicio==fin el modo nocturno se quedaba mudo y parecia roto). Los dos estaban
 * en uso, asi que el estado que enseñaba Ajustes y el brillo que aplicaba
 * main.c podian no coincidir justo en ese caso. La regla de aqui es la del
 * 09-sep: inicio==fin = las 24 h.
 *
 * Vive aparte de ui_state a proposito: no incluye LVGL ni sabe de la UI, asi
 * que se prueba en el PC (test/test_night_window.c).
 */
#include <stdbool.h>
#include <stdint.h>

/* ¿La hora 'now_h' (0..23) cae dentro de la franja que empieza en 'start_h' y
 * acaba en 'end_h' (fin EXCLUSIVO)? Si start_h > end_h, cruza medianoche. */
bool night_window_contains(int now_h, uint8_t start_h, uint8_t end_h);

/* ¿Es de noche AHORA con esa configuracion? false si el modo nocturno esta
 * apagado o si el RTC todavia no tiene hora valida (epoch anterior a 2001). */
bool night_is_now(bool enabled, uint8_t start_h, uint8_t end_h);

/* La misma pregunta para la CAPA DE NOCHE DE LAS ALARMAS, que no comparte el
 * caso extremo del brillo: aqui inicio==fin = "sin franja nocturna", NO 24 h.
 * Con las 24 h, las alarmas de nivel no pitarian nunca (A1-N4, 07-dic-2026). */
bool night_window_contains_alarma(int now_h, uint8_t start_h, uint8_t end_h);
bool night_is_now_alarma(bool enabled, uint8_t start_h, uint8_t end_h);
