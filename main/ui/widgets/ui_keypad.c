/* ui_keypad.c — el teclado numerico de los dialogos modales.
 * Ver ui_keypad.h: por que no se usa el lv_keyboard global. */

#include "ui_keypad.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"

static const char *TAG = "UI_KEYPAD";

/* Todo el estado del teclado abierto. Uno solo a la vez: abrir otro cierra el
 * anterior (nadie apila teclados). */
static struct {
    lv_obj_t *raiz;     /* overlay a pantalla completa */
    lv_obj_t *display;  /* lo que se esta tecleando */
    char      texto[16];
    size_t    max_len;
    bool      fresco;   /* true = la proxima tecla SUSTITUYE el texto inicial */
    ui_keypad_modo_t modo;
    void    (*on_ok)(const char *texto);
} s_kb;

/* Fecha y hora son SOLO digitos: si el texto de partida trae barras o dos
 * puntos (p.ej. lo que enseña la etiqueta), se empieza vacio en vez de dejar un
 * "1/12/202" que luego no parsea. */
static bool teclas_validas(ui_keypad_modo_t modo, const char *t)
{
    if (modo == UI_KEYPAD_TEXTO) return true;
    for (const char *p = t; *p; p++) {
        if (*p < '0' || *p > '9') return false;
    }
    return true;
}

/* Lo que enseña el display: tal cual en TEXTO, y con las barras en fecha/hora
 * (DD/MM/AAAA se lee de un vistazo; "04122026" no). */
static void pintar_display(void)
{
    if (!s_kb.display) return;

    if (s_kb.modo == UI_KEYPAD_FECHA) {
        char out[16];
        const char *t = s_kb.texto;
        const size_t n = strlen(t);
        size_t k = 0;
        for (size_t i = 0; i < n && k + 1 < sizeof out; i++) {
            if (i == 2 || i == 4) out[k++] = '/';
            out[k++] = t[i];
        }
        out[k] = 0;
        lv_label_set_text(s_kb.display, k ? out : "--/--/----");
    } else if (s_kb.modo == UI_KEYPAD_HORA) {
        char out[16];
        const char *t = s_kb.texto;
        const size_t n = strlen(t);
        size_t k = 0;
        for (size_t i = 0; i < n && k + 1 < sizeof out; i++) {
            if (i == 2) out[k++] = ':';
            out[k++] = t[i];
        }
        out[k] = 0;
        lv_label_set_text(s_kb.display, k ? out : "--:--");
    } else {
        /* Vacio = "--", que es lo que significa en toda la UI ("no hay dato"):
         * un "0" ahi haria creer que el campo vale cero. */
        lv_label_set_text(s_kb.display, s_kb.texto[0] ? s_kb.texto : "--");
    }
}

static void meter_char(char c)
{
    /* La PRIMERA tecla sustituye lo que venia puesto (la fecha entera, la hora,
     * el "1" de cuantas, un importe ya escrito). Sin esto, el teclado abria con
     * 8 digitos de fecha y no dejaba teclear nada hasta pulsar "C", y en
     * cuantas teclear "2" daba 12 (arbitraje del 11-dic-2026). */
    if (s_kb.fresco) {
        s_kb.texto[0] = 0;
        s_kb.fresco = false;
    }
    const size_t n = strlen(s_kb.texto);
    if (n >= s_kb.max_len) return;              /* ya esta lleno */
    s_kb.texto[n] = c;
    s_kb.texto[n + 1] = 0;
    pintar_display();
}

static void borrar_uno(void)
{
    const size_t n = strlen(s_kb.texto);
    if (n == 0) return;
    s_kb.texto[n - 1] = 0;
    pintar_display();
}

