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
 *
 * LA LINEA DE LA ULTIMA RECOGIDA (10-dic-2026): el duenno queria enterarse de
 * como fue la ultima importacion de los historicos de la tarjeta SIN el cable
 * puesto. Los dos numeros los deja historicos_sd_importar() en la NVS
 * (historicos_sd_ultima()), y aqui se enseñan como una segunda linea
 * informativa, al pie de la tarjeta.
 *
 * POR QUE EN ESTA TARJETA Y NO COMO PIE DE LA PAGINA: las cuatro tarjetas de
 * Autocaravana ya llenan la pantalla y populate_autocaravana() reparte el hueco
 * que sobra (ver alli); una fila nueva de pie obligaria a quitarle ~34 px a las
 * tarjetas y, si no sobraban, la pagina empezaria a desplazarse. Aqui el alto
 * NO cambia: la pista que habia ("Fecha, km, precio/L, litros y total.") media
 * 40 px por dos renglones de 14 px, y las dos lineas de ahora son exactamente
 * esos dos renglones (18 + 4 de separacion + 18 = 40). Y el sitio tiene sentido:
 * los apuntes que trae la tarjeta son justo los de este historico (y los de
 * bombonas), y el boton de al lado es el que los enseña.
 */
#include "settings_panel.h"
#include "settings_common.h"
#include "ui.h"                   /* ui_get_state() / ui_show_repostaje_historial() */
#include "ui/widgets/ui_card.h"   /* paleta compartida (UI_COLOR_CARD) */
#include "fonts/fonts_es.h"
#include "data/historicos_sd.h"   /* historicos_sd_ultima(): como fue la recogida */

#include <stdio.h>
#include <time.h>
#include <lvgl.h>

/* La etiqueta de "ultima recogida de la tarjeta" (la crea create_repostaje_card
 * y la refresca repostaje_tarjeta_refresh). */
static lv_obj_t *s_lbl_ultima = NULL;

static void historial_cb(lv_event_t *e)
{
    (void)e;
    ui_show_repostaje_historial(ui_get_state());
}

/* Pinta la linea con lo que hay AHORA en la NVS. Sin comprobar si se ve: eso lo
 * hace el refresco periodico (abajo), y al construir la tarjeta hay que dejarla
 * escrita aunque el menu aun no la de por visible (si no, saldria vacia hasta
 * el primer tick). */
static void pintar_ultima(void)
{
    if (s_lbl_ultima == NULL) return;

    int n = 0;
    uint32_t epoch = 0;
    historicos_sd_ultima(&n, &epoch);

    char buf[96];
    if (epoch == 0) {
        /* Esta placa no ha leido nunca la tarjeta (o la NVS se borro). Es el
         * "--" que pidio el duenno, que NO es lo mismo que "0 apuntes": eso es
         * una lectura que si se hizo y no traia nada. */
        snprintf(buf, sizeof buf, "Última recogida de la tarjeta: --");
    } else if (epoch < 1000000000u) {
        /* Reloj sin poner en hora (mismo corte que el resto de historicos): la
         * fecha apuntada no identifica nada, pero el numero si vale. */
        snprintf(buf, sizeof buf, "Última recogida de la tarjeta: %d apuntes", n);
    } else {
        const time_t t = (time_t)epoch;
        struct tm tm_l;
        localtime_r(&t, &tm_l);
        snprintf(buf, sizeof buf,
                 "Última recogida de la tarjeta: %d apuntes (%02d/%02d %02d:%02d)",
                 n, tm_l.tm_mday, tm_l.tm_mon + 1, tm_l.tm_hour, tm_l.tm_min);
    }
    lv_label_set_text(s_lbl_ultima, buf);
}

/* La linea de la ultima recogida. Se refresca desde sd_trip_timer_cb
 * (settings_panel.c), el timer de 1 s que ya refresca la etiqueta de la
 * Bombonas: la pagina se puede abrir ANTES de que acabe la importacion de
 * arranque (~14 s, main.c -> init_telemetry), asi que leerla una sola vez al
 * construirla dejaria "--" para siempre. La funcion sale sola si la tarjeta no
 * esta en pantalla; abrir la NVS dos claves por segundo, y solo entonces, es
 * lo mismo que ya hace bombona_label_refresh(). */
void repostaje_tarjeta_refresh(void)
{
    if (s_lbl_ultima == NULL || !lv_obj_is_visible(s_lbl_ultima)) return;
    pintar_ultima();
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
    /* SOBRA=1 en Autocaravana (14-dic-2026): etiqueta de 20 (linea 24) en 44
     * con el relleno vertical del tema; con 8 cabe (44-16=28) y no se mueve. */
    lv_obj_set_style_pad_ver(btn, UI_PAD_8, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_radius(btn, UI_RADIUS_CTRL, 0);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "Historial");
    lv_obj_set_style_text_font(lbl, UI_FONT_TEXT, 0);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, historial_cb, LV_EVENT_CLICKED, NULL);

    /* ── Las dos lineas informativas del pie ──────────────────────────────
     * Ojo con el ALTO: esta tarjeta comparte fila con Bombonas, que es la que
     * manda en el alto de la pareja, pero la pagina de Autocaravana entra
     * justa. La pista de antes media 40 px (dos renglones de 14 px forzados a
     * mano); las dos lineas de ahora suman lo mismo (18 + 4 + 18 = 40), asi
     * que la tarjeta NO crece y la pagina sigue cabiendo. */
    lv_obj_t *hint = lv_label_create(card);
    lv_obj_set_style_text_font(hint, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(hint, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_width(hint, lv_pct(100));
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_DOT);
    /* Una sola linea, sin salto a mano: "Fecha, km, precio/L," + "litros y
     * total." eran dos renglones y ahora ese segundo renglon es la linea de la
     * recogida. */
    lv_label_set_text(hint, "Fecha, km, precio/L, litros y total.");

    /* La linea de la ultima recogida de la tarjeta (10-dic-2026): misma fuente
     * y mismo gris que la pista de arriba, que es como se escriben las lineas
     * informativas en estas tarjetas. */
    s_lbl_ultima = lv_label_create(card);
    lv_obj_set_style_text_font(s_lbl_ultima, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_lbl_ultima, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_width(s_lbl_ultima, lv_pct(100));
    lv_obj_set_style_text_align(s_lbl_ultima, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_lbl_ultima, LV_LABEL_LONG_DOT);
    /* Se pinta ya con lo que haya en la NVS (si la importacion de arranque
     * termino antes de abrir la pagina, ya sale el dato bueno); si se abre
     * antes, sd_trip_timer_cb la repinta en cuanto el dato cambie. */
    pintar_ultima();
    return card;
}
