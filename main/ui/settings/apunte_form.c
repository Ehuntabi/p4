/* apunte_form.c — el formulario para apuntar a mano desde el panel.
 * Ver apunte_form.h: para que, y por que la escritura va en otra tarea. */

#include "apunte_form.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <lvgl.h>
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

#include "ui.h"                        /* ui_aviso_breve */
#include "ui/widgets/ui_style.h"
#include "ui/widgets/ui_keypad.h"
#include "data/apunte_campos.h"        /* numero + topes, probados en host */
#include "data/bombona_csv.h"          /* apunte_csv_hora, probado en host */

static const char *TAG = "APUNTE_FORM";

/* Los cinco numeros que puede tener un apunte. El orden es el de la tabla de
 * valores que cuelga del formulario; el campo de verdad (apunte_campo_t) se
 * saca con campo_de() segun el tipo. */
enum { V_IMPORTE = 0, V_LITROS, V_KM, V_CUANTAS, V_PRECIO, V_N };

typedef struct {
    apunte_manual_tipo_t tipo;
    int anno, mes, dia, hora, min;
    char   num[V_N][12];       /* lo tecleado, tal cual ("104,12") */
    lv_obj_t *raiz;
    lv_obj_t *lbl_fecha;
    lv_obj_t *lbl_hora;
    lv_obj_t *lbl_error;
    lv_obj_t *btn_ok;
    lv_obj_t *lbl_btn_ok;
    void   (*on_guardado)(void);
    bool   guardando;
} form_t;

/* Uno a la vez. Se pone a NULL en cuanto se cierra: la tarea que guarda mira
 * este puntero antes de tocar nada (la pantalla puede haberse cerrado). */
static form_t *s_form = NULL;

/* Aviso del ultimo guardado bueno ("" = todo normal). Lo escribe la tarea que
 * guarda y lo lee el aviso flotante, ya fuera del cerrojo de LVGL. */
static char s_aviso[160];

/* Que campo esta editando el teclado abierto. Como solo hay un teclado, un
 * par de enteros basta; se rellenan justo antes de abrirlo. */
static int  s_editando_valor = -1;    /* V_* que esta editando el teclado */

bool ui_apunte_form_abierto(void)
{
    return s_form != NULL;
}

/* ── Fechas ──────────────────────────────────────────────────────────────── */

static void pintar_fechas(void)
{
    if (!s_form) return;
    if (s_form->lbl_fecha) {
        lv_label_set_text_fmt(s_form->lbl_fecha, "%02d/%02d/%04d",
                              s_form->dia, s_form->mes, s_form->anno);
    }
    if (s_form->lbl_hora) {
        lv_label_set_text_fmt(s_form->lbl_hora, "%02d:%02d", s_form->hora, s_form->min);
    }
}

/* Pone la FECHA de hoy (y NO la hora) o la HORA de ahora (y NO la fecha). Antes
 * eran lo mismo y tocar "Hoy" para arreglar el dia te cambiaba tambien la hora
 * que habias puesto a mano (arbitraje del 11-dic-2026). */
static void poner_hoy(bool fecha, bool hora)
{
    if (!s_form) return;
    const time_t t = time(NULL);
    struct tm tm_l;
    if (!localtime_r(&t, &tm_l)) return;
    if (fecha) {
        s_form->anno = tm_l.tm_year + 1900;
        s_form->mes  = tm_l.tm_mon + 1;
        s_form->dia  = tm_l.tm_mday;
    }
    if (hora) {
        s_form->hora = tm_l.tm_hour;
        s_form->min  = tm_l.tm_min;
    }
    pintar_fechas();
}

/* Mueve la fecha [dias] dias (negativo = atras). mktime normaliza el dia 0 o el
 * 32 y los cambios de mes y de anno: no hay que hacer cuentas a mano. */