static void tecla_cb(lv_event_t *e)
{
    const char *c = (const char *)lv_event_get_user_data(e);
    if (!c) return;

    if (strcmp(c, "C") == 0) {                  /* borrar todo */
        s_kb.texto[0] = 0;
        s_kb.fresco = false;
        pintar_display();
    } else if (strcmp(c, "<") == 0) {           /* borrar el ultimo */
        s_kb.fresco = false;
        borrar_uno();
    } else {
        /* Una sola coma: "104,1" vale, "1,1,1" no. */
        if (c[0] == ',') {
            if (s_kb.modo != UI_KEYPAD_TEXTO) return;
            if (strchr(s_kb.texto, ',') != NULL) return;
            if (s_kb.texto[0] == 0) {           /* ",5" -> "0,5" */
                meter_char('0');
            }
        }
        meter_char(c[0]);
    }
}

static void cerrar_cb(lv_event_t *e)
{
    (void)e;
    ui_keypad_cerrar();
}

static void ok_cb(lv_event_t *e)
{
    (void)e;
    /* El callback se copia ANTES de cerrar: puede abrir otro teclado o un
     * dialogo, y s_kb ya no seria el mismo. */
    void (*cb)(const char *) = s_kb.on_ok;
    char texto[sizeof s_kb.texto];
    snprintf(texto, sizeof texto, "%s", s_kb.texto);
    ui_keypad_cerrar();
    if (cb) cb(texto);
}

void ui_keypad_cerrar(void)
{
    if (s_kb.raiz) {
        lv_obj_del(s_kb.raiz);
        s_kb.raiz = NULL;
    }
    s_kb.display = NULL;
    s_kb.on_ok = NULL;
    s_kb.fresco = false;
    s_kb.texto[0] = 0;
    s_kb.max_len = 0;
}

bool ui_keypad_abierto(void)
{
    return s_kb.raiz != NULL;
}

/* Una tecla del bloque de numeros: 140x64, fuente 24. */
static lv_obj_t *tecla(lv_obj_t *padre, const char *txt)
{
    lv_obj_t *b = lv_btn_create(padre);
    lv_obj_set_size(b, 140, 64);
    lv_obj_set_style_radius(b, UI_RADIUS_CTRL, 0);
    lv_obj_set_style_bg_color(b, UI_COLOR_CARD_HI, 0);
    lv_obj_set_style_bg_color(b, UI_COLOR_ORANGE, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, UI_FONT_VALUE, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, tecla_cb, LV_EVENT_CLICKED, (void *)txt);
    return b;
}

