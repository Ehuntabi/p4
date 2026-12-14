/* repostaje_historial.c — pantalla de historico de repostajes.
 *
 * Se abre desde Ajustes -> Autocaravana -> Repostajes con el boton "Historial".
 *
 * DATOS: `repostajes_cargar()` (data/repostajes.c). La fuente es la NVS, que
 * guarda los repostajes en cuanto llegan por el portal; la primera vez se
 * importan los repostajes.csv que ya hubiera en la tarjeta (vehiculo y todos
 * los viajes). Asi la pantalla sigue enseñando el historico aunque la tarjeta
 * falle o se cambie, igual que el de bombonas.
 *
 * MAQUETACION (06-dic-2026): mismo lenguaje que el historico de bombonas, pero
 * con UNA tabla de ancho completo porque hay cinco columnas:
 *
 *   FECHA | KM | PRECIO/L | LITROS | TOTAL
 *
 * Arriba un RESUMEN FIJO de 112 px (no crece con los datos) y debajo la tabla
 * de 376 px con su cabecera fija y la lista desplazable. El aspecto es el mismo
 * con 1 repostaje que con 80: lo unico que cambia es lo que se desplaza dentro
 * de la lista. Los numeros van alineados a la derecha (tabulados) y el importe
 * y los litros SIEMPRE con dos decimales; el precio por litro, con tres, que es
 * como lo enseña la cabina al teclearlo.
 *
 * La lectura de la NVS/SD NO se hace en el callback del boton: la hace
 * hist_task(), y el pintado se hace al final con el cerrojo de LVGL. Asi la
 * pantalla se abre al instante y una tarjeta lenta no congela la UI.
 */
#include "ui.h"
#include "ui/widgets/ui_card.h"
#include "ui/widgets/ui_modal.h"
#include "ui/settings/settings_common.h"   /* ui_show_info_dialog */
#include "ui/settings/apunte_form.h"   /* apuntar a mano desde el panel (11-dic) */
#include "data/repostajes.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <lvgl.h>
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "REPOSTAJE_HIST";

static lv_obj_t *s_scr     = NULL;   /* pantalla propia, NULL = cerrada */
static lv_obj_t *s_prev    = NULL;   /* a donde se vuelve al cerrar */
static lv_obj_t *s_content = NULL;   /* resumen + tabla */
static TaskHandle_t s_task = NULL;

/* Resultado de la ultima lectura. Lo escribe solo hist_task y se pinta con el
 * cerrojo de LVGL tomado, asi que no hace falta nada mas. */
static repostajes_t s_rep;

/* ── Formato ─────────────────────────────────────────────────────────────── */

static void fecha_txt(uint32_t epoch, char *out, size_t n, bool con_hora)
{
    time_t t = (time_t)epoch;
    struct tm tm_l;
    if (!localtime_r(&t, &tm_l)) { snprintf(out, n, "--"); return; }
    strftime(out, n, con_hora ? "%d/%m/%Y %H:%M" : "%d/%m/%Y", &tm_l);
}

/* Numero con coma decimal (como se escribe en castellano). Sin separador de
 * miles: cabe de sobra en su columna y el punto de miles se confunde con el
 * decimal en una tabla de numeros pequenos. */
static void num_txt(double v, int decimales, char *out, size_t n)
{
    char num[24];
    snprintf(num, sizeof num, "%.*f", decimales, v);
    for (char *p = num; *p; p++) if (*p == '.') *p = ',';
    snprintf(out, n, "%s", num);
}

/* Las cinco celdas. Lo que no vino se queda en "--" (no hay dato), que no es
 * lo mismo que un cero. */
static void km_txt(const repostaje_t *r, char *out, size_t n)
{
    if (r->km == 0u) snprintf(out, n, "--");
    else             snprintf(out, n, "%lu", (unsigned long)r->km);
}

