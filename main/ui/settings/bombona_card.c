/* Tarjeta "Bombonas" de Ajustes -> Autocaravana: un boton para apuntar el
 * cambio y la estadistica de cuanto duran.
 *
 * Por que existe (peticion del usuario, 24-ago-2026): COMPRAR una bombona ya lo
 * apunta el cuaderno de la cabina como gasto, pero comprarla y usarla son dos
 * momentos distintos -- puede pasarse meses de repuesto en el hueco. Lo que
 * mide cuanto dura es el CAMBIO, y eso no se apuntaba en ningun sitio.
 *
 * Va en la P4 y no en la 3,5" a proposito: la bombona se cambia con el vehiculo
 * parado y por fuera, que es justo donde esta esta pantalla. Lo que se decide
 * conduciendo va en la de la cabina (ver la nota del proyecto sobre eso).
 */
#include "settings_panel.h"
#include "settings_common.h"
#include "ui.h"                   /* ui_get_state() / ui_show_bombona_historial() */
#include "ui/widgets/ui_card.h"   /* paleta compartida (UI_COLOR_CARD) */
#include "fonts/fonts_es.h"
#include "data/bombonas.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <lvgl.h>

static lv_obj_t *s_lbl;

/* La tarjeta comparte fila con la de Repostajes (06-dic-2026), asi que la
 * etiqueta va a media pantalla: caben DOS lineas cortas. Antes el texto era
 * largo ("... | lleva N dias" + "(ultimas: ...)") y en el ancho nuevo se
 * cortaba con puntos; lo que no cabe se ha quitado, no se ha escondido. */
void bombona_label_refresh(void)
{
    if (!s_lbl || !lv_obj_is_visible(s_lbl)) return;

    bombonas_t b;
    bombonas_get(&b);
    char buf[192];

    if (b.n == 0) {
        snprintf(buf, sizeof(buf),
                 "Todavía no hay ningún cambio.\n"
                 "Pulsa el botón al cambiarla.");
        lv_label_set_text(s_lbl, buf);
        return;
    }

    char puesta[24];
    time_t t = (time_t)b.cambios[b.n - 1];
    struct tm tm_l;
    localtime_r(&t, &tm_l);
    strftime(puesta, sizeof(puesta), "%d/%m/%Y", &tm_l);

    int dias = bombonas_dias_actual();
    float media = bombonas_media_dias();

    snprintf(buf, sizeof(buf), "Puesta el %s", puesta);
    if (dias >= 0) {
        size_t u = strlen(buf);
        u += (size_t)snprintf(buf + u, sizeof(buf) - u, "\nLleva %d día%s",
                              dias, dias == 1 ? "" : "s");
        /* Todo lo demas va en la SEGUNDA linea: la etiqueta mide dos lineas
         * (UI_TAB_H) y una tercera se veria cortada. Si ya dura de mas, el
         * aviso manda sobre la media -- es lo que hay que mirar. */
        if (bombonas_pasada()) {
            snprintf(buf + u, sizeof(buf) - u, "  -  al caer");
        } else if (media > 0.0f) {
            snprintf(buf + u, sizeof(buf) - u, "  -  media %.0f", (double)media);
        }
    }
    lv_label_set_text(s_lbl, buf);
    /* En ambar cuando se ha pasado, en gris el resto del tiempo. El color lo
     * ves de reojo; el texto hay que leerlo. */
    lv_obj_set_style_text_color(s_lbl,
        bombonas_pasada() ? UI_COLOR_YELLOW : UI_COLOR_TEXT_DIM, 0);
}

static void do_cambio(void)
{
    if (bombonas_cambio()) {
        bombona_label_refresh();
    } else {
        /* Dos motivos posibles y distintos (A2-05, auditoria del 07-dic-2026):
         * el reloj sin poner en hora o una NVS que no acepta el apunte. Antes
         * solo se hablaba del reloj y, si fallaba la NVS, el texto mentia. En
         * ninguno de los dos casos el cambio se ha guardado. */
        ui_show_info_dialog(LV_SYMBOL_WARNING "  No he podido apuntarlo",
            "La pantalla no ha guardado el cambio.\n\n"
            "O no tiene la hora en hora (espera al GPS o a la\n"
            "red), o la memoria interna no lo ha aceptado.");
    }
}

static void cambio_cb(lv_event_t *e)
{
    (void)e;
    ui_show_confirm_dialog(LV_SYMBOL_REFRESH "  Cambio de bombona",
        "Apuntar que acabas de poner una bombona nueva?\n\n"
        "Es lo que mide cuanto dura cada una, asi que\n"
        "solo al CAMBIARLA, no al comprarla.",
        "Apuntar", do_cambio);
}

static void do_deshacer(void)
{
    /* Si la NVS no acepta el borrado, bombonas_deshacer() devuelve false y el
     * cambio sigue apuntado: la pantalla lo dice en vez de refrescar como si se
     * hubiera deshecho (A2-05, auditoria del 07-dic-2026). */
    if (bombonas_deshacer()) {
        bombona_label_refresh();
    } else {
        ui_show_info_dialog(LV_SYMBOL_WARNING "  No he podido deshacerlo",
            "O no hay ningún cambio que deshacer, o la memoria\n"
            "interna no ha aceptado el borrado. El ultimo cambio\n"
            "sigue apuntado como estaba.");
    }
}

