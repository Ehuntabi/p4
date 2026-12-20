/* Energia del viaje: tarjeta de Ajustes (Autocaravana) con la energia del viaje.
 *
 * OJO, cambio de fondo el 24-ago-2026: esta tarjeta YA NO abre ni cierra
 * viajes. Los viajes se declaran en el cuaderno de la pantalla de la cabina, y
 * es ese inicio el que pone los contadores a cero (/api/viaje -> op_inicio).
 * Antes habia aqui un "Inicio"/"Finalizar" y un aviso al arrancar, o sea un
 * segundo viaje en paralelo que nadie sincronizaba: si no te acordabas de
 * pulsarlo, el resumen.txt del viaje se llevaba la energia del anterior.
 *
 * 24-sep-2026: FUERA la tarjeta de datos del submenu Autocaravana. Los numeros
 * (cargado, consumido, medias por dia) ya estan en tres sitios -- los CSV del
 * viaje en la SD, la vista Historico solar ("Viaje X kWh") y el portal -- y
 * tenerlos ademas dentro de un menu de AJUSTES era datos en el sitio
 * equivocado. Lo que si era unico eran los dos botones, y cada uno se ha ido a
 * su casa:
 *   - "Poner a cero" (viaje)  -> vista Historico solar, junto al dato del viaje
 *   - "Soltar tarjeta"        -> Ajustes -> Tarjeta SD (de donde salio)
 * Aqui quedan los dos constructores, para que el aspecto y los avisos sean los
 * mismos en los dos sitios (y no haya dos copias que diverjan).
 */
#include "settings_panel.h"
#include "settings_common.h"
#include "ui/widgets/ui_card.h"   /* paleta compartida (UI_COLOR_CARD) */
#include "fonts/fonts_es.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <lvgl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "data/trip_computer.h"
#include "battery_history.h"
#include "data/solar_daily.h"
#include "ne185_vlog.h"
#include "datalogger.h"
#include "camera.h"   /* sd_reader_cuantos(): decir POR QUE no se suelta la tarjeta */
#include "portal/config_server_viaje.h"   /* viaje_abierto_nombre(): no soltar la tarjeta con viaje abierto */

/* ── Reset del viaje y soltar tarjeta ──────────────────────────────── */
static void do_trip_reset_action(void)
{
    /* Los contadores del viaje. La tarjeta que los enseñaba ya no existe: el
     * dato vive en Historico solar y en los CSV del viaje. */
    trip_computer_reset();
}

static void trip_reset_btn_cb(lv_event_t *e)
{
    (void)e;
    ui_show_confirm_dialog(LV_SYMBOL_WARNING "  Energía del viaje",
        "Poner los contadores a cero?\n\n"
        "Normalmente no hace falta: se ponen solos al\n"
        "empezar un viaje en la pantalla de la cabina.",
        "Poner a cero", do_trip_reset_action);
}

/* Soltar la tarjeta: se vuelca TODO lo que hay pendiente en memoria y se
 * desmonta, para poder sacarla sin corromper nada. Despues ya no se escribe mas
 * hasta reiniciar; el aviso final lo deja claro.
 *
 * El trabajo va en su propia tarea (#8 de la auditoria SD del 12-dic-2026):
 * los flush y datalogger_close_sd hacen E/S de SD y NVS; hacerlo en el callback
 * de LVGL congelaba la pantalla mientras la tarjeta respondia. El callback solo
 * valida el estado y lanza la tarea; el dialogo final se enseña al volver con
 * el cerrojo de LVGL. */
static volatile bool s_soltar_en_curso = false;