static void litros_txt(const repostaje_t *r, char *out, size_t n)
{
    if (r->litros <= 0.0f) { snprintf(out, n, "--"); return; }
    num_txt((double)r->litros, 2, out, n);
}

static void precio_litro_txt(const repostaje_t *r, char *out, size_t n)
{
    if (r->litros <= 0.0f || r->importe <= 0.0f) { snprintf(out, n, "--"); return; }
    char num[24];
    num_txt((double)(r->importe / r->litros), 3, num, sizeof num);
    if (r->moneda[0]) snprintf(out, n, "%s %s/L", num, r->moneda);
    else              snprintf(out, n, "%s/L", num);
}

static void total_txt(const repostaje_t *r, char *out, size_t n)
{
    if (r->importe <= 0.0f) { snprintf(out, n, "--"); return; }
    char num[24];
    num_txt((double)r->importe, 2, num, sizeof num);
    if (r->moneda[0]) snprintf(out, n, "%s %s", num, r->moneda);
    else              snprintf(out, n, "%s", num);
}

/* ── Piezas de la tabla ──────────────────────────────────────────────────── */

typedef struct {
    const char *rot;
    lv_coord_t  pct;
    int         alin;   /* LV_TEXT_ALIGN_* */
} col_t;

static const col_t COLS_REPOSTAJES[] = {
    { "FECHA", 25, LV_TEXT_ALIGN_LEFT  },
    { "KM", 13, LV_TEXT_ALIGN_RIGHT },
    { "PRECIO/L", 22, LV_TEXT_ALIGN_RIGHT },
    { "LITROS", 13, LV_TEXT_ALIGN_RIGHT },
    { "TOTAL", 27, LV_TEXT_ALIGN_RIGHT },
};
#define NCOLS ((int)(sizeof COLS_REPOSTAJES / sizeof COLS_REPOSTAJES[0]))

/* Misma fila que el historico de bombonas (bombona_historial.c): columnas por
 * porcentaje del ancho util, para que cabecera y datos caigan en el mismo
 * sitio, y mas relleno a la derecha porque ahi se pinta la barra de scroll. */
static lv_obj_t *fila_tabla(lv_obj_t *padre, lv_coord_t alto)
{
    lv_obj_t *row = lv_obj_create(padre);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, alto);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(row, UI_PAD_4, 0);
    lv_obj_set_style_pad_right(row, UI_PAD_20, 0);   /* hueco de la barra */
    return row;
}