static void mover_dias(int dias)
{
    if (!s_form) return;
    struct tm tm_l;
    memset(&tm_l, 0, sizeof tm_l);
    tm_l.tm_year = s_form->anno - 1900;
    tm_l.tm_mon  = s_form->mes - 1;
    tm_l.tm_mday = s_form->dia + dias;
    tm_l.tm_hour = s_form->hora;
    tm_l.tm_min  = s_form->min;
    tm_l.tm_isdst = -1;
    if (mktime(&tm_l) == (time_t)-1) return;   /* fuera de rango: no se mueve */
    s_form->anno = tm_l.tm_year + 1900;
    s_form->mes  = tm_l.tm_mon + 1;
    s_form->dia  = tm_l.tm_mday;
    pintar_fechas();
}

/* Mueve la hora [mins] minutos, cambiando de dia si hace falta: 23:50 +15 son
 * las 00:05 del dia siguiente, no las 00:05 de hoy (que serian 23 h antes de lo
 * que se quiere). Se hace sobre el epoch para que mktime resuelva los cambios
 * de hora y de dia. */
static void mover_minutos(int mins)
{
    if (!s_form) return;
    struct tm tm_l;
    memset(&tm_l, 0, sizeof tm_l);
    tm_l.tm_year = s_form->anno - 1900;
    tm_l.tm_mon  = s_form->mes - 1;
    tm_l.tm_mday = s_form->dia;
    tm_l.tm_hour = s_form->hora;
    tm_l.tm_min  = s_form->min + mins;
    tm_l.tm_isdst = -1;
    if (mktime(&tm_l) == (time_t)-1) return;
    s_form->anno = tm_l.tm_year + 1900;
    s_form->mes  = tm_l.tm_mon + 1;
    s_form->dia  = tm_l.tm_mday;
    s_form->hora = tm_l.tm_hour;
    s_form->min  = tm_l.tm_min;
    pintar_fechas();
}

/* ── Los numeros que se teclean ──────────────────────────────────────────── */

static apunte_campo_t campo_de(int idx)
{
    switch (idx) {
        case V_IMPORTE: return APUNTE_CAMPO_IMPORTE;
        case V_LITROS:  return APUNTE_CAMPO_LITROS;
        case V_KM:      return APUNTE_CAMPO_KM;
        case V_CUANTAS: return APUNTE_CAMPO_CUANTAS;
        default:        return APUNTE_CAMPO_PRECIO;
    }
}

/* Lo que enseña el boton de cada campo: lo tecleado o "--" (no hay dato). */
static void pintar_valor(int idx, lv_obj_t *lbl)
{
    if (!s_form || !lbl) return;
    lv_label_set_text(lbl, s_form->num[idx][0] ? s_form->num[idx] : "--");
}

static void error_poner(const char *txt)
{
    if (!s_form || !s_form->lbl_error) return;
    lv_label_set_text(s_form->lbl_error, txt ? txt : "");
}

/* Deja el boton de guardar como estaba (tras un fallo del que se puede
 * corregir: la tarjeta ocupada, una fecha repetida...). */
static void guardar_rearmar(void)
{
    if (!s_form) return;
    s_form->guardando = false;
    if (s_form->btn_ok) lv_obj_clear_state(s_form->btn_ok, LV_STATE_DISABLED);
    if (s_form->lbl_btn_ok) lv_label_set_text(s_form->lbl_btn_ok, "Guardar");
}

/* ── Tarea que escribe (fuera de la tarea de LVGL) ───────────────────────── */

typedef struct {
    apunte_manual_tipo_t tipo;
    apunte_manual_datos_t d;
} trabajo_t;

