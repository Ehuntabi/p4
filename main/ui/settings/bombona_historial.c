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
 * MAQUETACION (06-dic-2026, segunda vuelta): con muchos datos una sola lista
 * larga queda fatal. El cuerpo tiene un RESUMEN FIJO arriba (no crece) y
 * debajo DOS TARJETAS EN COLUMNA, cada una con su propia lista desplazable y
 * su contador. El aspecto es el mismo tanto con 0 compras como con 40: el
 * resumen ocupa siempre 104 px y las columnas 384, y lo que cambia es solo el
 * contenido que se desplaza dentro de cada columna.
 *
 * TERCERA VUELTA (06-dic-2026): cada columna es una TABLA con rotulos fijos
 * (FECHA / DURACION / UD / IMPORTE) y las cifras alineadas a la derecha, para
 * que los importes queden en columna. Los precios llevan SIEMPRE dos
 * decimales (19,00 EUR y no 19 EUR) y la barra de scroll se ve cuando la
 * lista es mas larga que su tarjeta.
 *
 * La lectura de la SD/NVS NO se hace en el callback del boton: la hace
 * hist_task(), y el pintado se hace al final con el cerrojo de LVGL. Asi la
 * pantalla se abre al instante y una tarjeta lenta no congela la UI.
 */
#include "ui.h"
#include "ui/widgets/ui_card.h"
#include "ui/widgets/ui_modal.h"
#include "ui/settings/settings_common.h"   /* ui_show_info_dialog */
#include "ui/settings/apunte_form.h"   /* apuntar a mano desde el panel (11-dic) */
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
static lv_obj_t *s_content = NULL;   /* resumen + columnas (sin scroll propio) */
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
    /* SIEMPRE dos decimales (peticion del dueno): antes 25,00 salia "25" y en
     * una columna tabulada los importes no quedaban a la misma altura. */
    if (moneda && moneda[0]) snprintf(out, n, "%s %s", num, moneda);
    else                     snprintf(out, n, "%s", num);
}

/* ── Piezas de la maqueta ────────────────────────────────────────────────── */

