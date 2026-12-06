/* repostaje_card.c — tarjeta "Repostajes" de Ajustes -> Autocaravana.
 *
 * Pedido del dueno (06-dic-2026): "un boton historial de repostajes y bien
 * maquetado Fecha-km-precio litro-litros-total". La tabla vive en
 * repostaje_historial.c; aqui solo esta la puerta.
 *
 * La tarjeta va a MITAD DE ANCHO, compartiendo fila con la de Bombonas
 * (peticion del dueno, 06-dic-2026: "la card bombonas y repostajes en la misma
 * fila"): asi la pagina de Autocaravana cabe sin desplazarse. Las dos tarjetas
 * de la fila acaban con el mismo alto y su contenido se reparte dentro, que es
 * lo que hace que no parezcan de dos tamanos.
 */
#include "settings_panel.h"
#include "settings_common.h"
#include "ui.h"                   /* ui_get_state() / ui_show_repostaje_historial() */
#include "ui/widgets/ui_card.h"   /* paleta compartida (UI_COLOR_CARD) */
#include "fonts/fonts_es.h"

#include <lvgl.h>

static void historial_cb(lv_event_t *e)
{
    (void)e;
    ui_show_repostaje_historial(ui_get_state());
}

lv_obj_t *create_repostaje_card(lv_obj_t *cont)
{
    lv_obj_t *card = lv_obj_create(cont);
    lv_obj_set_width(card, lv_pct(48));   /* comparte fila con Bombonas */
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, UI_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_GREEN, 0);   /* verde: gasoil */
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_radius(card, UI_RADIUS_CARD, 0);
    lv_obj_set_style_pad_hor(card, 16, 0);
    lv_obj_set_style_pad_ver(card, 4, 0);
    lv_obj_set_style_pad_gap(card, 4, 0);
    lv_obj_set_layout(card, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    /* Contenido repartido por el alto de la tarjeta, como las vecinas: al
     * compartir fila con Bombonas las dos acaban con el mismo alto. */
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(card);
    lv_obj_set_style_text_font(title, UI_FONT_VALUE, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_GREEN, 0);
    lv_label_set_text(title, "Repostajes");
    ui_card_wrap_title(card, title, UI_COLOR_GREEN);

    lv_obj_t *btn = lv_btn_create(card);
    lv_obj_set_size(btn, 130, 44);
    lv_obj_set_style_bg_color(btn, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_radius(btn, UI_RADIUS_CTRL, 0);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "Historial");
    lv_obj_set_style_text_font(lbl, UI_FONT_TEXT, 0);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, historial_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *hint = lv_label_create(card);
    lv_obj_set_style_text_font(hint, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(hint, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_width(hint, lv_pct(100));
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_height(hint, 40);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_DOT);
    lv_label_set_text(hint, "Fecha, km, precio/L,\nlitros y total.");
    return card;
}