static void tarea_guardar(void *arg)
{
    trabajo_t *t = (trabajo_t *)arg;
    char motivo[160] = "";
    const esp_err_t r = apunte_manual_guardar(t->tipo, &t->d, motivo, sizeof motivo);
    const bool ok = (r == ESP_OK);
    /* motivo con texto en un ESP_OK = el apunte esta guardado pero la tarjeta no
     * lo ha cogido (SD en error). Se guarda ya, porque el formulario puede
     * haberse cerrado mientras tanto. */
    snprintf(s_aviso, sizeof s_aviso, "%s", (ok && motivo[0]) ? motivo : "");

    /* Pintar el resultado SIEMPRE con el cerrojo de LVGL, y solo si el
     * formulario sigue abierto (el usuario puede haberlo cerrado mientras
     * tanto: el apunte se ha guardado igual, pero ya no hay donde ponerlo). */
    if (lvgl_port_lock(2000)) {
        if (s_form) {
            if (ok) {
                void (*cb)(void) = s_form->on_guardado;
                ui_apunte_form_cerrar();
                /* El refresco de la tabla de detras no toca LVGL: solo avisa a
                 * la tarea del historico, asi que vale dentro del cerrojo. */
                if (cb) cb();
            } else {
                if (motivo[0] == 0) snprintf(motivo, sizeof motivo, "no se pudo guardar el apunte");
                error_poner(motivo);
                guardar_rearmar();
            }
        }
        lvgl_port_unlock();
    }

    if (ok) {
        /* Si la tarjeta no lo cogio, el aviso lo dice: es informacion que el
         * duenno necesita (la copia de la tarjeta es la que viaja). */
        ui_aviso_breve(s_aviso[0] ? "Guardado en la placa (la tarjeta no lo cogió)"
                                  : "Apunte guardado en el histórico",
                       4000);
    }
    ESP_LOGI(TAG, "apunte %d: %s%s", (int)t->tipo, ok ? "guardado" : "NO guardado",
             ok ? "" : " (ver el motivo en la pantalla)");

    free(t);
    vTaskDelete(NULL);
}

/* ── Guardar ─────────────────────────────────────────────────────────────── */

/* Compone "AAAA-MM-DD HH:MM:00" (hora local) y lo pasa por el parser probado en
 * host. Devuelve el epoch, o 0 si la fecha no vale. */
static uint32_t fecha_a_epoch(void)
{
    char txt[24];
    snprintf(txt, sizeof txt, "%04d-%02d-%02d %02d:%02d:00",
             s_form->anno, s_form->mes, s_form->dia, s_form->hora, s_form->min);
    uint32_t epoch = 0;
    if (!apunte_csv_hora(txt, &epoch)) return 0;
    return epoch;
}

/* Lee un campo numerico [idx]: deja el valor en *out. Devuelve NULL si vale, o
 * el texto del error (con el nombre y el limite del campo, que son los mismos
 * que usa el portal). [obligatorio] = false y vacio -> *hay = false. */
static const char *leer_numero(int idx, bool obligatorio, double *out, bool *hay,
                               char *error, size_t n)
{
    *hay = false;
    if (!s_form->num[idx][0]) {
        if (obligatorio) {
            snprintf(error, n, "%s: falta el dato.", apunte_campo_nombre(campo_de(idx)));
            return error;
        }
        return NULL;
    }
    double v = 0.0;
    if (!apunte_numero(s_form->num[idx], &v)) {
        snprintf(error, n, "%s no es un número: escribe, por ejemplo, 104,12.",
                 apunte_campo_nombre(campo_de(idx)));
        return error;
    }
    const apunte_campo_t c = campo_de(idx);
    if (!apunte_campo_vale(c, v)) {
        snprintf(error, n, "%s %s.", apunte_campo_nombre(c), apunte_campo_limite(c));
        return error;
    }
    *out = v;
    *hay = true;
    return NULL;
}