static lv_obj_t *caja_columna(lv_obj_t *padre, bool ancho_total)
{
    lv_obj_t *c = lv_obj_create(padre);
    lv_obj_remove_style_all(c);
    lv_obj_set_width(c, ancho_total ? lv_pct(100) : LV_SIZE_CONTENT);
    lv_obj_set_height(c, LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(c, UI_PAD_4, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

static void texto_vacio(lv_obj_t *padre, const char *txt)
{
    lv_obj_t *l = lv_label_create(padre);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT_DIM, 0);
    lv_label_set_text(l, txt);
}

/* Columnas de cada historico: rotulo, ancho relativo y alineacion. Las dos
 * listas comparten la idea (fecha a la izquierda, numeros a la derecha) pero
 * no las mismas columnas: un cambio dura dias y una compra tiene unidades e
 * importe. Cada campo va en SU etiqueta, con ancho fijo y alineado, para que
 * los numeros queden tabulados aunque el texto vecino cambie de largo. */
typedef struct {
    const char *rot;
    lv_coord_t  pct;
    int         alin;   /* LV_TEXT_ALIGN_* */
} col_t;

static const col_t COLS_CAMBIOS[] = {
    { "FECHA",    60, LV_TEXT_ALIGN_LEFT  },
    { "DURACIÓN", 40, LV_TEXT_ALIGN_RIGHT },
};

static const col_t COLS_COMPRAS[] = {
    { "FECHA",   46, LV_TEXT_ALIGN_LEFT  },
    { "UD",      16, LV_TEXT_ALIGN_RIGHT },
    { "IMPORTE", 38, LV_TEXT_ALIGN_RIGHT },
};

/* Fila de la tabla: el contenedor. Los hijos se colocan a lo ancho con un
 * porcentaje del ancho util de la fila, asi las columnas de la cabecera y las
 * de los datos caen exactamente en el mismo sitio. */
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
    /* Mas relleno a la derecha que a la izquierda: ahi va la barra de scroll
     * (8 px + 8 de separacion), que se pinta ENCIMA de la fila. Sin este hueco
     * la barra tapaba el final de "40 días" y de "19,90 EUR" (visto en el
     * banco con 12 cambios y 16 compras). */
    lv_obj_set_style_pad_left(row, UI_PAD_4, 0);
    lv_obj_set_style_pad_right(row, UI_PAD_20, 0);
    return row;
}

/* Cabecera de la tabla (los rotulos): una vez por columna, no se desplaza. */
static void tabla_cabecera(lv_obj_t *card, const col_t *cols, int n)
{
    lv_obj_t *row = fila_tabla(card, 20);
    for (int i = 0; i < n; i++) {
        lv_obj_t *l = lv_label_create(row);
        lv_obj_set_width(l, lv_pct(cols[i].pct));
        lv_obj_set_style_text_font(l, UI_FONT_SMALL, 0);
        lv_obj_set_style_text_color(l, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_align(l, cols[i].alin, 0);
        lv_label_set_text(l, cols[i].rot);
    }
}

/* Borrado de un apunte (10-dic-2026): pulsar la fila y confirmar. Un solo
 * dialogo a la vez; la fecha va en el user_data de la fila y el tipo en una
 * variable de fichero (cambio o compra). */
static lv_obj_t *s_borrar_modal = NULL;
static uint32_t  s_borrar_epoch = 0;
static bool      s_borrar_es_compra = false;
/* El borrado se ejecuta en hist_task, no en el callback de LVGL (auditoria SD
 * del 12-dic-2026, #8): escribir NVS y rehacer el CSV de la SD con el cerrojo
 * del bus tomado congela la pantalla si la tarjeta esta ocupada. */
static bool          s_borrar_pend = false;
static uint32_t      s_borrar_epoch_pend = 0;
static bool          s_borrar_compra_pend = false;
static portMUX_TYPE  s_borrar_mux = portMUX_INITIALIZER_UNLOCKED;
static void hist_pintar(void);
static void hist_recargar(void);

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
            s_borrar_compra_pend = s_borrar_es_compra;
            s_borrar_pend = true;
            lanzar = true;
        }
        taskEXIT_CRITICAL(&s_borrar_mux);
        if (lanzar) xTaskNotifyGive(s_task);   /* el borrado lo hace hist_task */
        /* Si ya hay un borrado en curso se ignora el segundo toque: el modal se
         * cierra y hist_task repintara cuando acabe el primero. */
    }
    if (s_borrar_modal) { lv_obj_del(s_borrar_modal); s_borrar_modal = NULL; }
}

/* El texto del dialogo, con los DATOS del apunte (11-dic-2026, lo pidio el
 * duenno): el modal tapa la fila que se acaba de pulsar, asi que sin esto no se
 * sabe cual se va a borrar. Para un CAMBIO se dice cuanto duro la bombona que
 * cerro (es el dato de esa fila); para una COMPRA, cuantas y por cuanto. */
static void msg_borrar(uint32_t epoch, bool es_compra, char *out, size_t n)
{
    char fecha[24] = "";
    fecha_txt(epoch, fecha, sizeof fecha, true);

    if (es_compra) {
        const bombona_compra_t *c = NULL;
        for (int i = 0; i < s_compras.n; i++) {
            if (s_compras.v[i].epoch == epoch) { c = &s_compras.v[i]; break; }
        }
        char imp[32] = "";
        if (c) precio_txt(c->precio, c->moneda, imp, sizeof imp);
        if (c && imp[0] && strcmp(imp, "--") != 0) {
            snprintf(out, n,
                     "Compra del %s\n%u bombona%s  -  %s\n\n"
                     "Se quita la compra del histórico y de la NVS.\n"
                     "No se puede deshacer.\n\n"
                     "OJO: si está en el CSV de un viaje, SEGUIRÁ contando en Gastos.",
                     fecha, (unsigned)c->cuantas, c->cuantas == 1 ? "" : "s", imp);
        } else if (c) {
            /* Sin precio apuntado: al menos, cuantas eran. */
            snprintf(out, n,
                     "Compra del %s\n%u bombona%s\n\n"
                     "Se quita la compra del histórico y de la NVS.\n"
                     "No se puede deshacer.\n\n"
                     "OJO: si está en el CSV de un viaje, SEGUIRÁ contando en Gastos.",
                     fecha, (unsigned)c->cuantas, c->cuantas == 1 ? "" : "s");
        } else {
            snprintf(out, n,
                     "Compra del %s\n\n"
                     "Se quita la compra del histórico y de la NVS.\n"
                     "No se puede deshacer.\n\n"
                     "OJO: si está en el CSV de un viaje, SEGUIRÁ contando en Gastos.",
                     fecha);
        }
        return;
    }

    /* Cambio: se busca en el anillo para poder decir cuanto duro la anterior. */
    int idx = -1;
    for (int i = 0; i < s_cambios.n; i++) {
        if (s_cambios.cambios[i] == epoch) { idx = i; break; }
    }
    char dur[48] = "Sin duracion apuntada.";
    if (idx == 0) {
        snprintf(dur, sizeof dur, "Es el primer cambio: sin duración.");
    } else if (idx > 0) {
        if (s_cambios.cambios[idx] <= s_cambios.cambios[idx - 1]) {
            snprintf(dur, sizeof dur, "Sin duración apuntada.");
        } else {
            const int d = (int)((s_cambios.cambios[idx] - s_cambios.cambios[idx - 1]) / 86400);
            if (d == 0) snprintf(dur, sizeof dur, "La anterior duró menos de un día.");
            else snprintf(dur, sizeof dur, "La anterior duró %d día%s.", d, d == 1 ? "" : "s");
        }
    }
    snprintf(out, n,
             "Cambio del %s\n%s\n\n"
             "Se quita el cambio y se recalcula la duración.\n"
             "No se puede deshacer.",
             fecha, dur[0] ? dur : "");
}