static void tabla_cabecera(lv_obj_t *card)
{
    lv_obj_t *row = fila_tabla(card, 20);
    for (int i = 0; i < NCOLS; i++) {
        lv_obj_t *l = lv_label_create(row);
        lv_obj_set_width(l, lv_pct(COLS_REPOSTAJES[i].pct));
        lv_obj_set_style_text_font(l, UI_FONT_SMALL, 0);
        lv_obj_set_style_text_color(l, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_align(l, COLS_REPOSTAJES[i].alin, 0);
        lv_label_set_text(l, COLS_REPOSTAJES[i].rot);
    }
}

/* Callbacks de borrado (10-dic-2026): ver repostajes_borrar(). Un solo dialogo
 * a la vez; la fecha viaja en el user_data de la fila. */
static lv_obj_t *s_borrar_modal = NULL;
static uint32_t  s_borrar_epoch = 0;
/* El borrado se hace en hist_task, fuera del callback de LVGL (#8 de la
 * auditoria SD del 12-dic-2026): NVS + reescritura del CSV en la SD pueden
 * esperar al cerrojo del bus y congelar la pantalla. */
static bool          s_borrar_pend = false;
static uint32_t      s_borrar_epoch_pend = 0;
static portMUX_TYPE  s_borrar_mux = portMUX_INITIALIZER_UNLOCKED;
static void hist_pintar(void);

static void borrar_modal_cb(lv_event_t *e)
{
    const bool confirma = (lv_event_get_user_data(e) != NULL);
    if (confirma) {
        if (!s_task) {
            if (s_borrar_modal) { lv_obj_del(s_borrar_modal); s_borrar_modal = NULL; }
            ui_show_info_dialog(LV_SYMBOL_WARNING "  No se pudo borrar",
                "La tarea del historico no esta viva.\nPrueba a cerrar y abrir.");
            return;
        }
        bool lanzar = false;
        taskENTER_CRITICAL(&s_borrar_mux);
        if (!s_borrar_pend) {
            s_borrar_epoch_pend = s_borrar_epoch;
            s_borrar_pend = true;
            lanzar = true;
        }
        taskEXIT_CRITICAL(&s_borrar_mux);
        if (lanzar) xTaskNotifyGive(s_task);
    }
    if (s_borrar_modal) { lv_obj_del(s_borrar_modal); s_borrar_modal = NULL; }
}

/* El texto del dialogo, con los DATOS del apunte (11-dic-2026, lo pidio el
 * duenno): el modal tapa la fila que se acaba de pulsar, asi que sin esto no se
 * sabe cual se va a borrar. Se compone con lo que trae la fila, saltando lo que
 * no hay ("--" no se enseña). */
static void msg_borrar(uint32_t epoch, char *out, size_t n)
{
    const repostaje_t *r = NULL;
    for (int i = 0; i < s_rep.n; i++) {
        if (s_rep.v[i].epoch == epoch) { r = &s_rep.v[i]; break; }
    }

    char fecha[24] = "";
    fecha_txt(epoch, fecha, sizeof fecha, true);
    int p = snprintf(out, n, "%s del %s\n", r ? "Repostaje" : "Apunte", fecha);

    /* Segunda linea: los tres numeros que tenga, separados por " - ". */
    char linea[120] = "";
    if (r) {
        char total[32], litros[24], km[24];
        total_txt(r, total, sizeof total);
        litros_txt(r, litros, sizeof litros);
        km_txt(r, km, sizeof km);
        const char *partes[3] = { total, litros, km };
        const char *sufijos[3] = { "", " L", " km" };
        for (int i = 0; i < 3; i++) {
            if (!partes[i][0] || strcmp(partes[i], "--") == 0) continue;
            size_t k = strlen(linea);
            snprintf(linea + k, sizeof linea - k, "%s%s%s", k ? "  -  " : "",
                     partes[i], sufijos[i]);
        }
    }
    if (p > 0 && p < (int)n) {
        p += snprintf(out + p, n - (size_t)p, "%s\n", linea[0] ? linea : "(sin datos)");
    }
    if (p < 0 || p >= (int)n) return;
    snprintf(out + p, n - (size_t)p,
             "\nSe quita del histórico y de la NVS.\nNo se puede deshacer.\n\n"
             "OJO: si el apunte está guardado en el CSV de un viaje, SEGUIRÁ "
             "contando en Gastos (de ahí no se borra).");
}

static char s_msg_borrar[512];

static void fila_click_cb(lv_event_t *e)
{
    if (s_borrar_modal) return;              /* ya hay uno abierto */
    s_borrar_epoch = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    msg_borrar(s_borrar_epoch, s_msg_borrar, sizeof s_msg_borrar);

    ui_modal_cfg_t cfg = UI_MODAL_CFG_INIT;
    cfg.title      = "Borrar repostaje";
    cfg.msg        = s_msg_borrar;
    /* Mas alto que el de siempre (280): con los datos del apunte son seis
     * lineas y asi se leen sin desplazar nada. */
    cfg.h          = 360;
    cfg.cancel_txt = "Cancelar";
    cfg.ok_txt     = "Borrar";
    cfg.color      = UI_COLOR_RED;
    /* OJO: los botones del modal llaman a cfg.on_btn, NO a un evento de la raiz
     * (el CLICKED de un hijo no sube al padre en LVGL). Sin esta linea el
     * dialogo sale pero "Borrar" no hace nada (fallo del 10-dic). */
    cfg.on_btn     = borrar_modal_cb;
    s_borrar_modal = ui_modal_open(&cfg);
    if (!s_borrar_modal) s_borrar_epoch = 0;
}

static void tabla_dato_epoch(lv_obj_t *padre, const char *const *val, uint32_t epoch)
{
    const lv_coord_t alto = 36;
    lv_obj_t *row = fila_tabla(padre, alto);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_opa(row, LV_OPA_60, 0);

    for (int i = 0; i < NCOLS; i++) {
        lv_obj_t *l = lv_label_create(row);
        lv_obj_set_width(l, lv_pct(COLS_REPOSTAJES[i].pct));
        lv_obj_set_style_text_font(l, i == 0 ? UI_FONT_TEXT : UI_FONT_TEXT_SB, 0);
        lv_obj_set_style_text_color(l, i == 0 ? UI_COLOR_TEXT_SOFT : UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_align(l, COLS_REPOSTAJES[i].alin, 0);
        lv_label_set_text(l, val[i] ? val[i] : "");
    }

    /* Toda la fila es un boton: pulsa y pregunta si se borra. */
    if (epoch) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(row, UI_COLOR_RED_DARK, LV_STATE_PRESSED);
        lv_obj_add_event_cb(row, fila_click_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)epoch);
    }
}