static void guardar_cb(lv_event_t *e)
{
    (void)e;
    if (!s_form || s_form->guardando) return;

    /* 1) La fecha, con el mismo parser que el portal y la tarjeta. */
    const uint32_t epoch = fecha_a_epoch();
    if (epoch == 0) {
        error_poner("La fecha no vale: revisa el día, el mes y el año.");
        return;
    }
    if (!apunte_fecha_creible(epoch)) {
        error_poner("Esa fecha es demasiado antigua: el histórico empieza en 2020.");
        return;
    }
    /* Del futuro no se apunta, pero eso solo se puede juzgar si el reloj de la
     * P4 vale: sin GPS ni RTC arranca en 1970 y CUALQUIER fecha seria "el
     * futuro". Margen de 15 min para desfases de reloj (antes eran 24 h: se
     * podia apuntar algo de esta noche a las 13:00). */
    const time_t ahora = time(NULL);
    if (ahora < (time_t)1577836800) {
        error_poner("El reloj de la P4 no está en hora: espera al GPS y vuelve a "
                    "guardar el apunte.");
        return;
    }
    if ((long long)epoch > (long long)ahora + 900LL) {
        error_poner("Esa fecha está en el futuro: un apunte no se puede apuntar "
                    "antes de que pase.");
        return;
    }

    /* 2) Los numeros, con los topes de data/apunte_campos.h. */
    trabajo_t *t = calloc(1, sizeof *t);
    if (!t) {
        error_poner("Sin memoria para guardar el apunte.");
        return;
    }
    t->tipo = s_form->tipo;
    t->d.epoch = epoch;
    snprintf(t->d.moneda, sizeof t->d.moneda, "EUR");   /* como el apunte del movil */

    char error[160];
    double v = 0.0;
    bool hay = false;

    if (s_form->tipo == APUNTE_MANUAL_REPOSTAJE) {
        if (leer_numero(V_IMPORTE, true, &v, &hay, error, sizeof error)) {
            error_poner(error); free(t); return;
        }
        t->d.importe = v;
        if (leer_numero(V_LITROS, false, &v, &hay, error, sizeof error)) {
            error_poner(error); free(t); return;
        }
        if (hay) t->d.litros = v;
        if (leer_numero(V_KM, false, &v, &hay, error, sizeof error)) {
            error_poner(error); free(t); return;
        }
        if (hay) t->d.km = v;
    } else if (s_form->tipo == APUNTE_MANUAL_BOMBONA_COMPRA) {
        if (leer_numero(V_PRECIO, true, &v, &hay, error, sizeof error)) {
            error_poner(error); free(t); return;
        }
        t->d.precio = v;
        if (leer_numero(V_CUANTAS, false, &v, &hay, error, sizeof error)) {
            error_poner(error); free(t); return;
        }
        /* El mismo defecto que la cabina y el portal: una bombona. */
        t->d.cuantas = hay ? (unsigned)(v + 0.5) : 1u;
    }
    /* Un cambio de bombona es solo una fecha: ni importes ni cantidades. */

    /* 3) A escribir, en una tarea aparte (la SD puede tardar). */
    error_poner("");
    s_aviso[0] = 0;
    s_form->guardando = true;
    if (s_form->btn_ok) lv_obj_add_state(s_form->btn_ok, LV_STATE_DISABLED);
    if (s_form->lbl_btn_ok) lv_label_set_text(s_form->lbl_btn_ok, "Guardando...");

    if (xTaskCreate(tarea_guardar, "apunte", 8192, t, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no puedo crear la tarea que guarda el apunte");
        guardar_rearmar();
        error_poner("No se pudo guardar: no hay memoria para la tarea.");
        free(t);
    }
}

/* ── Callbacks del teclado ───────────────────────────────────────────────── */

/* Cada boton de valor guarda su indice en el user_data; al volver del teclado se
 * repinta ESE boton. Como el teclado es modal, basta con apuntar el label que
 * se esta editando. */
static lv_obj_t *s_lbl_editando = NULL;

static void keypad_valor_cb(const char *texto)
{
    if (!s_form || s_editando_valor < 0) return;
    snprintf(s_form->num[s_editando_valor], sizeof s_form->num[0], "%s", texto ? texto : "");
    if (s_lbl_editando) pintar_valor(s_editando_valor, s_lbl_editando);
    s_lbl_editando = NULL;
    s_editando_valor = -1;
}

static void keypad_fecha_cb(const char *digitos)
{
    if (!s_form) return;
    if (!digitos || strlen(digitos) != 8) {
        error_poner("La fecha se teclea completa: DDMMAAAA (por ejemplo 06122026).");
        return;
    }
    const int d = (digitos[0] - '0') * 10 + (digitos[1] - '0');
    const int m = (digitos[2] - '0') * 10 + (digitos[3] - '0');
    const int a = (digitos[4] - '0') * 1000 + (digitos[5] - '0') * 100 +
                  (digitos[6] - '0') * 10 + (digitos[7] - '0');
    /* No se comprueba aqui si el dia existe: lo hace fecha_a_epoch() al guardar,
     * con el mismo parser que el portal (y asi el mensaje es uno solo). */
    s_form->dia = d; s_form->mes = m; s_form->anno = a;
    error_poner("");
    pintar_fechas();
}

static void keypad_hora_cb(const char *digitos)
{
    if (!s_form) return;
    if (!digitos || strlen(digitos) != 4) {
        error_poner("La hora se teclea completa: HHMM (por ejemplo 1638).");
        return;
    }
    const int h = (digitos[0] - '0') * 10 + (digitos[1] - '0');
    const int m = (digitos[2] - '0') * 10 + (digitos[3] - '0');
    if (h > 23 || m > 59) {
        error_poner("Esa hora no existe: HHMM, de 0000 a 2359.");
        return;
    }
    s_form->hora = h; s_form->min = m;
    error_poner("");
    pintar_fechas();
}

/* ── Piezas del formulario ───────────────────────────────────────────────── */

static lv_obj_t *fila(lv_obj_t *padre, lv_coord_t alto)
{
    lv_obj_t *row = lv_obj_create(padre);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, alto);
    lv_obj_set_style_pad_gap(row, UI_PAD_8, 0);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    return row;
}