static char s_msg_borrar[512];

static void fila_click_cb(lv_event_t *e)
{
    if (s_borrar_modal) return;
    const uintptr_t ud = (uintptr_t)lv_event_get_user_data(e);
    s_borrar_epoch     = (uint32_t)(ud >> 1);
    s_borrar_es_compra = (ud & 1u) != 0;
    msg_borrar(s_borrar_epoch, s_borrar_es_compra, s_msg_borrar, sizeof s_msg_borrar);

    ui_modal_cfg_t cfg = UI_MODAL_CFG_INIT;
    cfg.title      = s_borrar_es_compra ? "Borrar compra" : "Borrar cambio";
    cfg.msg        = s_msg_borrar;
    /* Mas alto que el de siempre (280): con los datos del apunte caben las seis
     * lineas sin tener que desplazar el dialogo. */
    cfg.h          = 360;
    cfg.cancel_txt = "Cancelar";
    cfg.ok_txt     = "Borrar";
    cfg.color      = UI_COLOR_RED;
    cfg.on_btn     = borrar_modal_cb;   /* los botones del modal van por aqui */
    s_borrar_modal = ui_modal_open(&cfg);
    if (!s_borrar_modal) s_borrar_epoch = 0;
    else lv_obj_set_user_data(s_borrar_modal, (void *)(uintptr_t)s_borrar_epoch);  /* solo para depurar */
}

/* Fila de datos. val[] tiene un texto por columna; si una viene vacia se
 * deja en blanco. La primera columna (fecha) va suave y el resto destacado. */
static void tabla_dato_borrable(lv_obj_t *padre, const col_t *cols, int n,
                                const char *const *val, uintptr_t ud)
{
    lv_obj_t *row = fila_tabla(padre, 36);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_opa(row, LV_OPA_60, 0);

    for (int i = 0; i < n; i++) {
        lv_obj_t *l = lv_label_create(row);
        lv_obj_set_width(l, lv_pct(cols[i].pct));
        lv_obj_set_style_text_font(l, i == 0 ? UI_FONT_TEXT : UI_FONT_TEXT_SB, 0);
        lv_obj_set_style_text_color(l, i == 0 ? UI_COLOR_TEXT_SOFT : UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_align(l, cols[i].alin, 0);
        lv_label_set_text(l, val[i] ? val[i] : "");
    }

    if (ud) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(row, UI_COLOR_RED_DARK, LV_STATE_PRESSED);
        lv_obj_add_event_cb(row, fila_click_cb, LV_EVENT_CLICKED, (void *)ud);
    }
}

static void tabla_dato(lv_obj_t *padre, const col_t *cols, int n,
                       const char *const *val)
{
    tabla_dato_borrable(padre, cols, n, val, 0);
}