static void soltar_tarjeta_tarea(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG_SETTINGS, "Soltar tarjeta: volcando todo");
    /* PRIMERO SE PARA EL MUESTREO (C5 residual, auditoria 20-dic-2026): entre
     * el volcado de cada modulo y el desmontaje entraban muestras nuevas que
     * ya no se escribian. Con sd_quiesce(true), battery_history/ne185/solar/
     * datalogger dejan de acumular; el mutex de cada uno garantiza que lo que
     * ya estaba a medio entrar quede antes de su volcado. Si al final no se
     * desmonta, se reanuda para no perder datos. */
    sd_quiesce(true);
    /* SE MIRA SI LOS VOLCADOS ENTRARON (auditoria 13-nov): antes se llamaba a
     * todos, se desmontaba igual y se decia "Todo guardado" aunque alguno se
     * hubiera saltado por no conseguir el bus (200 ms) — lo que quedaba en RAM
     * se tiraba con el desmontaje y el usuario leia que estaba todo. */
    bool todo_ok = battery_history_flush();        /* historico de corriente/tension/panel */
    todo_ok = solar_daily_flush() && todo_ok;      /* dia de produccion (NVS + cola CSV) */
    todo_ok = ne185_vlog_flush() && todo_ok;       /* comparativa NE185 (hasta 10 min en RAM) */
    trip_computer_flush();                         /* contadores a NVS */
    todo_ok = datalogger_flush() && todo_ok;       /* lo que quede del registro del frigo */

    const char *titulo = NULL;
    const char *cuerpo = NULL;
    if (!todo_ok) {
        sd_quiesce(false);   /* la tarjeta sigue montada: reanudar muestreo */
        titulo = LV_SYMBOL_WARNING "  No se pudo guardar todo";
        cuerpo = "Algun volcado no ha entrado (la tarjeta estaba\n"
                 "ocupada o ha fallado). NO se ha soltado la tarjeta\n"
                 "para no perder lo que queda en memoria.\n\n"
                 "Espera unos segundos y vuelve a intentarlo.";
    } else {
        const esp_err_t err = datalogger_close_sd();   /* incluye su propio flush */
        if (err != ESP_OK) sd_quiesce(false);   /* no se desmonto: reanudar */
        if (err == ESP_OK) {
            titulo = LV_SYMBOL_SD_CARD "  Tarjeta suelta";
            cuerpo = "Todo guardado.\n\nYa puedes sacar la tarjeta.\n\n"
                     "Para volver a registrar, reinicia la pantalla.";
        } else if (sd_reader_cuantos() > 0) {
            /* Ficheros de la tarjeta abiertos por un lector troceado (una
             * descarga en curso desde la web, la galeria). Desmontar ahora
             * dejaria el .tar o la foto a medias, asi que no se hace: se dice
             * lo que pasa (16-oct-2026). */
            titulo = LV_SYMBOL_WARNING "  Tarjeta en uso";
            cuerpo = "Se ha guardado todo lo pendiente, pero hay una\n"
                     "descarga o una lectura en curso de la tarjeta.\n\n"
                     "Espera a que acabe y vuelve a intentarlo.";
        } else {
            titulo = LV_SYMBOL_WARNING "  Tarjeta ocupada";
            cuerpo = "Se ha guardado todo lo pendiente, pero la tarjeta\n"
                     "no se ha podido soltar (puede estar ocupada).\n\n"
                     "Espera unos segundos y vuelve a intentarlo.";
        }
    }

    if (lvgl_port_lock(1000)) {
        ui_show_info_dialog(titulo, cuerpo);
        lvgl_port_unlock();
    } else {
        ESP_LOGW(TAG_SETTINGS, "Soltar tarjeta: sin cerrojo LVGL para enseñar el resultado");
    }
    s_soltar_en_curso = false;
    vTaskDelete(NULL);
}

