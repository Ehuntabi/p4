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
#include "data/senso4s_estado.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <lvgl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"

static lv_obj_t *s_lbl;
static lv_obj_t *s_titulo;
static volatile bool s_cambio_en_curso = false;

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
        /* Sin cambios manuales tambien hay que refrescar el titulo del
         * Senso4s: el return de antes lo dejaba congelado en "Bombonas". */
        if (s_titulo) {
            senso4s_estado_t s4;
            senso4s_estado_get(&s4);
            char titulo[48];
            lv_color_t color = UI_COLOR_ORANGE;
            if (!s4.seen) snprintf(titulo, sizeof titulo, LV_SYMBOL_CHARGE "  Bombonas");
            else if (!s4.fresh) {
                snprintf(titulo, sizeof titulo, LV_SYMBOL_CHARGE "  Bombonas --");
                color = UI_COLOR_TEXT_DIM;
            } else if (s4.level_pct >= 0) {
                snprintf(titulo, sizeof titulo, LV_SYMBOL_CHARGE "  Bombonas %d%%", s4.level_pct);
            } else {
                snprintf(titulo, sizeof titulo, LV_SYMBOL_CHARGE "  Bombonas --");
                color = UI_COLOR_YELLOW;
            }
            const char *prev = lv_label_get_text(s_titulo);
            if (!prev || strcmp(prev, titulo) != 0) lv_label_set_text(s_titulo, titulo);
            lv_obj_set_style_text_color(s_titulo, color, 0);
        }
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

    /* El nivel de gas del Senso4s va en el titulo, sin quitarle sitio a las
     * dos lineas del registro manual ni cambiar el alto de la tarjeta. Si no
     * hay lectura fresca, se dice "--" (nunca se inventa un porcentaje). */
    if (s_titulo) {
        senso4s_estado_t s4;
        senso4s_estado_get(&s4);
        char titulo[48];
        lv_color_t color = UI_COLOR_ORANGE;
        if (!s4.seen) {
            snprintf(titulo, sizeof titulo, LV_SYMBOL_CHARGE "  Bombonas");
        } else if (!s4.fresh) {
            snprintf(titulo, sizeof titulo, LV_SYMBOL_CHARGE "  Bombonas --");
            color = UI_COLOR_TEXT_DIM;
        } else if (s4.level_pct >= 0) {
            snprintf(titulo, sizeof titulo, LV_SYMBOL_CHARGE "  Bombonas %d%%",
                     s4.level_pct);
        } else {
            snprintf(titulo, sizeof titulo, LV_SYMBOL_CHARGE "  Bombonas --");
            color = UI_COLOR_YELLOW;
        }
        const char *prev = lv_label_get_text(s_titulo);
        if (!prev || strcmp(prev, titulo) != 0) lv_label_set_text(s_titulo, titulo);
        lv_obj_set_style_text_color(s_titulo, color, 0);
    }
}

/* El resultado se pinta en la tarea de LVGL (el callback original hacia I/O de
 * SD/NVS desde ella; auditoria SD del 20-dic-2026, C8). */
static void cambio_resultado_ui(bool ok)
{
    if (ok) {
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

static void cambio_bombona_tarea(void *arg)
{
    (void)arg;
    const bool ok = bombonas_cambio();   /* NVS + CSV + diario + export */
    if (lvgl_port_lock(1000)) {
        cambio_resultado_ui(ok);
        lvgl_port_unlock();
    } else {
        ESP_LOGW("bombona", "sin cerrojo LVGL para enseñar el resultado del cambio");
    }
    s_cambio_en_curso = false;
    vTaskDelete(NULL);
}

static void do_cambio(void)
{
    if (s_cambio_en_curso) return;
    s_cambio_en_curso = true;
    if (xTaskCreate(cambio_bombona_tarea, "bombona_cambio", 12288, NULL, 3, NULL) != pdPASS) {
        s_cambio_en_curso = false;
        /* Sin memoria para la tarea: se hace en el acto, como antes. */
        cambio_resultado_ui(bombonas_cambio());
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

/* EL BOTON "DESHACER" YA NO ESTA (10-dic-2026). Lo pidio el duenno: ahora los
 * cambios y las compras se gestionan como los repostajes, pulsando la fila en el
 * historico y confirmando el borrado (ver bombona_historial.c). Tener dos formas
 * de borrar (la ultima, a ciegas, y la precisa por fila) solo confundia. */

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
    s_titulo = title;

    lv_obj_t *btns = lv_obj_create(card);
    lv_obj_remove_style_all(btns);
    lv_obj_set_size(btns, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(btns, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 8, 0);

    lv_obj_t *b1 = lv_btn_create(btns);
    /* 210 y no 175: cuando se quito "Deshacer" (11-dic-2026) se encogio el boton
     * y "Cambio de bombona" (fuente 20 + 18 de relleno a cada lado del tema)
     * quedo CORTADO por los dos lados ("ambio de bombon"); se vio en la captura
     * del 14-dic-2026. La fila mide 444 y con 210 + 8 + 130 = 348 entra de sobra. */
    lv_obj_set_size(b1, 210, 44);
    /* Etiqueta de 20 (linea 24) en 44: con el relleno vertical del tema se
     * salia 1 px del area de contenido (SOBRA=1 en Autocaravana, 14-dic-2026).
     * Con 8 cabe (44-16=28) y el texto sigue centrado. */
    lv_obj_set_style_pad_ver(b1, UI_PAD_8, 0);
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
    lv_obj_set_size(b3, 130, 44);
    lv_obj_set_style_pad_ver(b3, UI_PAD_8, 0);   /* SOBRA=1, igual que b1 */
    lv_obj_set_style_bg_color(b3, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_radius(b3, 8, 0);
    lv_obj_t *l3 = lv_label_create(b3);
    lv_label_set_text(l3, "Historial");
    lv_obj_set_style_text_font(l3, &lv_font_montserrat_20_es, 0);
    lv_obj_center(l3);
    lv_obj_add_event_cb(b3, historial_cb, LV_EVENT_CLICKED, NULL);

    /* El boton "Deshacer" se quito el 10-dic-2026: se borra por fila desde el
     * historico (ver el comentario de arriba). */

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
