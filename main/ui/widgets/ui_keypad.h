#pragma once
/* ui_keypad.h — teclado NUMERICO en pantalla, para teclear un dato sobre un
 * dialogo modal (importe, litros, km, cuantas, precio o una fecha/hora).
 *
 * POR QUE UNO PROPIO Y NO EL DE LVGL (11-dic-2026). La P4 ya tiene un
 * `lv_keyboard` global atado al tabview de Ajustes (ta_event_cb): al enfocar un
 * campo de texto, encoge el tabview y enseña el teclado. Eso vale para una
 * pagina, pero NO para un modal que flota por encima de todo: el teclado se
 * pegaria a la pagina de debajo, que no es la que se esta editando.
 *
 * Aqui el teclado es parte del modal: se abre solo, se cierra solo y no toca el
 * layout de ninguna pagina. Las teclas son grandes (140x64) porque se pulsan
 * con el dedo y, muchas veces, parado en una gasolinera.
 *
 * Modos:
 *   - UI_KEYPAD_TEXTO : numero con coma decimal (importe, litros, km, cuantas).
 *   - UI_KEYPAD_FECHA : 8 digitos que se pintan como DD/MM/AAAA.
 *   - UI_KEYPAD_HORA  : 4 digitos que se pintan como HH:MM.
 * En los dos ultimos el callback recibe los DIGITOS tal cual ("04122026"), y es
 * el que llama quien los convierte (con apunte_csv_hora, que ya esta probado).
 */
#include <lvgl.h>
#include <stdbool.h>
#include <stddef.h>

#include "ui_style.h"
#include "fonts/fonts_es.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_KEYPAD_TEXTO = 0,
    UI_KEYPAD_FECHA,
    UI_KEYPAD_HORA,
} ui_keypad_modo_t;

typedef struct {
    const char *title;      /* "Importe (EUR)" */
    const char *inicial;    /* texto de partida ("" = vacio) */
    size_t      max_len;    /* tope de caracteres/digitos (0 = 12) */
    ui_keypad_modo_t modo;
    bool        decimales;  /* enseña la tecla de la coma (solo TEXTO) */
    /* Se llama al pulsar Aceptar, con el texto tecleado. Puede ser NULL. */
    void      (*on_ok)(const char *texto);
} ui_keypad_cfg_t;

/* Abre el teclado sobre lv_layer_top(). Lo cierra Aceptar (tras llamar a
 * on_ok), Cancelar, o ui_keypad_cerrar(). Solo hay uno a la vez: abrir otro
 * cierra el anterior. Devuelve la raiz del overlay (el borrado es de aqui). */
lv_obj_t *ui_keypad_open(const ui_keypad_cfg_t *cfg);

/* Cierra el teclado si esta abierto. Seguro de llamar siempre. */
void ui_keypad_cerrar(void);

/* true si hay un teclado abierto (para no apilar dos). */
bool ui_keypad_abierto(void);

#ifdef __cplusplus
}
#endif