static void do_soltar_tarjeta_action(void)
{
    /* A9-09 (auditoria del 29-nov-2026): con la SD no montada o ya soltada, los
     * flush de abajo devuelven false y el dialogo decia "la tarjeta estaba
     * ocupada o ha fallado. NO se ha soltado..." (falso: no hay nada que
     * soltar). Se consulta el estado ANTES de los flush y se dice la verdad. */
    const datalogger_sd_estado_t sd_est = datalogger_sd_estado();
    if (sd_est == DL_SD_NO_MONTADA) {
        ui_show_info_dialog(LV_SYMBOL_SD_CARD "  Tarjeta SD",
            "No hay tarjeta montada:\nno monto al arrancar.\n\n"
            "Apaga, pon la tarjeta y\nreinicia la pantalla.");
        return;
    }
    if (sd_est == DL_SD_SOLTADA) {
        ui_show_info_dialog(LV_SYMBOL_SD_CARD "  Tarjeta SD",
            "La tarjeta ya esta soltada.\n\n"
            "Puedes sacarla; para volver a usarla\nreinicia la pantalla.");
        return;
    }
    if (s_soltar_en_curso) {
        ui_show_info_dialog(LV_SYMBOL_SD_CARD "  Tarjeta SD",
            "Ya se esta soltando la tarjeta.\n\nEspera al aviso.");
        return;
    }
    s_soltar_en_curso = true;
    if (xTaskCreate(soltar_tarjeta_tarea, "soltar_sd", 12288, NULL, 3, NULL) != pdPASS) {
        s_soltar_en_curso = false;
        ui_show_info_dialog(LV_SYMBOL_WARNING "  Sin memoria",
            "No he podido crear la tarea para soltar la tarjeta.\nPrueba otra vez.");
    }
}

static void trip_finish_btn_cb(lv_event_t *e)
{
    (void)e;
    /* CON UN VIAJE ABIERTO LA TARJETA NO SE SUELTA (auditoria del 13-oct-2026).
     * Desmontarla con el viaje abierto dejaba a la P4 sin sitio donde escribir:
     * el cierre daba 507 para siempre, los apuntes de la cabina tambien (su cola
     * se atascaba entera), no se podia descartar el viaje ni empezar otro, y del
     * apagon solo se salia reiniciando con la tarjeta puesta. El viaje lo cierra
     * la pantalla de la cabina, asi que aqui solo se explica. */
    char viaje[64];
    if (viaje_abierto_nombre(viaje, sizeof(viaje))) {
        char cuerpo[320];
        /* 4 lineas: del modal de 280 px quedan 137 px utiles para el mensaje,
         * o sea 5 lineas de 24 px (arbitraje 13-nov). Antes pedia 8 y la ultima
         * instruccion quedaba tapada por los botones. */
        snprintf(cuerpo, sizeof(cuerpo),
                 "Hay un viaje ABIERTO (%s).\n\n"
                 "Si sacas la tarjeta, la P4 no puede cerrarlo.\n"
                 "Termina el viaje en la cabina y vuelve.", viaje);
        ui_show_info_dialog(LV_SYMBOL_WARNING "  Viaje abierto", cuerpo);
        return;
    }
    ui_show_confirm_dialog(LV_SYMBOL_SD_CARD "  Soltar tarjeta",
        "Se guarda todo y se suelta la tarjeta\npara poder sacarla.\n\n"
        "Despues no se registra nada mas\nhasta reiniciar la pantalla.",
        "Soltar", do_soltar_tarjeta_action);
}

/* ── Botones, para colocarlos donde toque ────────────────────────────────
 * Devuelven el boton ya hecho (con su aviso de confirmacion), sin padre fijo:
 * quien llame decide donde ponerlo. */
lv_obj_t *trip_reset_button_create(lv_obj_t *parent)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, 190, 44);
    /* Etiqueta de 20 (linea 24) en 44: el relleno vertical del tema la sacaba
     * 1 px del area de contenido (SOBRA=1 en Tarjeta SD con el boton hermano,
     * 14-dic-2026). Con 8 cabe (44-16=28) y el texto centrado no se mueve. */
    lv_obj_set_style_pad_ver(btn, UI_PAD_8, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_CYAN, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "Poner a cero");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20_es, 0);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, trip_reset_btn_cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

lv_obj_t *trip_eject_button_create(lv_obj_t *parent)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, 190, 44);
    lv_obj_set_style_pad_ver(btn, UI_PAD_8, 0);   /* SOBRA=1, igual que trip_reset */
    lv_obj_set_style_bg_color(btn, UI_COLOR_CYAN, 0);   /* azul de la pagina de la SD */
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, LV_SYMBOL_SD_CARD "  Soltar tarjeta");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20_es, 0);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, trip_finish_btn_cb, LV_EVENT_CLICKED, NULL);
    return btn;
}