static void rotulo(lv_obj_t *fila_padre, const char *txt)
{
    lv_obj_t *l = lv_label_create(fila_padre);
    lv_obj_set_width(l, 150);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT_SOFT, 0);
    lv_label_set_text(l, txt);
}

/* Boton pequeno de los de mover la fecha ("−1", "+7", "Hoy"). */
static lv_obj_t *btn_peq(lv_obj_t *fila_padre, const char *txt, lv_event_cb_t cb,
                         void *ud)
{
    lv_obj_t *b = lv_btn_create(fila_padre);
    lv_obj_set_size(b, 64, 52);
    lv_obj_set_style_radius(b, UI_RADIUS_CTRL, 0);
    lv_obj_set_style_bg_color(b, UI_COLOR_CARD_HI, 0);
    lv_obj_set_style_bg_color(b, UI_COLOR_ORANGE, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    return b;
}

/* Boton del valor de un campo (lo que se teclea). */
static lv_obj_t *btn_valor(lv_obj_t *fila_padre, int idx, lv_coord_t ancho,
                           lv_event_cb_t cb)
{
    lv_obj_t *b = lv_btn_create(fila_padre);
    lv_obj_set_size(b, ancho, 52);
    lv_obj_set_style_radius(b, UI_RADIUS_CTRL, 0);
    lv_obj_set_style_bg_color(b, UI_COLOR_BG, 0);
    lv_obj_set_style_border_color(b, UI_COLOR_ORANGE, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, UI_FONT_VALUE, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_obj_center(l);
    pintar_valor(idx, l);
    /* idx+1: un user_data 0/NULL es "sin dato" en medio LVGL, y el campo 0 es
     * una posicion legitima. Se resta al leerlo. */
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)(intptr_t)(idx + 1));
    return l;
}

