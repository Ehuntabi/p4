#pragma once
/* Chrome comun de los dialogos modales que se pintan sobre lv_layer_top().
 *
 * Antes habia SEIS copias a mano del mismo bloque (fondo oscurecido + tarjeta
 * 600x280 + titulo + texto + fila de botones): settings_dialogs.c (la canonica),
 * settings_victron_keys.c (aviso y confirmacion), gallery.c, frigo_panel.c y
 * view_overview.c. Las copias ya se habian separado en detalles (560x240 en dos,
 * fuentes 20/24/28, una con el texto del boton en oscuro...), asi que este
 * helper recibe esos detalles por configuracion: cada sitio pasa SOLO lo que se
 * sale del estilo de siempre, y su dialogo se sigue viendo igual que antes.
 *
 * Los botones se distinguen por user_data (NULL = cancelar, (void *)1 = OK),
 * nunca por el texto: un cambio de wording no puede invertir que hace cada uno.
 */
#include <lvgl.h>

#include "ui_style.h"
#include "fonts/fonts_es.h"

typedef struct {
    /* Contenido. 'title' y 'msg' son obligatorios. Si 'cancel_txt' es NULL no
     * se crea el boton de cancelar; si 'ok_txt' es NULL, no se crea el de OK. */
    const char *title;
    const char *msg;
    const char *cancel_txt;
    const char *ok_txt;
    /* Un unico callback para los dos botones, como en cada sitio de antes:
     * mira lv_event_get_user_data(e) (NULL = cancelar, otro = OK). */
    lv_event_cb_t on_btn;

    /* Aspecto: los valores de UI_MODAL_CFG_INIT son "los de siempre". */
    lv_coord_t w, h;              /* tarjeta: 600x280 */
    lv_coord_t border_w;          /* borde: 2 */
    lv_color_t color;             /* borde, titulo y boton OK */
    const lv_font_t *title_font;  /* UI_FONT_TITLE */
    const lv_font_t *btn_font;    /* UI_FONT_VALUE */
    lv_coord_t btn_w, btn_h;      /* 220x60; LV_SIZE_CONTENT = al texto */
    lv_coord_t btn_radius;        /* 12; -1 = no fijar (dejar el del tema) */
    bool ok_text_dark;            /* texto del OK en UI_COLOR_BG (aviso frigo) */
    bool dlg_no_scroll;           /* la tarjeta no enseña barra aunque sobre alto */
} ui_modal_cfg_t;

/* Estilo de siempre. Uso:
 *     ui_modal_cfg_t cfg = UI_MODAL_CFG_INIT;
 *     cfg.title = "..."; cfg.msg = "..."; cfg.ok_txt = "..."; ...
 *     lv_obj_t *m = ui_modal_open(&cfg);
 * OJO: solo vale para una variable LOCAL (lv_color_hex no es una constante de
 * compilacion); no sirve para inicializar un static.
 */
#define UI_MODAL_CFG_INIT { \
    .w = 600, .h = 280, .border_w = 2, .color = UI_COLOR_ORANGE, \
    .title_font = UI_FONT_TITLE, .btn_font = UI_FONT_VALUE, \
    .btn_w = 220, .btn_h = 60, .btn_radius = 12, .ok_text_dark = false, \
    .dlg_no_scroll = false }

/* Crea el overlay (hijo de lv_layer_top()) y devuelve la raiz, o NULL si falta
 * title/msg. El borrado sigue siendo de quien llama: guarda el puntero y haz
 * lv_obj_del() en sus botones/cierres, como antes. */
lv_obj_t *ui_modal_open(const ui_modal_cfg_t *cfg);