static void tabla_dato(lv_obj_t *padre, const char *const *val)
{
    tabla_dato_epoch(padre, val, 0);
}

static lv_obj_t *lista(lv_obj_t *card, lv_coord_t alto)
{
    lv_obj_t *l = lv_obj_create(card);
    lv_obj_remove_style_all(l);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_height(l, alto);
    lv_obj_set_layout(l, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(l, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(l, 0, 0);
    lv_obj_set_scroll_dir(l, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(l, LV_SCROLLBAR_MODE_AUTO);
    /* lv_obj_remove_style_all() se lleva tambien el estilo de la barra: sin
     * ancho ni color no se ve aunque LV_SCROLLBAR_MODE_AUTO la active. */
    lv_obj_set_style_bg_color(l, UI_COLOR_GREEN, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(l, LV_OPA_80, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(l, 8, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(l, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_right(l, 8, LV_PART_SCROLLBAR);
    return l;
}

static void texto_vacio(lv_obj_t *padre, const char *txt)
{
    lv_obj_t *l = lv_label_create(padre);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT_DIM, 0);
    lv_label_set_text(l, txt);
}

/* ── Resumen fijo (no crece con los datos) ───────────────────────────────── */

static void tarjeta_resumen(void)
{
    lv_obj_t *card = ui_card_create(s_content, UI_COLOR_GREEN);
    lv_obj_set_height(card, 112);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    if (s_rep.n == 0) {
        lv_obj_t *col = lv_obj_create(card);
        lv_obj_remove_style_all(col);
        lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_layout(col, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_gap(col, UI_PAD_4, 0);
        lv_obj_clear_flag(col, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *l = lv_label_create(col);
        lv_obj_set_style_text_font(l, UI_FONT_VALUE, 0);
        lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
        lv_label_set_text(l, "Sin repostajes todavía");
        texto_vacio(col, "Se apuntan desde el cuaderno de la cabina o con \"+ Repostaje\".");
        return;
    }

    /* Totales y fechas: se calculan aqui, de la lista ya cargada. */
    double imp = 0.0, lit = 0.0;
    uint32_t km_min = 0xFFFFFFFFu, km_max = 0u;
    const char *moneda = "EUR";
    for (int i = 0; i < s_rep.n; i++) {
        const repostaje_t *r = &s_rep.v[i];
        imp += (double)r->importe;
        lit += (double)r->litros;
        if (r->km > 0u) {
            if (r->km < km_min) km_min = r->km;
            if (r->km > km_max) km_max = r->km;
        }
        if (r->moneda[0] && r->importe > 0.0f) moneda = r->moneda;
    }

    /* Izquierda: rotulo + cifra grande de repostajes. */
    lv_obj_t *izq = lv_obj_create(card);
    lv_obj_remove_style_all(izq);
    lv_obj_set_size(izq, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(izq, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(izq, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(izq, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_gap(izq, UI_PAD_4, 0);

    lv_obj_t *rot = lv_label_create(izq);
    lv_obj_set_style_text_font(rot, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(rot, UI_COLOR_GREEN, 0);
    lv_label_set_text(rot, "REPOSTAJES");

    /* La cifra va sola: el rotulo de arriba ya dice de que cuenta es, y el
     * "repostajes" detras del numero sobraba (visto por el dueno en el banco). */
    lv_obj_t *num = lv_label_create(izq);
    lv_obj_set_style_text_font(num, UI_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(num, UI_COLOR_GREEN, 0);
    lv_label_set_text_fmt(num, "%d", s_rep.n);

    /* Derecha: gasto, litros y media; y el recorrido (o la ultima fecha). */
    lv_obj_t *der = lv_obj_create(card);
    lv_obj_remove_style_all(der);
    lv_obj_set_size(der, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(der, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(der, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(der, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_gap(der, 0, 0);
    lv_obj_set_flex_align(der, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_END);

    if (imp > 0.0) {
        char g[48];
        char num_g[24];
        num_txt(imp, 2, num_g, sizeof num_g);
        snprintf(g, sizeof g, "Gastado: %s %s", num_g, moneda);
        lv_obj_t *l1 = lv_label_create(der);
        lv_obj_set_style_text_font(l1, UI_FONT_VALUE_SB, 0);
        lv_obj_set_style_text_color(l1, UI_COLOR_TEXT, 0);
        lv_label_set_text(l1, g);
    }

    if (lit > 0.0) {
        char l[72];
        char num_l[24], num_p[24];
        num_txt(lit, 2, num_l, sizeof num_l);
        num_txt(imp / lit, 3, num_p, sizeof num_p);
        snprintf(l, sizeof l, "%s L   -   %s %s/L", num_l, num_p, moneda);
        lv_obj_t *l2 = lv_label_create(der);
        lv_obj_set_style_text_font(l2, UI_FONT_TEXT, 0);
        lv_obj_set_style_text_color(l2, UI_COLOR_TEXT_SOFT, 0);
        lv_label_set_text(l2, l);
    }

    char pie[48];
    if (km_min != 0xFFFFFFFFu && km_max > km_min) {
        snprintf(pie, sizeof pie, "Recorrido: %lu km",
                 (unsigned long)(km_max - km_min));
    } else {
        char fecha[24];
        fecha_txt(s_rep.v[0].epoch, fecha, sizeof fecha, false);
        snprintf(pie, sizeof pie, "Último: %s", fecha);
    }
    lv_obj_t *l3 = lv_label_create(der);
    lv_obj_set_style_text_font(l3, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l3, UI_COLOR_TEXT_SOFT, 0);
    lv_label_set_text(l3, pie);
}

/* ── La tabla completa ───────────────────────────────────────────────────── */

static void tarjeta_tabla(void)
{
    char titulo[40];
    snprintf(titulo, sizeof titulo, "REPOSTAJES (%d)", s_rep.n);
    lv_obj_t *card = ui_card_create(s_content, UI_COLOR_GREEN);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, 376);
    lv_obj_t *hdr = ui_card_set_title(card, "", titulo, UI_COLOR_GREEN);

    tabla_cabecera(card);

    /* La lista ocupa lo que queda: alto fijo de la tarjeta menos su relleno,
     * la cabecera, los rotulos y los tres huecos. */
    lv_obj_update_layout(card);
    lv_coord_t hh = lv_obj_get_height(hdr);
    if (hh <= 0 || hh > 80) hh = 40;
    lv_coord_t alto = 376 - (UI_PAD_CARD * 2) - hh - (UI_GAP_CARD * 2) - 20;
    if (alto < 80) alto = 80;
    lv_obj_t *body = lista(card, alto);

    if (s_rep.n == 0) {
        if (!s_rep.sd_ok) {
            texto_vacio(body, "No hay repostajes guardados y no se pudo leer la tarjeta.");
        } else {
            texto_vacio(body, "Sin repostajes apuntados.");
        }
        return;
    }

    for (int i = 0; i < s_rep.n; i++) {
        const repostaje_t *r = &s_rep.v[i];
        char fecha[24], km[24], precio[32], litros[24], total[32];
        fecha_txt(r->epoch, fecha, sizeof fecha, true);
        km_txt(r, km, sizeof km);
        precio_litro_txt(r, precio, sizeof precio);
        litros_txt(r, litros, sizeof litros);
        total_txt(r, total, sizeof total);
        const char *val[NCOLS] = { fecha, km, precio, litros, total };
        tabla_dato_epoch(body, val, r->epoch);
    }
}

/* ── Pintado ─────────────────────────────────────────────────────────────── */

static void hist_pintar(void)
{
    if (!s_content) return;
    lv_obj_clean(s_content);
    tarjeta_resumen();
    tarjeta_tabla();
}

/* ── Tarea de lectura (fuera del hilo de LVGL) ───────────────────────────── */

static void hist_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        bool pend = false;
        uint32_t ep = 0;
        taskENTER_CRITICAL(&s_borrar_mux);
        if (s_borrar_pend) {
            ep = s_borrar_epoch_pend;
            s_borrar_pend = false;
            pend = true;
        }
        taskEXIT_CRITICAL(&s_borrar_mux);
        if (pend) {
            const bool ok = repostajes_borrar(ep);
            if (!ok && lvgl_port_lock(1000)) {
                if (s_scr) {
                    ui_show_info_dialog(LV_SYMBOL_WARNING "  No se pudo borrar",
                        "La memoria interna no acepto el cambio.\nPrueba otra vez.");
                }
                lvgl_port_unlock();
            }
        }

        repostajes_cargar(&s_rep);

        /* Solo se pinta si la pantalla sigue abierta: puede haberse cerrado
         * mientras se leia la tarjeta. */
        if (lvgl_port_lock(1000)) {
            if (s_scr) hist_pintar();
            lvgl_port_unlock();
        }
        ESP_LOGI(TAG, "historico: %d repostajes", s_rep.n);
    }
}

/* ── Apuntar a mano (11-dic-2026) ────────────────────────────────────────── */

/* Pide a la tarea del historico que vuelva a leer la NVS y repinte. Se usa al
 * volver del formulario con el apunte ya guardado: la fila nueva aparece sin
 * cerrar y abrir la pantalla. */
static void hist_recargar(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

static void nuevo_cb(lv_event_t *e)
{
    (void)e;
    /* El formulario es modal y escribe en la SD en su propia tarea: aqui solo
     * se abre. Al guardar, avisa a hist_recargar(). */
    ui_apunte_form_abrir(APUNTE_MANUAL_REPOSTAJE, hist_recargar);
}

/* ── Abrir / cerrar ──────────────────────────────────────────────────────── */

static void cerrar_cb(lv_event_t *e)
{
    (void)e;
    ui_close_repostaje_historial();
}

void ui_close_repostaje_historial(void)
{
    if (!s_scr) return;
    /* El formulario de apuntar y el dialogo de borrar viven sobre esta pantalla:
     * se van con ella (si no, el dialogo se quedaba flotando sobre Live; ver el
     * arbitraje del 11-dic-2026). Si estaba guardando, la tarea termina igual. */
    ui_apunte_form_cerrar();
    if (s_borrar_modal) { lv_obj_del(s_borrar_modal); s_borrar_modal = NULL; }
    s_borrar_epoch = 0;
    lv_obj_t *mio  = s_scr;
    lv_obj_t *prev = s_prev ? s_prev : lv_disp_get_scr_prev(NULL);
    if (prev && lv_scr_act() == mio) lv_scr_load(prev);
    if (lv_scr_act() != mio) {
        lv_obj_del_async(mio);
    } else {
        ESP_LOGW(TAG, "no puedo cerrar el historico de repostajes: sigue activo");
    }
    s_scr = NULL;
    s_content = NULL;
    s_prev = NULL;
}

void ui_show_repostaje_historial(ui_state_t *ui)
{
    (void)ui;
    if (s_scr) return;   /* ya abierto: un segundo toque no duplica la pantalla */

    s_prev = lv_scr_act();
    s_scr = lv_obj_create(NULL);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);

    lv_obj_t *titulo = lv_label_create(s_scr);
    lv_label_set_text(titulo, "REPOSTAJES");
    lv_obj_set_style_text_font(titulo, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(titulo, UI_COLOR_TEXT, 0);
    lv_obj_align(titulo, LV_ALIGN_TOP_LEFT, 16, 10);

    lv_obj_t *sub = lv_label_create(s_scr);
    lv_label_set_text(sub, "Historial de repostajes");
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

    /* "Anadir": apuntar un repostaje que se olvido (o que no se pudo apuntar
     * porque el portal no estaba a mano). Va aqui, en el historico, porque es
     * donde se nota que falta uno. */
    lv_obj_t *btn_nuevo = lv_btn_create(s_scr);
    lv_obj_set_size(btn_nuevo, 140, 44);
    lv_obj_set_style_bg_color(btn_nuevo, UI_COLOR_GREEN, 0);
    lv_obj_set_style_radius(btn_nuevo, UI_RADIUS_CTRL, 0);
    lv_obj_align(btn_nuevo, LV_ALIGN_TOP_RIGHT, -124, 10);
    lv_obj_t *lbl_nuevo = lv_label_create(btn_nuevo);
    lv_label_set_text(lbl_nuevo, "+ Repostaje");
    lv_obj_set_style_text_font(lbl_nuevo, UI_FONT_TEXT, 0);
    lv_obj_center(lbl_nuevo);
    lv_obj_add_event_cb(btn_nuevo, nuevo_cb, LV_EVENT_CLICKED, NULL);

    /* Cuerpo fijo: cabecera (84) + resumen (112) + hueco (16) + tabla (376)
     * = 588, con 12 px de margen inferior. */
    s_content = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_content);
    lv_obj_set_size(s_content, LV_HOR_RES - 24, LV_VER_RES - 96);
    lv_obj_align(s_content, LV_ALIGN_TOP_LEFT, 12, 84);
    lv_obj_set_layout(s_content, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(s_content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(s_content, UI_GAP_CARD, 0);
    lv_obj_clear_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *cargando = lv_label_create(s_content);
    lv_label_set_text(cargando, "Cargando historial...");
    lv_obj_set_style_text_font(cargando, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(cargando, UI_COLOR_TEXT_DIM, 0);

    if (!s_task) {
        /* 8 KB: esta tarea lee la NVS y, la primera vez, los CSV de la tarjeta
         * (buffers de fichero y de linea) y despues pinta las filas de LVGL.
         * Con 4 KB la de bombonas se reiniciaba al abrir; aqui se nace con el
         * mismo margen. */
        if (xTaskCreate(hist_task, "rephist", 8192, NULL, 3, &s_task) != pdPASS) {
            ESP_LOGE(TAG, "no puedo crear la tarea del historico de repostajes");
            s_task = NULL;
        }
    }

    lv_scr_load(s_scr);
    if (s_task) xTaskNotifyGive(s_task);
}