/* Un boton de valor pulsado: [e] lleva el indice del campo en el user_data. */
static void valor_click_cb(lv_event_t *e)
{
    if (!s_form || s_form->guardando) return;
    const int idx = (int)(intptr_t)lv_event_get_user_data(e) - 1;
    if (idx < 0 || idx >= V_N) return;

    s_editando_valor = idx;
    /* El label del boton pulsado es su primer hijo. */
    lv_obj_t *btn = lv_event_get_target(e);
    s_lbl_editando = lv_obj_get_child(btn, 0);

    ui_keypad_cfg_t kc = { 0 };
    kc.title    = apunte_campo_nombre(campo_de(idx));
    kc.inicial  = s_form->num[idx];
    kc.max_len  = (idx == V_KM) ? 7 : 10;
    kc.modo     = UI_KEYPAD_TEXTO;
    kc.decimales = (idx == V_IMPORTE || idx == V_LITROS || idx == V_PRECIO);
    kc.on_ok    = keypad_valor_cb;
    ui_keypad_open(&kc);
}

static void fecha_click_cb(lv_event_t *e)
{
    (void)e;
    if (!s_form || s_form->guardando) return;
    char digitos[16];
    snprintf(digitos, sizeof digitos, "%02d%02d%04d", s_form->dia, s_form->mes, s_form->anno);

    ui_keypad_cfg_t kc = { 0 };
    kc.title   = "Fecha (DDMMAAAA)";
    kc.inicial = digitos;
    kc.max_len = 8;
    kc.modo    = UI_KEYPAD_FECHA;
    kc.on_ok   = keypad_fecha_cb;
    ui_keypad_open(&kc);
}

static void hora_click_cb(lv_event_t *e)
{
    (void)e;
    if (!s_form || s_form->guardando) return;
    char digitos[8];
    snprintf(digitos, sizeof digitos, "%02d%02d", s_form->hora, s_form->min);

    ui_keypad_cfg_t kc = { 0 };
    kc.title   = "Hora (HHMM)";
    kc.inicial = digitos;
    kc.max_len = 4;
    kc.modo    = UI_KEYPAD_HORA;
    kc.on_ok   = keypad_hora_cb;
    ui_keypad_open(&kc);
}

/* Los botones de mover: el user_data lleva los dias o los minutos. */
static void dias_cb(lv_event_t *e)
{
    if (!s_form || s_form->guardando) return;
    mover_dias((int)(intptr_t)lv_event_get_user_data(e));
}

static void minutos_cb(lv_event_t *e)
{
    if (!s_form || s_form->guardando) return;
    mover_minutos((int)(intptr_t)lv_event_get_user_data(e));
}

static void hoy_cb(lv_event_t *e)
{
    (void)e;
    if (!s_form || s_form->guardando) return;
    poner_hoy(true, false);   /* solo la fecha */
    error_poner("");
}

static void ahora_cb(lv_event_t *e)
{
    (void)e;
    if (!s_form || s_form->guardando) return;
    poner_hoy(false, true);   /* solo la hora */
    error_poner("");
}

static void cancelar_cb(lv_event_t *e)
{
    (void)e;
    if (s_form && s_form->guardando) return;   /* se esta escribiendo en la SD */
    ui_apunte_form_cerrar();
}

