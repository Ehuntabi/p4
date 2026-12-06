/* bombona_historial.c — pantalla de historico de bombonas.
 *
 * Se abre desde Ajustes -> Autocaravana -> Bombonas con el boton "Historial".
 * Enseña DOS historicos, que son cosas distintas y por eso van separados:
 *
 *   - CAMBIOS: cuando se puso cada bombona y cuanto duro la anterior. Sale de
 *     la NVS (data/bombonas.c), o sea que se ve aunque la tarjeta falle.
 *   - COMPRAS: cuando se compro cada bombona, cuantas y por cuanto. Desde el
 *     06-dic-2026 sale de la NVS (cada compra se apunta alli al recibir el
 *     apunte); la primera vez se importan los bombonas.csv que ya hubiera en
 *     la SD. Asi el historico no depende de la tarjeta.
 *
 * La lectura de la SD NO se hace en el callback del boton: la hace
 * hist_task(), y el pintado se hace al final con el cerrojo de LVGL. Asi la
 * pantalla se abre al instante y una tarjeta lenta no congela la UI.
 */
#include "ui.h"
#include "ui/widgets/ui_card.h"
#include "fonts/fonts_es.h"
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

static lv_obj_t *s_scr      = NULL;   /* pantalla propia, NULL = cerrada */
static lv_obj_t *s_prev     = NULL;   /* a donde se vuelve al cerrar */
static lv_obj_t *s_list     = NULL;   /* contenedor desplazable */
static lv_obj_t *s_resumen  = NULL;   /* linea de estado de la bombona en curso */
static TaskHandle_t s_task  = NULL;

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
 * precio no venia en el CSV se deja vacio: mejor no enseñar un 0 que parece
 * gratis. */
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

/* ── Pintado ─────────────────────────────────────────────────────────────── */

static lv_obj_t *fila(const char *izq, const char *der)
{
    lv_obj_t *row = lv_obj_create(s_list);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, 32);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(row, 4, 0);

    lv_obj_t *l = lv_label_create(row);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20_es, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_label_set_text(l, izq);

    lv_obj_t *r = lv_label_create(row);
    lv_obj_set_style_text_font(r, &lv_font_montserrat_20_es, 0);
    lv_obj_set_style_text_color(r, UI_COLOR_TEXT_SOFT, 0);
    lv_label_set_text(r, der);
    return row;
}

static void separador(void)
{
    lv_obj_t *sp = lv_obj_create(s_list);
    lv_obj_remove_style_all(sp);
    lv_obj_set_width(sp, lv_pct(100));
    lv_obj_set_height(sp, 12);
    lv_obj_clear_flag(sp, LV_OBJ_FLAG_SCROLLABLE);
}

static void seccion(const char *txt)
{
    separador();
    lv_obj_t *l = lv_label_create(s_list);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20_es, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_ORANGE, 0);
    lv_label_set_text(l, txt);
}