static void deshacer_cb(lv_event_t *e)
{
    (void)e;
    ui_show_confirm_dialog(LV_SYMBOL_WARNING "  Deshacer",
        "Borrar el ultimo cambio apuntado?\n\n"
        "Para cuando se pulsa sin querer: si no,\n"
        "un toque estropea la estadistica para siempre.",
        "Borrar", do_deshacer);
}

/* Historial: cambios y compras. La pantalla se construye en su propio fichero
 * (bombona_historial.c); aqui solo se pide. */
static void historial_cb(lv_event_t *e)
{
    (void)e;
    ui_show_bombona_historial(ui_get_state());
}

lv_obj_t *create_bombona_card(lv_obj_t *cont)
{
    lv_obj_t *card = lv_obj_create(cont);
    lv_obj_set_width(card, lv_pct(48));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, UI_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_ORANGE, 0);   /* naranja: gas */
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_radius(card, UI_RADIUS_CARD, 0);
    lv_obj_set_style_pad_hor(card, 16, 0);
    lv_obj_set_style_pad_ver(card, 4, 0);
    lv_obj_set_style_pad_gap(card, 4, 0);
    lv_obj_set_layout(card, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    /* Contenido repartido por el alto de la tarjeta (ver create_ausente_card). */
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *title = lv_label_create(card);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24_es, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_ORANGE, 0);
    lv_label_set_text(title, LV_SYMBOL_CHARGE "  Bombonas");

    lv_obj_t *btns = lv_obj_create(card);
    lv_obj_remove_style_all(btns);
    lv_obj_set_size(btns, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(btns, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 8, 0);

    lv_obj_t *b1 = lv_btn_create(btns);
    lv_obj_set_size(b1, 210, 44);
    lv_obj_set_style_bg_color(b1, UI_COLOR_ORANGE, 0);
    lv_obj_set_style_radius(b1, 8, 0);
    lv_obj_t *l1 = lv_label_create(b1);
    lv_label_set_text(l1, "Cambio de bombona");
    lv_obj_set_style_text_font(l1, &lv_font_montserrat_20_es, 0);
    lv_obj_center(l1);
    lv_obj_add_event_cb(b1, cambio_cb, LV_EVENT_CLICKED, NULL);

    /* Historial: cambios de bombona (los que apunta esta pantalla) y compras
     * (las que apunta el cuaderno de la cabina y llegan a la SD). */
    lv_obj_t *b3 = lv_btn_create(btns);
    lv_obj_set_size(b3, 95, 44);
    lv_obj_set_style_bg_color(b3, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_radius(b3, 8, 0);
    lv_obj_t *l3 = lv_label_create(b3);
    lv_label_set_text(l3, "Historial");
    lv_obj_set_style_text_font(l3, &lv_font_montserrat_20_es, 0);
    lv_obj_center(l3);
    lv_obj_add_event_cb(b3, historial_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *b2 = lv_btn_create(btns);
    lv_obj_set_size(b2, 85, 44);
    lv_obj_set_style_bg_color(b2, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_radius(b2, 8, 0);
    lv_obj_t *l2 = lv_label_create(b2);
    lv_label_set_text(l2, "Deshacer");
    lv_obj_set_style_text_font(l2, &lv_font_montserrat_20_es, 0);
    lv_obj_center(l2);
    /* El titulo, SOLO: los botones van debajo (peticion del usuario,
     * 25-sep-2026). En la cabecera compartida se apretaban contra el titulo y el
     * titulo dejaba de estar centrado en la tarjeta. La tarjeta es una columna
     * con el contenido repartido (SPACE_EVENLY) y el cruce centrado, asi que los
     * botones quedan centrados justo debajo del titulo, y el texto del estado
     * debajo de los botones. */
    ui_card_wrap_title(card, title, UI_COLOR_ORANGE);
    lv_obj_add_event_cb(b2, deshacer_cb, LV_EVENT_CLICKED, NULL);

    s_lbl = lv_label_create(card);
    lv_obj_set_style_text_font(s_lbl, &lv_font_montserrat_20_es, 0);
    lv_obj_set_style_text_color(s_lbl, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_width(s_lbl, lv_pct(100));
    /* LONG_DOT y no WRAP, igual que el resto de tarjetas de Ajustes: el wrap al
     * construir ha dado sustos con el watchdog. Pero el texto son DOS lineas
     * ("Todavia no hay ningun cambio apuntado." + "Pulsa el boton..."), y con
     * LONG_DOT la etiqueta se queda con el alto de UNA: la segunda linea no se
     * veia y la primera salia cortada con puntos ("...apuntado...."). Se le da
     * el alto de dos lineas a mano (25-sep-2026, visto en la captura). */
    lv_obj_set_height(s_lbl, UI_TAB_H);
    lv_label_set_long_mode(s_lbl, LV_LABEL_LONG_DOT);
    bombona_label_refresh();
    return card;
}
