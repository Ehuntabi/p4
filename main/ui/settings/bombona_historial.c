/* bombona_historial.c — pantalla de historico de bombonas.
 *
 * Se abre desde Ajustes -> Autocaravana -> Bombonas con el boton "Historial".
 * Enseña DOS historicos, que son cosas distintas y por eso van en tarjetas
 * separadas:
 *
 *   - CAMBIOS: cuando se puso cada bombona y cuanto duro la anterior. Sale de
 *     la NVS (data/bombonas.c), o sea que se ve aunque la tarjeta falle.
 *   - COMPRAS: cuando se compro cada bombona, cuantas y por cuanto. Desde el
 *     06-dic-2026 sale de la NVS (cada compra se apunta alli al recibir el
 *     apunte); la primera vez se importan los bombonas.csv que ya hubiera en
 *     la SD. Asi el historico no depende de la tarjeta.
 *
 * La lectura de la SD/NVS NO se hace en el callback del boton: la hace
 * hist_task(), y el pintado se hace al final con el cerrojo de LVGL. Asi la
 * pantalla se abre al instante y una tarjeta lenta no congela la UI.
 *
 * MAQUETACION (06-dic-2026): el cuerpo son tres tarjetas de ui_card_create
 * (la misma superficie, borde y sombra que el resto de la app): resumen de la
 * bombona en curso, cambios y compras. Las filas van con separador fino y la
 * tipografia de la guia (UI_FONT_*): el dato (fecha) y el resultado (duracion
 * o importe) en dos extremos, para poder recorrerlas de un vistazo.
 */
#include "ui.h"
#include "ui/widgets/ui_card.h"
#include "data/bombonas.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <lvgl.h>
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "BOMBONA_HIST";

static lv_obj_t *s_scr     = NULL;   /* pantalla propia, NULL = cerrada */
static lv_obj_t *s_prev    = NULL;   /* a donde se vuelve al cerrar */
static lv_obj_t *s_content = NULL;   /* cuerpo desplazable con las tarjetas */
static TaskHandle_t s_task = NULL;

/* Resultado de la ultima lectura. Lo escribe solo hist_task y se pinta con el
 * cerrojo de LVGL tomado, asi que no hace falta nada mas. */
static bombonas_t          s_cambios;
static bombonas_compras_t  s_compras;
static int   s_dias  = -1;
static float s_media = -1.0f;
static bool  s_pasada = false;

/* ── Formato ─────────────────────────────────────────────────────────────── */

static void fecha_txt(uint32_t epoch, char *out, size_t n, bool con_hora)
{
    time_t t = (time_t)epoch;
    struct tm tm_l;
    if (!localtime_r(&t, &tm_l)) { snprintf(out, n, "--"); return; }
    strftime(out, n, con_hora ? "%d/%m/%Y %H:%M" : "%d/%m/%Y", &tm_l);
}

/* "51.80" -> "51,80 EUR" (coma decimal, como se escribe en castellano). Si el
 * precio no venia se deja vacio: mejor no enseñar un 0 que parece gratis. */
static void precio_txt(float precio, const char *moneda, char *out, size_t n)
{
    out[0] = 0;
    if (precio <= 0.0f) return;
    char num[24];
    snprintf(num, sizeof num, "%.2f", (double)precio);
    for (char *p = num; *p; p++) if (*p == '.') *p = ',';
    size_t l = strlen(num);
    if (l >= 3 && num[l - 3] == ',' && num[l - 2] == '0' && num[l - 1] == '0')
        num[l - 3] = 0;                       /* 25,00 -> 25 */
    if (moneda && moneda[0]) snprintf(out, n, "%s %s", num, moneda);
    else                     snprintf(out, n, "%s", num);
}

/* ── Piezas de la maqueta ────────────────────────────────────────────────── */

