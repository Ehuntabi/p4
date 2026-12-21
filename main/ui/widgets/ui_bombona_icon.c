/* ui_bombona_icon.c — ver ui_bombona_icon.h */
#include "ui_bombona_icon.h"
#include "ui_style.h"

#define BOMBONA_W 56
#define BOMBONA_H 76
#define BOMBONA_BODY_H 56
#define BOMBONA_FILL_MAX_H 48

/* Codigo de estado para no repintar en cada pasada de 500 ms si nada cambia
 * (mismo criterio que los tanques y la bateria de view_overview.c). */
static uint32_t codigo_estado(int level, bool fresh, bool seen, bool alerta)
{
    uint32_t nivel = (level < 0 || level > 100) ? 127u : (uint32_t)level;
    return 1u | (nivel << 1) | (fresh ? (1u << 8) : 0u) |
           (seen ? (1u << 9) : 0u) | (alerta ? (1u << 10) : 0u);
}

lv_obj_t *ui_bombona_icon_create(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, BOMBONA_W, BOMBONA_H);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_CLICKABLE);

    /* Boquilla (arriba), cuello y cuerpo. Todos los altos y radios en la
     * rejilla de 4 px de ui_style.h. */
    lv_obj_t *cap = lv_obj_create(root);
    lv_obj_remove_style_all(cap);
    lv_obj_set_size(cap, 20, 8);
    lv_obj_set_style_radius(cap, 4, 0);
    lv_obj_set_style_bg_opa(cap, LV_OPA_COVER, 0);
    lv_obj_clear_flag(cap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(cap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(cap, LV_ALIGN_TOP_MID, 0, 4);

    lv_obj_t *neck = lv_obj_create(root);
    lv_obj_remove_style_all(neck);
    lv_obj_set_size(neck, 12, 8);
    lv_obj_set_style_radius(neck, 4, 0);
    lv_obj_set_style_bg_opa(neck, LV_OPA_COVER, 0);
    lv_obj_clear_flag(neck, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(neck, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(neck, LV_ALIGN_TOP_MID, 0, 12);

    lv_obj_t *body = lv_obj_create(root);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, 40, BOMBONA_BODY_H);
    lv_obj_set_style_border_width(body, 2, 0);
    lv_obj_set_style_border_opa(body, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(body, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(body, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(body, 12, 0);
    lv_obj_set_style_pad_all(body, 4, 0);
    lv_obj_set_style_clip_corner(body, true, 0);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(body, LV_ALIGN_BOTTOM_MID, 0, 0);

    lv_obj_t *fill = lv_obj_create(body);
    lv_obj_remove_style_all(fill);
    lv_obj_set_width(fill, lv_pct(100));
    lv_obj_set_height(fill, 0);
    lv_obj_set_style_radius(fill, 4, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(fill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(fill, LV_ALIGN_BOTTOM_MID, 0, 0);

    lv_obj_set_user_data(root, NULL);
    ui_bombona_icon_set(root, -1, false, false, false);
    return root;
}

void ui_bombona_icon_set(lv_obj_t *icon, int level_pct, bool fresh,
                         bool seen, bool alerta)
{
    if (!icon) return;
    const uint32_t codigo = codigo_estado(level_pct, fresh, seen, alerta);
    if ((uintptr_t)lv_obj_get_user_data(icon) == (uintptr_t)codigo) return;
    lv_obj_set_user_data(icon, (void *)(uintptr_t)codigo);

    lv_obj_t *cap = lv_obj_get_child(icon, 0);
    lv_obj_t *neck = lv_obj_get_child(icon, 1);
    lv_obj_t *body = lv_obj_get_child(icon, 2);
    lv_obj_t *fill = body ? lv_obj_get_child(body, 0) : NULL;
    if (!cap || !neck || !body || !fill) return;

    const bool hay_nivel = seen && fresh && level_pct >= 0 && level_pct <= 100;
    lv_color_t color = UI_COLOR_TEXT_DIM;
    if (seen && fresh) {
        if (level_pct < 0 || alerta) color = UI_COLOR_YELLOW;
        else if (level_pct <= 10)    color = UI_COLOR_RED;
        else                         color = UI_COLOR_ORANGE;
    }

    lv_obj_set_style_bg_color(cap, color, 0);
    lv_obj_set_style_bg_color(neck, color, 0);
    lv_obj_set_style_border_color(body, color, 0);

    if (hay_nivel && level_pct > 0) {
        int h = (level_pct * BOMBONA_FILL_MAX_H + 99) / 100;
        if (h < 4) h = 4;
        lv_obj_set_height(fill, h);
        lv_obj_set_style_bg_color(fill, color, 0);
        lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
    } else {
        lv_obj_set_height(fill, 0);
        lv_obj_set_style_bg_opa(fill, LV_OPA_TRANSP, 0);
    }
}
