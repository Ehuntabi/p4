/* ui_bombona_icon.h — icono de bombona de gas con relleno segun el nivel.
 *
 * Lo pinta la vista Overview a la derecha del boton Luz EXT. Es un dibujo
 * hecho con objetos LVGL (cuerpo, cuello, boquilla y relleno) para que el
 * nivel se lea de un vistazo sin ocupar texto: el relleno sube de 0 a 100 %. */
#pragma once

#include <stdbool.h>
#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_bombona_icon_create(lv_obj_t *parent);

/* Actualiza el relleno. [level_pct] 0..100, o <0 si no hay lectura valida.
 * [fresh] = el ultimo anuncio es reciente; [seen] = se ha oido alguna vez;
 * [alerta] = error o anomalia activa (el borde se pone amarillo).
 * Si no hay lectura fresca, el relleno se oculta y el borde queda gris: no se
 * inventa un nivel viejo. */
void ui_bombona_icon_set(lv_obj_t *icon, int level_pct, bool fresh,
                         bool seen, bool alerta);

#ifdef __cplusplus
}
#endif