/* Contenedor vertical transparente, para el cuerpo de una tarjeta. */
static lv_obj_t *caja_columna(lv_obj_t *padre, bool ancho_total)
{
    lv_obj_t *c = lv_obj_create(padre);
    lv_obj_remove_style_all(c);
    lv_obj_set_width(c, ancho_total ? lv_pct(100) : LV_SIZE_CONTENT);
    lv_obj_set_height(c, LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(c, UI_PAD_8, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

/* Tarjeta con cabecera centrada (ui_card_set_title) y devuelve su cuerpo. */
static lv_obj_t *tarjeta(const char *titulo, const char *icono, lv_color_t acento)
{
    lv_obj_t *card = ui_card_create(s_content, acento);
    ui_card_set_title(card, icono, titulo, acento);
    return caja_columna(card, true);
}

static void texto_vacio(lv_obj_t *padre, const char *txt)
{
    lv_obj_t *l = lv_label_create(padre);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT_DIM, 0);
    lv_label_set_text(l, txt);
}

/* Fila de dato: fecha a la izquierda, resultado a la derecha, con un
 * separador fino debajo. El alto (36) deja aire entre filas sin que la
 * tarjeta se estire. */
static void fila(lv_obj_t *padre, const char *izq, const char *der)
{
    lv_obj_t *row = lv_obj_create(padre);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, 36);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(row, UI_PAD_4, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_opa(row, LV_OPA_60, 0);

    lv_obj_t *l = lv_label_create(row);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT_SOFT, 0);
    lv_label_set_text(l, izq);

    lv_obj_t *r = lv_label_create(row);
    lv_obj_set_style_text_font(r, UI_FONT_TEXT_SB, 0);
    lv_obj_set_style_text_color(r, UI_COLOR_TEXT, 0);
    lv_label_set_text(r, der);
}

/* ── Las tres tarjetas ───────────────────────────────────────────────────── */

static void tarjeta_resumen(void)
{
    lv_obj_t *body = tarjeta("BOMBONA EN CURSO", LV_SYMBOL_CHARGE, UI_COLOR_ORANGE);

    if (s_cambios.n == 0) {
        lv_obj_t *l = lv_label_create(body);
        lv_obj_set_style_text_font(l, UI_FONT_VALUE, 0);
        lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
        lv_label_set_text(l, "Sin cambios todavía");
        texto_vacio(body, "Pulsa \"Cambio de bombona\" al poner una nueva.");
        return;
    }

    /* Cifra grande + explicacion, en una fila. */
    lv_obj_t *fila_res = lv_obj_create(body);
    lv_obj_remove_style_all(fila_res);
    lv_obj_set_width(fila_res, lv_pct(100));
    lv_obj_set_height(fila_res, LV_SIZE_CONTENT);
    lv_obj_clear_flag(fila_res, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(fila_res, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(fila_res, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(fila_res, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(fila_res, UI_PAD_16, 0);

    lv_obj_t *num = lv_label_create(fila_res);
    lv_obj_set_style_text_font(num, UI_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(num, s_pasada ? UI_COLOR_YELLOW : UI_COLOR_ORANGE, 0);
    if (s_dias >= 0) lv_label_set_text_fmt(num, "%d", s_dias);
    else             lv_label_set_text(num, "--");

    lv_obj_t *textos = caja_columna(fila_res, false);
    lv_obj_t *l1 = lv_label_create(textos);
    lv_obj_set_style_text_font(l1, UI_FONT_TEXT_SB, 0);
    lv_obj_set_style_text_color(l1, UI_COLOR_TEXT, 0);
    lv_label_set_text_fmt(l1, "%s en uso", s_dias == 1 ? "día" : "días");

    char puesta[24];
    fecha_txt(s_cambios.cambios[s_cambios.n - 1], puesta, sizeof puesta, true);
    lv_obj_t *l2 = lv_label_create(textos);
    lv_obj_set_style_text_font(l2, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(l2, UI_COLOR_TEXT_DIM, 0);
    lv_label_set_text_fmt(l2, "Puesta el %s", puesta);

    /* Media de las anteriores, y el aviso si ya dura mas. */
    if (s_media > 0.0f) {
        lv_obj_t *lm = lv_label_create(body);
        lv_obj_set_style_text_font(lm, UI_FONT_TEXT, 0);
        lv_obj_set_style_text_color(lm, UI_COLOR_TEXT_SOFT, 0);
        lv_label_set_text_fmt(lm, "Media de las anteriores: %.0f días",
                              (double)s_media);
        if (s_pasada) {
            lv_obj_t *la = lv_label_create(body);
            lv_obj_set_style_text_font(la, UI_FONT_TEXT, 0);
            lv_obj_set_style_text_color(la, UI_COLOR_YELLOW, 0);
            lv_label_set_text(la, "Ya dura más que las anteriores: puede estar al caer.");
        }
    } else {
        texto_vacio(body, "Aún no hay media: hacen falta dos cambios.");
    }
}

static void tarjeta_cambios(void)
{
    char titulo[48];
    snprintf(titulo, sizeof titulo, "CAMBIOS DE BOMBONA (%d)", (int)s_cambios.n);
    lv_obj_t *body = tarjeta(titulo, "", UI_COLOR_ORANGE);

    if (s_cambios.n == 0) {
        texto_vacio(body, "Sin cambios apuntados.");
        return;
    }

    for (int i = s_cambios.n - 1; i >= 0; i--) {
        char fecha[24], dur[48];
        fecha_txt(s_cambios.cambios[i], fecha, sizeof fecha, true);
        if (i == 0) {
            snprintf(dur, sizeof dur, "primer cambio");
        } else if (s_cambios.cambios[i] <= s_cambios.cambios[i - 1]) {
            snprintf(dur, sizeof dur, "duración desconocida");
        } else {
            int d = (int)((s_cambios.cambios[i] - s_cambios.cambios[i - 1]) / 86400);
            if (d == 0) snprintf(dur, sizeof dur, "menos de 1 día");
            else        snprintf(dur, sizeof dur, "%d día%s", d, d == 1 ? "" : "s");
        }
        fila(body, fecha, dur);
    }
}

static void tarjeta_compras(void)
{
    char titulo[40];
    snprintf(titulo, sizeof titulo, "COMPRAS (%d)", (int)s_compras.n);
    lv_obj_t *body = tarjeta(titulo, "", UI_COLOR_ORANGE);

    if (s_compras.n == 0) {
        if (!s_compras.sd_ok) {
            texto_vacio(body, "No hay compras guardadas y no se pudo leer la tarjeta.");
        } else {
            texto_vacio(body, "Sin compras apuntadas.");
        }
        return;
    }

    for (int i = 0; i < s_compras.n; i++) {
        const bombona_compra_t *c = &s_compras.v[i];
        char fecha[24], det[64], precio[32];
        fecha_txt(c->epoch, fecha, sizeof fecha, true);
        precio_txt(c->precio, c->moneda, precio, sizeof precio);
        if (precio[0]) {
            snprintf(det, sizeof det, "%u ud%s  -  %s", (unsigned)c->cuantas,
                     c->cuantas == 1 ? "" : "s", precio);
        } else {
            snprintf(det, sizeof det, "%u ud%s", (unsigned)c->cuantas,
                     c->cuantas == 1 ? "" : "s");
        }
        fila(body, fecha, det);
    }
}

/* ── Pintado ─────────────────────────────────────────────────────────────── */

static void hist_pintar(void)
{
    if (!s_content) return;
    lv_obj_clean(s_content);
    tarjeta_resumen();
    tarjeta_cambios();
    tarjeta_compras();
}

/* ── Tarea de lectura (fuera del hilo de LVGL) ───────────────────────────── */

static void hist_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        bombonas_get(&s_cambios);
        s_dias   = bombonas_dias_actual();
        s_media  = bombonas_media_dias();
        s_pasada = bombonas_pasada();
        bombonas_compras_cargar(&s_compras);

        /* Solo se pinta si la pantalla sigue abierta: puede haberse cerrado
         * mientras se leia la tarjeta. */
        if (lvgl_port_lock(1000)) {
            if (s_scr) hist_pintar();
            lvgl_port_unlock();
        }
        ESP_LOGI(TAG, "historico: %u cambios, %d compras",
                 (unsigned)s_cambios.n, s_compras.n);
    }
}

/* ── Abrir / cerrar ──────────────────────────────────────────────────────── */

static void cerrar_cb(lv_event_t *e)
{
    (void)e;
    ui_close_bombona_historial();
}

void ui_close_bombona_historial(void)
{
    if (!s_scr) return;
    lv_obj_t *mio  = s_scr;
    lv_obj_t *prev = s_prev ? s_prev : lv_disp_get_scr_prev(NULL);
    if (prev && lv_scr_act() == mio) lv_scr_load(prev);
    if (lv_scr_act() != mio) {
        lv_obj_del_async(mio);
    } else {
        ESP_LOGW(TAG, "no puedo cerrar el historico de bombonas: sigue activo");
    }
    s_scr = NULL;
    s_content = NULL;
    s_prev = NULL;
}

void ui_show_bombona_historial(ui_state_t *ui)
{
    (void)ui;
    if (s_scr) return;   /* ya abierto: un segundo toque no duplica la pantalla */

    s_prev = lv_scr_act();
    s_scr = lv_obj_create(NULL);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);

    lv_obj_t *titulo = lv_label_create(s_scr);
    lv_label_set_text(titulo, "BOMBONAS");
    lv_obj_set_style_text_font(titulo, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(titulo, UI_COLOR_TEXT, 0);
    lv_obj_align(titulo, LV_ALIGN_TOP_LEFT, 16, 10);

    lv_obj_t *sub = lv_label_create(s_scr);
    lv_label_set_text(sub, "Cambios y compras");
    lv_obj_set_style_text_font(sub, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(sub, UI_COLOR_TEXT_SOFT, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_LEFT, 16, 46);

    lv_obj_t *btn = lv_btn_create(s_scr);
    lv_obj_set_size(btn, 100, 44);
    lv_obj_set_style_bg_color(btn, UI_COLOR_RED_DARK, 0);
    lv_obj_set_style_radius(btn, UI_RADIUS_CTRL, 0);
    lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, -12, 10);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "Cerrar");
    lv_obj_set_style_text_font(lbl, UI_FONT_TEXT, 0);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, cerrar_cb, LV_EVENT_CLICKED, NULL);

    /* Cuerpo: debajo de la cabecera y con margen lateral de pagina. */
    s_content = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_content);
    lv_obj_set_size(s_content, LV_HOR_RES - 24, LV_VER_RES - 96);
    lv_obj_align(s_content, LV_ALIGN_TOP_LEFT, 12, 84);
    lv_obj_set_layout(s_content, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(s_content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(s_content, UI_PAD_4, 0);
    lv_obj_set_style_pad_gap(s_content, UI_GAP_CARD, 0);
    lv_obj_set_scroll_dir(s_content, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_content, LV_SCROLLBAR_MODE_AUTO);

    lv_obj_t *cargando = lv_label_create(s_content);
    lv_label_set_text(cargando, "Cargando historial...");
    lv_obj_set_style_text_font(cargando, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(cargando, UI_COLOR_TEXT_DIM, 0);

    if (!s_task) {
        /* 8 KB, no 4: esta tarea hace DOS cosas con pila propia, leer la NVS y
         * la tarjeta (con buffers de fichero y de NVS) y despues pintar las
         * tarjetas y sus filas de LVGL con el cerrojo tomado. Con 4 KB la placa
         * se reiniciaba al pulsar Historial (panic por desbordamiento de pila,
         * reproducido en el banco el 06-dic-2026). */
        if (xTaskCreate(hist_task, "bombhist", 8192, NULL, 3, &s_task) != pdPASS) {
            ESP_LOGE(TAG, "no puedo crear la tarea del historico");
            s_task = NULL;
        }
    }

    lv_scr_load(s_scr);
    if (s_task) xTaskNotifyGive(s_task);
}