static void hist_pintar(void)
{
    if (!s_list || !s_resumen) return;
    lv_obj_clean(s_list);

    /* ── Resumen: la bombona en curso ───────────────────────────────────── */
    char res[256];
    if (s_cambios.n == 0) {
        snprintf(res, sizeof res, "Todavia no hay ningun cambio apuntado.");
        lv_obj_set_style_text_color(s_resumen, UI_COLOR_TEXT_DIM, 0);
    } else {
        char puesta[24];
        fecha_txt(s_cambios.cambios[s_cambios.n - 1], puesta, sizeof puesta, true);
        int k = snprintf(res, sizeof res, "Puesta el %s", puesta);
        if (s_dias >= 0) {
            k += snprintf(res + k, sizeof res - (size_t)k,
                          "  -  lleva %d dia%s", s_dias, s_dias == 1 ? "" : "s");
        }
        if (s_media > 0.0f) {
            snprintf(res + k, sizeof res - (size_t)k,
                     "\nDuran %.0f dias de media", (double)s_media);
        }
        lv_obj_set_style_text_color(s_resumen,
            s_pasada ? UI_COLOR_YELLOW : UI_COLOR_TEXT_SOFT, 0);
    }
    lv_label_set_text(s_resumen, res);

    /* ── Cambios de bombona (del mas nuevo al mas viejo) ────────────────── */
    seccion("CAMBIOS DE BOMBONA");
    if (s_cambios.n == 0) {
        fila("Sin cambios apuntados", "pulsa \"Cambio de bombona\"");
    } else {
        for (int i = s_cambios.n - 1; i >= 0; i--) {
            char fecha[24], dur[48];
            fecha_txt(s_cambios.cambios[i], fecha, sizeof fecha, true);
            if (i == 0) {
                snprintf(dur, sizeof dur, "primer cambio");
            } else if (s_cambios.cambios[i] <= s_cambios.cambios[i - 1]) {
                snprintf(dur, sizeof dur, "duracion desconocida");
            } else {
                int d = (int)((s_cambios.cambios[i] - s_cambios.cambios[i - 1]) / 86400);
                if (d == 0) snprintf(dur, sizeof dur, "duro menos de 1 dia");
                else        snprintf(dur, sizeof dur, "duro %d dia%s", d, d == 1 ? "" : "s");
            }
            fila(fecha, dur);
        }
    }

    /* ── Compras (de la mas nueva a la mas vieja; ya vienen de la NVS) ───── */
    seccion("COMPRAS");
    if (s_compras.n == 0) {
        if (!s_compras.sd_ok) {
            fila("No hay compras guardadas", "no se pudo leer la tarjeta");
        } else {
            fila("No hay compras apuntadas", "se apuntan en el cuaderno");
        }
    } else {
        for (int i = 0; i < s_compras.n; i++) {
            const bombona_compra_t *c = &s_compras.v[i];
            char fecha[24], det[64], precio[32];
            fecha_txt(c->epoch, fecha, sizeof fecha, true);
            precio_txt(c->precio, c->moneda, precio, sizeof precio);
            if (precio[0]) {
                snprintf(det, sizeof det, "%u bombona%s - %s", (unsigned)c->cuantas,
                         c->cuantas == 1 ? "" : "s", precio);
            } else {
                snprintf(det, sizeof det, "%u bombona%s", (unsigned)c->cuantas,
                         c->cuantas == 1 ? "" : "s");
            }
            fila(fecha, det);
        }
    }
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
        ESP_LOGI(TAG, "historico: %u cambios, %d compras (de %d)",
                 (unsigned)s_cambios.n, s_compras.n, s_compras.total);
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
    s_list = NULL;
    s_resumen = NULL;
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
    lv_label_set_text(titulo, "HISTORIAL DE BOMBONAS");
    lv_obj_set_style_text_font(titulo, &lv_font_montserrat_20_es, 0);
    lv_obj_set_style_text_color(titulo, UI_COLOR_TEXT, 0);
    lv_obj_align(titulo, LV_ALIGN_TOP_LEFT, 16, 14);

    lv_obj_t *btn = lv_btn_create(s_scr);
    lv_obj_set_size(btn, 100, 44);
    lv_obj_set_style_bg_color(btn, UI_COLOR_RED_DARK, 0);
    lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, -10, 8);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "Cerrar");
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, cerrar_cb, LV_EVENT_CLICKED, NULL);

    s_resumen = lv_label_create(s_scr);
    lv_obj_set_style_text_font(s_resumen, &lv_font_montserrat_20_es, 0);
    lv_obj_set_style_text_color(s_resumen, UI_COLOR_TEXT_SOFT, 0);
    lv_obj_set_width(s_resumen, LV_HOR_RES - 32);
    lv_obj_set_height(s_resumen, 52);
    lv_label_set_long_mode(s_resumen, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_resumen, "Cargando historial...");
    lv_obj_align(s_resumen, LV_ALIGN_TOP_LEFT, 16, 56);

    /* Lista desplazable. El alto deja libres la cabecera y la linea de resumen. */
    s_list = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, LV_HOR_RES - 24, LV_VER_RES - 132);
    lv_obj_align(s_list, LV_ALIGN_TOP_LEFT, 12, 116);
    lv_obj_set_layout(s_list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(s_list, 4, 0);
    lv_obj_set_style_pad_row(s_list, 4, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);

    if (!s_task) {
        /* 8 KB, no 4: esta tarea hace DOS cosas con pila propia, leer la NVS y
         * la tarjeta (con buffers de fichero y de NVS) y despues pintar decenas
         * de filas de LVGL con el cerrojo tomado. Con 4 KB la placa se reiniciaba
         * al pulsar Historial (pantallazo azul = panic por desbordamiento de
         * pila). Los otros cargadores de historicos usan 5120; este ademas
         * pinta, asi que va con margen. */
        if (xTaskCreate(hist_task, "bombhist", 8192, NULL, 3, &s_task) != pdPASS) {
            ESP_LOGE(TAG, "no puedo crear la tarea del historico");
            s_task = NULL;
        }
    }

    lv_scr_load(s_scr);
    if (s_task) xTaskNotifyGive(s_task);
}