/* Lista desplazable dentro de una tarjeta. */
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
    /* lv_obj_remove_style_all() se lleva TAMBIEN el estilo de la barra: sin
     * ancho ni color, LV_SCROLLBAR_MODE_AUTO la activa pero no se ve, y con
     * muchas filas nadie sabria que la lista sigue hacia abajo. Mismo aspecto
     * que la barra de Ajustes (settings_panel.c). */
    lv_obj_set_style_bg_color(l, UI_COLOR_ORANGE, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(l, LV_OPA_80, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(l, 8, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(l, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_right(l, 8, LV_PART_SCROLLBAR);
    return l;
}

/* ── Resumen fijo (no crece con los datos) ───────────────────────────────── */

static void tarjeta_resumen(void)
{
    lv_obj_t *card = ui_card_create(s_content, UI_COLOR_ORANGE);
    lv_obj_set_height(card, 104);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    if (s_cambios.n == 0) {
        lv_obj_t *col = caja_columna(card, false);
        lv_obj_t *l = lv_label_create(col);
        lv_obj_set_style_text_font(l, UI_FONT_VALUE, 0);
        lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
        lv_label_set_text(l, "Sin cambios todavía");
        texto_vacio(col, "Con \"+ Cambio\" al poner una nueva, o \"+ Compra\" al comprarla.");
        return;
    }

    /* Izquierda: rotulo + cifra grande de dias en uso. */
    lv_obj_t *izq = caja_columna(card, false);
    lv_obj_t *rot = lv_label_create(izq);
    lv_obj_set_style_text_font(rot, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(rot, UI_COLOR_ORANGE, 0);
    lv_label_set_text(rot, "BOMBONA EN CURSO");

    lv_obj_t *fila_num = lv_obj_create(izq);
    lv_obj_remove_style_all(fila_num);
    lv_obj_set_width(fila_num, LV_SIZE_CONTENT);
    lv_obj_set_height(fila_num, LV_SIZE_CONTENT);
    lv_obj_clear_flag(fila_num, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(fila_num, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(fila_num, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(fila_num, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_gap(fila_num, UI_PAD_8, 0);

    lv_obj_t *num = lv_label_create(fila_num);
    lv_obj_set_style_text_font(num, UI_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(num, s_pasada ? UI_COLOR_YELLOW : UI_COLOR_ORANGE, 0);
    if (s_dias >= 0) lv_label_set_text_fmt(num, "%d", s_dias);
    else             lv_label_set_text(num, "--");

    lv_obj_t *uso = lv_label_create(fila_num);
    lv_obj_set_style_text_font(uso, UI_FONT_TEXT_SB, 0);
    lv_obj_set_style_text_color(uso, UI_COLOR_TEXT, 0);
    lv_label_set_text(uso, s_dias == 1 ? "día en uso" : "días en uso");

    /* Derecha: fecha, media y aviso. */
    lv_obj_t *der = caja_columna(card, false);
    lv_obj_set_flex_align(der, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_END);

    char puesta[24];
    fecha_txt(s_cambios.cambios[s_cambios.n - 1], puesta, sizeof puesta, true);
    lv_obj_t *l1 = lv_label_create(der);
    lv_obj_set_style_text_font(l1, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(l1, UI_COLOR_TEXT_SOFT, 0);
    lv_label_set_text_fmt(l1, "Puesta el %s", puesta);

    if (s_media > 0.0f) {
        lv_obj_t *l2 = lv_label_create(der);
        lv_obj_set_style_text_font(l2, UI_FONT_TEXT, 0);
        lv_obj_set_style_text_color(l2, UI_COLOR_TEXT_SOFT, 0);
        lv_label_set_text_fmt(l2, "Media: %.0f días", (double)s_media);
        if (s_pasada) {
            lv_obj_t *l3 = lv_label_create(der);
            lv_obj_set_style_text_font(l3, UI_FONT_SMALL, 0);
            lv_obj_set_style_text_color(l3, UI_COLOR_YELLOW, 0);
            lv_label_set_text(l3, "Puede estar al caer");
        }
    } else {
        lv_obj_t *l2 = lv_label_create(der);
        lv_obj_set_style_text_font(l2, UI_FONT_SMALL, 0);
        lv_obj_set_style_text_color(l2, UI_COLOR_TEXT_DIM, 0);
        lv_label_set_text(l2, "Aún no hay media (hacen falta dos cambios)");
    }
}

/* ── Una columna: tarjeta con cabecera, rotulos y lista desplazable ──────── */

static lv_obj_t *columna(lv_obj_t *padre, const char *titulo,
                         const col_t *cols, int ncols, lv_color_t acento)
{
    lv_obj_t *card = ui_card_create(padre, acento);
    lv_obj_set_width(card, lv_pct(49));
    lv_obj_set_height(card, 384);
    lv_obj_t *hdr = ui_card_set_title(card, "", titulo, acento);

    /* Los rotulos van FUERA de la lista: si se desplazaran con los datos, al
     * bajar dejarian de verse y los numeros quedarian sin referencia. */
    tabla_cabecera(card, cols, ncols);

    /* La lista ocupa lo que queda: alto fijo de la tarjeta menos su relleno,
     * la cabecera, los rotulos y los tres huecos. Asi vale con cualquier
     * titulo y el total sigue sumando 384 px (la maqueta no se mueve). */
    lv_obj_update_layout(card);
    lv_coord_t hh = lv_obj_get_height(hdr);
    if (hh <= 0 || hh > 80) hh = 40;   /* medida creible o la tipica de la cabecera */
    lv_coord_t alto = 384 - (UI_PAD_CARD * 2) - hh - (UI_GAP_CARD * 2) - 20;
    if (alto < 80) alto = 80;
    return lista(card, alto);
}

static void tarjeta_cambios(lv_obj_t *padre)
{
    enum { NC = (int)(sizeof COLS_CAMBIOS / sizeof COLS_CAMBIOS[0]) };
    char titulo[40];
    snprintf(titulo, sizeof titulo, "CAMBIOS (%d)", (int)s_cambios.n);
    lv_obj_t *body = columna(padre, titulo, COLS_CAMBIOS, NC, UI_COLOR_ORANGE);

    if (s_cambios.n == 0) {
        texto_vacio(body, "Sin cambios apuntados.");
        return;
    }
    for (int i = s_cambios.n - 1; i >= 0; i--) {
        char fecha[24], dur[32];
        fecha_txt(s_cambios.cambios[i], fecha, sizeof fecha, true);
        if (i == 0) {
            snprintf(dur, sizeof dur, "primer cambio");
        } else if (s_cambios.cambios[i] <= s_cambios.cambios[i - 1]) {
            snprintf(dur, sizeof dur, "sin dato");
        } else {
            int d = (int)((s_cambios.cambios[i] - s_cambios.cambios[i - 1]) / 86400);
            if (d == 0) snprintf(dur, sizeof dur, "< 1 día");
            else        snprintf(dur, sizeof dur, "%d día%s", d, d == 1 ? "" : "s");
        }
        const char *val[NC] = { fecha, dur };
        tabla_dato_borrable(body, COLS_CAMBIOS, NC, val,
                            ((uintptr_t)s_cambios.cambios[i] << 1) | 0u);
    }
}

static void tarjeta_compras(lv_obj_t *padre)
{
    enum { NC = (int)(sizeof COLS_COMPRAS / sizeof COLS_COMPRAS[0]) };
    char titulo[40];
    snprintf(titulo, sizeof titulo, "COMPRAS (%d)", (int)s_compras.n);
    lv_obj_t *body = columna(padre, titulo, COLS_COMPRAS, NC, UI_COLOR_ORANGE);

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
        char fecha[24], ud[8], imp[32];
        fecha_txt(c->epoch, fecha, sizeof fecha, true);
        snprintf(ud, sizeof ud, "%u", (unsigned)c->cuantas);
        precio_txt(c->precio, c->moneda, imp, sizeof imp);
        if (!imp[0]) snprintf(imp, sizeof imp, "--");   /* sin precio no se inventa un 0 */
        const char *val[NC] = { fecha, ud, imp };
        tabla_dato_borrable(body, COLS_COMPRAS, NC, val,
                            ((uintptr_t)c->epoch << 1) | 1u);
    }
}

/* ── Pintado ─────────────────────────────────────────────────────────────── */

static void hist_pintar(void)
{
    if (!s_content) return;
    lv_obj_clean(s_content);

    tarjeta_resumen();

    lv_obj_t *columnas = lv_obj_create(s_content);
    lv_obj_remove_style_all(columnas);
    lv_obj_set_width(columnas, lv_pct(100));
    lv_obj_set_height(columnas, 384);
    lv_obj_clear_flag(columnas, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_layout(columnas, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(columnas, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(columnas, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_gap(columnas, UI_GAP_CARD, 0);

    tarjeta_cambios(columnas);
    tarjeta_compras(columnas);
}

/* ── Tarea de lectura (fuera del hilo de LVGL) ───────────────────────────── */

static void hist_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        bool pend = false;
        uint32_t ep = 0;
        bool compra = false;
        taskENTER_CRITICAL(&s_borrar_mux);
        if (s_borrar_pend) {
            ep = s_borrar_epoch_pend;
            compra = s_borrar_compra_pend;
            s_borrar_pend = false;
            pend = true;
        }
        taskEXIT_CRITICAL(&s_borrar_mux);
        if (pend) {
            const bool ok = compra ? bombonas_compra_borrar(ep)
                                   : bombonas_cambio_borrar(ep);
            if (!ok && lvgl_port_lock(1000)) {
                if (s_scr) {
                    ui_show_info_dialog(LV_SYMBOL_WARNING "  No se pudo borrar",
                        "La memoria interna no acepto el cambio.\nPrueba otra vez.");
                }
                lvgl_port_unlock();
            }
        }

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

/* ── Apuntar a mano (11-dic-2026) ────────────────────────────────────────── */

/* Recarga la pantalla desde la NVS. La usa el formulario al guardar: la fila
 * nueva sale sin cerrar y abrir el historico. */
static void hist_recargar(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

static void nueva_compra_cb(lv_event_t *e)
{
    (void)e;
    ui_apunte_form_abrir(APUNTE_MANUAL_BOMBONA_COMPRA, hist_recargar);
}

static void nuevo_cambio_cb(lv_event_t *e)
{
    (void)e;
    ui_apunte_form_abrir(APUNTE_MANUAL_BOMBONA_CAMBIO, hist_recargar);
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
    /* El formulario de apuntar y el dialogo de borrar viven sobre esta pantalla:
     * se van con ella (si no, el dialogo se quedaba flotando sobre Live y el
     * "Borrar" borraba un apunte fuera de contexto; arbitraje del 11-dic). */
    ui_apunte_form_cerrar();
    if (s_borrar_modal) { lv_obj_del(s_borrar_modal); s_borrar_modal = NULL; }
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

    /* Dos botones, uno por cada historico de esta pantalla: una COMPRA (gasto)
     * y un CAMBIO (cuando se pone la bombona, que es lo que da la duracion).
     * Son cosas distintas y cada uno escribe en su CSV, asi que van separados
     * y con el nombre de lo que apuntan. */
    lv_obj_t *btn_cambio = lv_btn_create(s_scr);
    lv_obj_set_size(btn_cambio, 130, 44);
    lv_obj_set_style_bg_color(btn_cambio, UI_COLOR_ORANGE, 0);
    lv_obj_set_style_radius(btn_cambio, UI_RADIUS_CTRL, 0);
    lv_obj_align(btn_cambio, LV_ALIGN_TOP_RIGHT, -124, 10);
    lv_obj_t *lbl_cambio = lv_label_create(btn_cambio);
    lv_label_set_text(lbl_cambio, "+ Cambio");
    lv_obj_set_style_text_font(lbl_cambio, UI_FONT_TEXT, 0);
    lv_obj_center(lbl_cambio);
    lv_obj_add_event_cb(btn_cambio, nuevo_cambio_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_compra = lv_btn_create(s_scr);
    lv_obj_set_size(btn_compra, 130, 44);
    lv_obj_set_style_bg_color(btn_compra, UI_COLOR_GREEN, 0);
    lv_obj_set_style_radius(btn_compra, UI_RADIUS_CTRL, 0);
    lv_obj_align(btn_compra, LV_ALIGN_TOP_RIGHT, -266, 10);
    lv_obj_t *lbl_compra = lv_label_create(btn_compra);
    lv_label_set_text(lbl_compra, "+ Compra");
    lv_obj_set_style_text_font(lbl_compra, UI_FONT_TEXT, 0);
    lv_obj_center(lbl_compra);
    lv_obj_add_event_cb(btn_compra, nueva_compra_cb, LV_EVENT_CLICKED, NULL);

    /* Cuerpo fijo: cabecera (84) + resumen (104) + hueco (16) + columnas (384)
     * = 588, con 12 px de margen inferior. No se desplaza entero: cada lista
     * se desplaza dentro de su columna. */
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