static lv_obj_t *boton(lv_obj_t *fila_padre, const char *txt, lv_color_t color,
                       lv_event_cb_t cb, lv_obj_t **lbl_out)
{
    lv_obj_t *b = lv_btn_create(fila_padre);
    lv_obj_set_size(b, 180, 56);
    lv_obj_set_style_radius(b, UI_RADIUS_CTRL, 0);
    lv_obj_set_style_bg_color(b, color, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT, 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    if (lbl_out) *lbl_out = l;
    return b;
}

/* ── Abrir / cerrar ──────────────────────────────────────────────────────── */

void ui_apunte_form_cerrar(void)
{
    ui_keypad_cerrar();          /* el teclado siempre muere con el formulario */
    if (!s_form) return;
    form_t *form = s_form;
    lv_obj_t *raiz = s_form->raiz;
    s_form->raiz = NULL;
    s_form = NULL;               /* antes de borrar: los callbacks ya no ven nada */
    if (raiz) lv_obj_del(raiz);
    /* Y la estructura: sin esto se perdian ~116 B de heap interno en CADA
     * apertura (lo cazo el arbitraje: la prueba de 20 vueltas bajaba ~110 B por
     * vuelta y no volvia). */
    free(form);
    s_editando_valor = -1;
    s_lbl_editando = NULL;
}

void ui_apunte_form_abrir(apunte_manual_tipo_t tipo, void (*on_guardado)(void))
{
    if (s_form) return;          /* ya hay uno abierto */

    s_form = calloc(1, sizeof *s_form);
    if (!s_form) {
        ESP_LOGE(TAG, "sin memoria para el formulario");
        return;
    }
    s_form->tipo = tipo;
    s_form->on_guardado = on_guardado;
    snprintf(s_form->num[V_CUANTAS], sizeof s_form->num[0], "1");
    snprintf(s_form->num[V_IMPORTE], sizeof s_form->num[0], "%s", "");
    snprintf(s_form->num[V_PRECIO],  sizeof s_form->num[0], "%s", "");
    poner_hoy(true, true);   /* abre con la fecha y la hora de ahora */

    /* Overlay: pantalla completa, oscurece y se come los toques de debajo. */
    s_form->raiz = lv_obj_create(lv_layer_top());
    lv_obj_t *raiz = s_form->raiz;
    lv_obj_remove_style_all(raiz);
    lv_obj_set_size(raiz, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(raiz, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(raiz, LV_OPA_80, 0);
    lv_obj_add_flag(raiz, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(raiz, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(raiz);

    /* Tarjeta del formulario. */
    lv_obj_t *card = lv_obj_create(raiz);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 900, 524);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, UI_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_ORANGE, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_radius(card, UI_RADIUS_CARD, 0);
    lv_obj_set_style_pad_all(card, UI_PAD_16, 0);
    lv_obj_set_style_pad_gap(card, UI_PAD_8, 0);
    lv_obj_set_layout(card, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    /* Titulo + la pista de que se deja vacio lo que no se sepa. */
    lv_obj_t *cab = fila(card, 40);
    lv_obj_t *tit = lv_label_create(cab);
    lv_obj_set_style_text_font(tit, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(tit, UI_COLOR_ORANGE, 0);
    const char *titulo = "Apuntar repostaje";
    if (tipo == APUNTE_MANUAL_BOMBONA_COMPRA) titulo = "Apuntar compra de bombona";
    else if (tipo == APUNTE_MANUAL_BOMBONA_CAMBIO) titulo = "Apuntar cambio de bombona";
    lv_label_set_text(tit, titulo);

    /* FECHA: [-7] [-1] [dd/mm/aaaa] [+1] [+7] [Hoy] */
    lv_obj_t *f = fila(card, 56);
    rotulo(f, "FECHA");
    btn_peq(f, "-7", dias_cb, (void *)(intptr_t)-7);
    btn_peq(f, "-1", dias_cb, (void *)(intptr_t)-1);
    lv_obj_t *bf = lv_btn_create(f);
    lv_obj_set_size(bf, 180, 52);
    lv_obj_set_style_radius(bf, UI_RADIUS_CTRL, 0);
    lv_obj_set_style_bg_color(bf, UI_COLOR_BG, 0);
    lv_obj_set_style_border_color(bf, UI_COLOR_ORANGE, 0);
    lv_obj_set_style_border_width(bf, 1, 0);
    lv_obj_set_style_shadow_width(bf, 0, 0);
    s_form->lbl_fecha = lv_label_create(bf);
    lv_obj_set_style_text_font(s_form->lbl_fecha, UI_FONT_VALUE, 0);
    lv_obj_set_style_text_color(s_form->lbl_fecha, UI_COLOR_TEXT, 0);
    lv_obj_center(s_form->lbl_fecha);
    lv_obj_add_event_cb(bf, fecha_click_cb, LV_EVENT_CLICKED, NULL);
    btn_peq(f, "+1", dias_cb, (void *)(intptr_t)1);
    btn_peq(f, "+7", dias_cb, (void *)(intptr_t)7);
    btn_peq(f, "Hoy", hoy_cb, NULL);

    /* HORA: [-1h] [-15m] [hh:mm] [+15m] [+1h] [Ahora] */
    f = fila(card, 56);
    rotulo(f, "HORA");
    btn_peq(f, "-1h", minutos_cb, (void *)(intptr_t)-60);
    btn_peq(f, "-15", minutos_cb, (void *)(intptr_t)-15);
    lv_obj_t *bh = lv_btn_create(f);
    lv_obj_set_size(bh, 140, 52);
    lv_obj_set_style_radius(bh, UI_RADIUS_CTRL, 0);
    lv_obj_set_style_bg_color(bh, UI_COLOR_BG, 0);
    lv_obj_set_style_border_color(bh, UI_COLOR_ORANGE, 0);
    lv_obj_set_style_border_width(bh, 1, 0);
    lv_obj_set_style_shadow_width(bh, 0, 0);
    s_form->lbl_hora = lv_label_create(bh);
    lv_obj_set_style_text_font(s_form->lbl_hora, UI_FONT_VALUE, 0);
    lv_obj_set_style_text_color(s_form->lbl_hora, UI_COLOR_TEXT, 0);
    lv_obj_center(s_form->lbl_hora);
    lv_obj_add_event_cb(bh, hora_click_cb, LV_EVENT_CLICKED, NULL);
    btn_peq(f, "+15", minutos_cb, (void *)(intptr_t)15);
    btn_peq(f, "+1h", minutos_cb, (void *)(intptr_t)60);
    btn_peq(f, "Ahora", ahora_cb, NULL);

    /* Los campos del tipo. */
    if (tipo == APUNTE_MANUAL_REPOSTAJE) {
        f = fila(card, 56);
        rotulo(f, "IMPORTE (EUR)");
        btn_valor(f, V_IMPORTE, 220, valor_click_cb);
        f = fila(card, 56);
        rotulo(f, "LITROS (L)");
        btn_valor(f, V_LITROS, 220, valor_click_cb);
        f = fila(card, 56);
        rotulo(f, "KM");
        btn_valor(f, V_KM, 220, valor_click_cb);
    } else if (tipo == APUNTE_MANUAL_BOMBONA_COMPRA) {
        f = fila(card, 56);
        rotulo(f, "BOMBONAS");
        btn_valor(f, V_CUANTAS, 220, valor_click_cb);
        f = fila(card, 56);
        rotulo(f, "PRECIO (EUR)");
        btn_valor(f, V_PRECIO, 220, valor_click_cb);
    }

    /* El error, en rojo y a lo ancho (dos lineas caben). */
    s_form->lbl_error = lv_label_create(card);
    lv_obj_set_width(s_form->lbl_error, lv_pct(100));
    lv_obj_set_height(s_form->lbl_error, 40);
    lv_obj_set_style_text_font(s_form->lbl_error, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_form->lbl_error, UI_COLOR_RED, 0);
    lv_label_set_long_mode(s_form->lbl_error, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_form->lbl_error, "");

    /* Botones. */
    lv_obj_t *pie = fila(card, 56);
    lv_obj_set_flex_align(pie, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    boton(pie, "Cancelar", UI_COLOR_CARD_HI, cancelar_cb, NULL);
    s_form->btn_ok = boton(pie, "Guardar", UI_COLOR_GREEN, guardar_cb,
                           &s_form->lbl_btn_ok);

    pintar_fechas();
    ESP_LOGI(TAG, "formulario abierto (tipo %d)", (int)tipo);
}
