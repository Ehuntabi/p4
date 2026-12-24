/* ui_bombona_icon.c — ver ui_bombona_icon.h */
#include "ui_bombona_icon.h"
#include "ui_style.h"

/* 56 px de bombona + 12 px del LED de recepcion a la derecha. */
#define BOMBONA_W 68
#define BOMBONA_BX (-6)   /* centra la bombona en los 56 px de la izquierda */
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
    lv_obj_align(cap, LV_ALIGN_TOP_MID, BOMBONA_BX, 4);

    lv_obj_t *neck = lv_obj_create(root);
    lv_obj_remove_style_all(neck);
    lv_obj_set_size(neck, 12, 8);
    lv_obj_set_style_radius(neck, 4, 0);
    lv_obj_set_style_bg_opa(neck, LV_OPA_COVER, 0);
    lv_obj_clear_flag(neck, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(neck, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(neck, LV_ALIGN_TOP_MID, BOMBONA_BX, 12);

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
    lv_obj_align(body, LV_ALIGN_BOTTOM_MID, BOMBONA_BX, 0);

    lv_obj_t *fill = lv_obj_create(body);
    lv_obj_remove_style_all(fill);
    lv_obj_set_width(fill, lv_pct(100));
    lv_obj_set_height(fill, 0);
    lv_obj_set_style_radius(fill, 4, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(fill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(fill, LV_ALIGN_BOTTOM_MID, 0, 0);

    /* LED pequeno de recepcion del Senso4s, a la derecha del cuerpo. Verde
     * con halo cuando el ultimo anuncio es fresco; gris como los LEDs de los
     * botones camper cuando no llega nada. */
    lv_obj_t *dot = lv_obj_create(root);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 8, 8);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(dot, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_shadow_color(dot, UI_COLOR_GREEN, 0);
    lv_obj_set_style_shadow_ofs_x(dot, 0, 0);
    lv_obj_set_style_shadow_ofs_y(dot, 0, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -4, 10);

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
    lv_obj_t *dot = lv_obj_get_child(icon, 3);
    lv_obj_t *fill = body ? lv_obj_get_child(body, 0) : NULL;
    if (!cap || !neck || !body || !dot || !fill) return;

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

    /* LED de recepcion: encendido solo si el anuncio es fresco. */
    const lv_color_t dot_bg = fresh ? UI_COLOR_GREEN : UI_COLOR_CARD_BORDER;
    if (lv_obj_get_style_bg_color(dot, 0).full != dot_bg.full)
        lv_obj_set_style_bg_color(dot, dot_bg, 0);
    const lv_coord_t sh = fresh ? 8 : 0;
    if (lv_obj_get_style_shadow_width(dot, 0) != sh)
        lv_obj_set_style_shadow_width(dot, sh, 0);
    const lv_opa_t sh_opa = fresh ? LV_OPA_80 : LV_OPA_TRANSP;
    if (lv_obj_get_style_shadow_opa(dot, 0) != sh_opa)
        lv_obj_set_style_shadow_opa(dot, sh_opa, 0);
    const lv_coord_t sp = fresh ? 2 : 0;
    if (lv_obj_get_style_shadow_spread(dot, 0) != sp)
        lv_obj_set_style_shadow_spread(dot, sp, 0);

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
