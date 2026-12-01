/* Dialogo modal generico (confirmacion / aviso) que usan varias paginas de
 * Ajustes: Energia del viaje, Reiniciar, etc.
 *
 * Sale de settings_panel.c dentro del troceo por paginas (ver
 * settings_common.h). Es el mismo codigo movido de sitio, sin cambios de
 * comportamiento.
 */
#include "settings_common.h"
#include "ui/widgets/ui_modal.h"

#include <lvgl.h>

/* === Dialogo de confirmacion con el estilo del aviso de Victron Keys =======
 * Modal grande (600x280), fondo oscurecido, borde y titulo naranja, texto grande
 * centrado y botones 220x60. Un unico helper para TODAS las confirmaciones, asi
 * quedan identicas en estilo y tamano. La accion (on_confirm) se ejecuta solo si
 * se pulsa el boton derecho; el modal se cierra siempre. */
static lv_obj_t *s_confirm_modal = NULL;
static ui_confirm_action_t s_confirm_action = NULL;

static void ui_confirm_btn_cb(lv_event_t *e)
{
    /* Cual boton fue: por user_data (NULL=Cancelar, no-NULL=OK), no por el
     * texto de la etiqueta. Antes comparaba lv_label_get_text() contra
     * "Cancelar" -- funciona solo mientras nadie cambie ese texto ni pase
     * "Cancelar" como ok_txt por error; un cambio de wording futuro en
     * cualquiera de los dos botones invertiria en silencio que boton hace
     * que cosa (cancelar podria ejecutar la accion, o confirmar no hacer
     * nada). Mismo patron ya usado en frigo_arrow_cb (frigo_history_screen.c).
     * Detectado auditando el 08-sep-2026. */
    bool ok = (lv_event_get_user_data(e) != NULL);
    ui_confirm_action_t action = s_confirm_action;
    if (s_confirm_modal) { lv_obj_del(s_confirm_modal); s_confirm_modal = NULL; }
    s_confirm_action = NULL;
    if (ok && action) action();
}

/* Constructor comun. Si 'cancelar_txt' es NULL no se crea el boton de cancelar:
 * un aviso de solo lectura no tiene nada que cancelar. */
static void mostrar_dialogo(const char *title, const char *msg,
                            const char *cancelar_txt,
                            const char *ok_txt, ui_confirm_action_t on_confirm)
{
    if (s_confirm_modal) return;
    s_confirm_action = on_confirm;

    ui_modal_cfg_t cfg = UI_MODAL_CFG_INIT;
    cfg.title = title;
    cfg.msg = msg;
    cfg.cancel_txt = cancelar_txt;
    cfg.ok_txt = ok_txt;
    cfg.on_btn = ui_confirm_btn_cb;
    s_confirm_modal = ui_modal_open(&cfg);
}

/* Envoltorio publico: confirmacion con los dos botones. */
void ui_show_confirm_dialog(const char *title, const char *msg,
                            const char *ok_txt, ui_confirm_action_t on_confirm)
{
    mostrar_dialogo(title, msg, "Cancelar", ok_txt, on_confirm);
}

/* Aviso de solo lectura: el mismo modal pero con un unico boton y sin accion.
 * Se usa al finalizar viaje para decir que ya se puede sacar la tarjeta. */
void ui_show_info_dialog(const char *title, const char *msg)
{
    /* Un solo boton: antes llamaba a la version de confirmacion y el aviso
     * salia con "Cancelar" al lado, que no cancela nada (auditoria 23-sep-2026). */
    mostrar_dialogo(title, msg, NULL, "Entendido", NULL);
}

/* Cierre forzado, para llamarlo al navegar sin haber respondido: el modal se
 * crea en lv_layer_top() (visible por encima de CUALQUIER pantalla, no solo
 * la que lo abrio) y solo se cerraba con sus propios botones -- "Reiniciar",
 * "Soltar tarjeta" etc podian quedar flotando encima de la pantalla
 * siguiente, con la accion original todavia armada si se pulsaba OK sin
 * fijarse. A proposito NO se ejecuta on_confirm: navegar fuera es abandonar,
 * no confirmar. Detectado por el usuario el 09-sep-2026. */
void ui_close_confirm_dialog(void)
{
    if (s_confirm_modal) { lv_obj_del(s_confirm_modal); s_confirm_modal = NULL; }
    s_confirm_action = NULL;
}
