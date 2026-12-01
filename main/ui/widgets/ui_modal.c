#include "ui_modal.h"

static lv_obj_t *crear_boton(lv_obj_t *fila, const char *txt, void *ud,
                             const ui_modal_cfg_t *cfg, lv_color_t fondo,
                             bool texto_oscuro)
{
    lv_obj_t *btn = lv_btn_create(fila);
    if (cfg->btn_w != LV_SIZE_CONTENT || cfg->btn_h != LV_SIZE_CONTENT) {
        lv_obj_set_size(btn, cfg->btn_w, cfg->btn_h);
    }
    lv_obj_set_style_bg_color(btn, fondo, 0);
    if (cfg->btn_radius >= 0) lv_obj_set_style_radius(btn, cfg->btn_radius, 0);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, txt);
    lv_obj_set_style_text_font(lbl, cfg->btn_font, 0);
    if (texto_oscuro) lv_obj_set_style_text_color(lbl, UI_COLOR_BG, 0);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, cfg->on_btn, LV_EVENT_CLICKED, ud);
    return btn;
}

lv_obj_t *ui_modal_open(const ui_modal_cfg_t *cfg)
{
    if (!cfg || !cfg->title || !cfg->msg) return NULL;

    /* Fondo a pantalla completa, en lv_layer_top() para verse desde cualquier
     * pantalla (no solo la que lo abre). */
    lv_obj_t *modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(modal, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(modal, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(modal, LV_OPA_70, 0);
    lv_obj_set_style_border_width(modal, 0, 0);
    lv_obj_set_style_radius(modal, 0, 0);
    lv_obj_set_style_pad_all(modal, 0, 0);
    lv_obj_clear_flag(modal, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *dlg = lv_obj_create(modal);
    lv_obj_set_size(dlg, cfg->w, cfg->h);
    lv_obj_center(dlg);
    lv_obj_set_style_bg_color(dlg, UI_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, cfg->color, 0);
    lv_obj_set_style_border_width(dlg, cfg->border_w, 0);
    lv_obj_set_style_radius(dlg, UI_RADIUS_CARD, 0);
    lv_obj_set_style_pad_all(dlg, UI_PAD_24, 0);
    lv_obj_set_layout(dlg, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(dlg, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(dlg, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    if (cfg->dlg_no_scroll) lv_obj_clear_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(dlg);
    lv_obj_set_style_text_font(title, cfg->title_font, 0);
    lv_obj_set_style_text_color(title, cfg->color, 0);
    lv_label_set_text(title, cfg->title);

    lv_obj_t *msg = lv_label_create(dlg);
    lv_obj_set_style_text_font(msg, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(msg, lv_color_white(), 0);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, lv_pct(100));
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(msg, cfg->msg);

    /* Siempre una fila transparente, tambien con un solo boton: asi queda
     * centrado igual que cuando el boton colgaba directo del dialogo. */
    lv_obj_t *fila = lv_obj_create(dlg);
    lv_obj_remove_style_all(fila);
    lv_obj_set_size(fila, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(fila, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(fila, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(fila, LV_FLEX_ALIGN_SPACE_AROUND,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    if (cfg->cancel_txt) {
        crear_boton(fila, cfg->cancel_txt, NULL, cfg, UI_COLOR_CARD_BORDER, false);
    }
    if (cfg->ok_txt) {
        crear_boton(fila, cfg->ok_txt, (void *)1, cfg, cfg->color, cfg->ok_text_dark);
    }
    return modal;
}