/* Boton de los de abajo (Aceptar / Cancelar). */
static lv_obj_t *boton(lv_obj_t *padre, const char *txt, lv_color_t color,
                       lv_event_cb_t cb)
{
    lv_obj_t *b = lv_btn_create(padre);
    lv_obj_set_size(b, 180, 56);
    lv_obj_set_style_radius(b, UI_RADIUS_CTRL, 0);
    lv_obj_set_style_bg_color(b, color, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

lv_obj_t *ui_keypad_open(const ui_keypad_cfg_t *cfg)
{
    if (!cfg) return NULL;
    /* La coma solo tiene sentido en un numero; con fecha/hora no se enseña. */
    const bool decimales = cfg->decimales && cfg->modo == UI_KEYPAD_TEXTO;

    ui_keypad_cerrar();   /* nunca dos a la vez */

    s_kb.max_len = cfg->max_len ? cfg->max_len : 12;
    if (s_kb.max_len > sizeof s_kb.texto - 1) s_kb.max_len = sizeof s_kb.texto - 1;
    s_kb.modo = cfg->modo;
    s_kb.on_ok = cfg->on_ok;
    s_kb.fresco = true;   /* la primera tecla borra lo que venga puesto */
    snprintf(s_kb.texto, sizeof s_kb.texto, "%s", cfg->inicial ? cfg->inicial : "");
    if (!teclas_validas(cfg->modo, s_kb.texto)) s_kb.texto[0] = 0;
    if (strlen(s_kb.texto) > s_kb.max_len) s_kb.texto[s_kb.max_len] = 0;

    /* Overlay: pantalla completa, oscurece y SE COME los toques de debajo (si no,
     * se podria pulsar lo que hay detras del teclado). */
    s_kb.raiz = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_kb.raiz);
    lv_obj_set_size(s_kb.raiz, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_kb.raiz, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_kb.raiz, LV_OPA_80, 0);
    lv_obj_add_flag(s_kb.raiz, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_kb.raiz, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(s_kb.raiz);

    /* Tarjeta del teclado. */
    lv_obj_t *card = lv_obj_create(s_kb.raiz);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 640, 524);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, UI_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_ORANGE, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_radius(card, UI_RADIUS_CARD, 0);
    lv_obj_set_style_pad_all(card, UI_PAD_16, 0);
    lv_obj_set_style_pad_gap(card, UI_PAD_12, 0);
    lv_obj_set_layout(card, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *titulo = lv_label_create(card);
    lv_obj_set_style_text_font(titulo, UI_FONT_TEXT_SB, 0);
    lv_obj_set_style_text_color(titulo, UI_COLOR_ORANGE, 0);
    lv_label_set_text(titulo, cfg->title ? cfg->title : "");
    lv_obj_set_width(titulo, lv_pct(100));

    /* Lo tecleado, en grande y alineado a la derecha (como una calculadora). */
    lv_obj_t *caja = lv_obj_create(card);
    lv_obj_remove_style_all(caja);
    lv_obj_set_size(caja, lv_pct(100), 60);
    lv_obj_set_style_bg_color(caja, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(caja, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(caja, UI_RADIUS_CTRL, 0);
    lv_obj_set_style_pad_right(caja, UI_PAD_16, 0);
    lv_obj_set_style_pad_left(caja, UI_PAD_16, 0);
    lv_obj_clear_flag(caja, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(caja, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(caja, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    s_kb.display = lv_label_create(caja);
    lv_obj_set_style_text_font(s_kb.display, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(s_kb.display, UI_COLOR_TEXT, 0);
    lv_label_set_long_mode(s_kb.display, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(s_kb.display, lv_pct(100));
    lv_obj_set_style_text_align(s_kb.display, LV_TEXT_ALIGN_RIGHT, 0);
    pintar_display();

    /* Las doce teclas: 1..9, y abajo C / 0 / coma / borrar-uno. */
    lv_obj_t *grid = lv_obj_create(card);
    lv_obj_remove_style_all(grid);
    lv_obj_set_size(grid, lv_pct(100), 292);
    lv_obj_set_style_pad_gap(grid, UI_PAD_12, 0);
    lv_obj_set_layout(grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(grid, LV_OBJ_FLAG_SCROLLABLE);

    static const char *const DIGITOS[] = { "1", "2", "3", "4", "5", "6",
                                           "7", "8", "9" };
    for (size_t i = 0; i < sizeof DIGITOS / sizeof DIGITOS[0]; i++) {
        tecla(grid, DIGITOS[i]);
    }
    tecla(grid, "C");
    tecla(grid, "0");
    if (decimales) {
        tecla(grid, ",");
    } else {
        /* Sin coma, la cuarta tecla de abajo no pinta nada: se deja un hueco
         * para que el 0 no baile de sitio. */
        lv_obj_t *hueco = lv_obj_create(grid);
        lv_obj_remove_style_all(hueco);
        lv_obj_set_size(hueco, 140, 64);
        lv_obj_clear_flag(hueco, LV_OBJ_FLAG_CLICKABLE);
    }
    tecla(grid, "<");

    /* Abajo: Cancelar / Aceptar. */
    lv_obj_t *fila = lv_obj_create(card);
    lv_obj_remove_style_all(fila);
    lv_obj_set_size(fila, lv_pct(100), 56);
    lv_obj_set_style_pad_gap(fila, UI_PAD_16, 0);
    lv_obj_set_layout(fila, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(fila, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(fila, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(fila, LV_OBJ_FLAG_SCROLLABLE);
    boton(fila, "Cancelar", UI_COLOR_CARD_HI, cerrar_cb);
    boton(fila, "Aceptar", UI_COLOR_GREEN, ok_cb);

    ESP_LOGD(TAG, "teclado abierto (%s)", cfg->title ? cfg->title : "");
    return s_kb.raiz;
}
