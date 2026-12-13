#include "data/termo_media.h"

#include <string.h>

void termo_media_reset(termo_media_t *t, int dia)
{
    if (t == NULL) return;
    memset(t, 0, sizeof(*t));
    t->dia = dia;
}

void termo_media_anyade(termo_media_t *t, int dia, uint8_t nivel, float t_c, double dt_s)
{
    if (t == NULL) return;
    if (t->dia != dia) termo_media_reset(t, dia);
    if (nivel >= TERMO_MEDIA_NIVELES) return;
    /* Sonda sin dato (-127) o valor absurdo: no cuenta para la media. */
    if (!(t_c > -120.0f && t_c < 100.0f)) return;
    if (dt_s < 0.0) dt_s = 0.0;
    if (dt_s > 60.0) dt_s = 60.0;

    termo_media_nivel_t *n = &t->v[nivel];
    if (!n->hay) {
        n->hay = true;
        n->min_tc = t_c;
        n->max_tc = t_c;
    }
    if (t_c < n->min_tc) n->min_tc = t_c;
    if (t_c > n->max_tc) n->max_tc = t_c;
    n->n++;
    n->suma_tc += (double)t_c;
    n->seg += dt_s;
}

bool termo_media_nivel(const termo_media_t *t, uint8_t nivel,
                       float *media, float *min_c, float *max_c,
                       uint32_t *muestras, double *horas)
{
    if (t == NULL || nivel >= TERMO_MEDIA_NIVELES) return false;
    const termo_media_nivel_t *n = &t->v[nivel];
    if (!n->hay || n->n == 0) return false;
    if (media)    *media = (float)(n->suma_tc / (double)n->n);
    if (min_c)    *min_c = n->min_tc;
    if (max_c)    *max_c = n->max_tc;
    if (muestras) *muestras = n->n;
    if (horas)    *horas = n->seg / 3600.0;
    return true;
}

/* ── Instancia de la placa ───────────────────────────────────────────────── */

static termo_media_t s_global;
static bool s_global_ini;

void termo_media_global_anyade(int dia, uint8_t nivel, float t_c, double dt_s)
{
    if (!s_global_ini) {
        termo_media_reset(&s_global, dia);
        s_global_ini = true;
    }
    termo_media_anyade(&s_global, dia, nivel, t_c, dt_s);
}

void termo_media_global_get(termo_media_t *out)
{
    if (out == NULL) return;
    *out = s_global;
}
