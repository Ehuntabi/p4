#include "gastos_logica.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define MAX_COLS 40
#define LINEA_MAX 1024

static void copia(char *dst, size_t n, const char *src)
{
    if (!n) return;
    size_t i = 0;
    for (; src && src[i] && i + 1 < n; i++) dst[i] = src[i];
    dst[i] = 0;
}

static void limpia_salto(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ')) s[--n] = 0;
}

/* Trocea por comas RESPETANDO los campos vacios (strtok se los come y
 * desplazaria todas las columnas). Devuelve cuantos campos hay. */
static int trocear(char *linea, char **campos, int max)
{
    int n = 0;
    campos[n++] = linea;
    for (char *p = linea; *p && n < max; p++) {
        if (*p == ',') {
            *p = 0;
            campos[n++] = p + 1;
        }
    }
    return n;
}

static double numero(const char *s)
{
    if (!s || !*s) return 0.0;
    char buf[64];
    size_t i = 0;
    for (; s[i] && i + 1 < sizeof(buf); i++) buf[i] = (s[i] == ',') ? '.' : s[i];
    buf[i] = 0;
    char *fin = NULL;
    double d = strtod(buf, &fin);
    if (fin == buf) return 0.0;
    return d;
}

static int columna(char **cab, int n, const char *nombre)
{
    for (int i = 0; i < n; i++) {
        char limpio[48];
        copia(limpio, sizeof(limpio), cab[i]);
        /* la cabecera puede traer espacios de un POST a mano */
        size_t a = 0, b = strlen(limpio);
        while (a < b && (limpio[a] == ' ' || limpio[a] == '\t')) a++;
        while (b > a && (limpio[b-1] == ' ' || limpio[b-1] == '\t')) b--;
        limpio[b] = 0;
        if (!strcmp(limpio + a, nombre)) return i;
    }
    return -1;
}

static bool mes_valido(const char *m)
{
    return m && strlen(m) >= 7 && isdigit((unsigned char)m[0]) &&
           isdigit((unsigned char)m[1]) && isdigit((unsigned char)m[2]) &&
           isdigit((unsigned char)m[3]) && m[4] == '-' &&
           isdigit((unsigned char)m[5]) && isdigit((unsigned char)m[6]);
}

void gastos_init(gastos_t *g)
{
    if (!g) return;
    memset(g, 0, sizeof(*g));
}

gasto_mes_t *gastos_mes(gastos_t *g, const char *mes)
{
    if (!g || !mes_valido(mes)) return NULL;
    for (int i = 0; i < g->n; i++) {
        if (!strncmp(g->meses[i].mes, mes, 7)) return &g->meses[i];
    }
    if (g->n >= GASTOS_MAX_MESES) return NULL;
    gasto_mes_t *m = &g->meses[g->n++];
    memset(m, 0, sizeof(*m));
    copia(m->mes, sizeof(m->mes), mes);
    m->mes[7] = 0;
    return m;
}

void gastos_ordenar(gastos_t *g)
{
    if (!g) return;
    for (int i = 0; i + 1 < g->n; i++) {
        for (int j = i + 1; j < g->n; j++) {
            if (strcmp(g->meses[i].mes, g->meses[j].mes) > 0) {
                gasto_mes_t t = g->meses[i];
                g->meses[i] = g->meses[j];
                g->meses[j] = t;
            }
        }
    }
}

static void apunta_moneda(gastos_t *g, const char *m)
{
    if (!m || !*m) return;
    if (!g->moneda[0]) {
        copia(g->moneda, sizeof(g->moneda), m);
    } else if (strcmp(g->moneda, m) != 0) {
        g->varias = true;
    }
}

bool gastos_epoch_visto(uint32_t *vistos, int *n, int max, uint32_t epoch)
{
    if (!vistos || !n || max <= 0) return false;
    for (int i = 0; i < *n; i++) {
        if (vistos[i] == epoch) return false;      /* ya estaba */
    }
    if (*n >= max) return false;                   /* llena: no se apunta */
    vistos[(*n)++] = epoch;
    return true;
}

bool gastos_epoch_esta(const uint32_t *vistos, int n, uint32_t epoch)
{
    if (!vistos) return false;
    for (int i = 0; i < n; i++) {
        if (vistos[i] == epoch) return true;
    }
    return false;
}

void gastos_add_repostaje(gastos_t *g, const char *mes, double importe,
                          double litros, const char *moneda)
{
    if (!g || !mes || !mes[0]) return;
    gasto_mes_t *m = gastos_mes(g, mes);
    if (!m) return;
    if (importe > 0.0) { m->gasoil_e += importe; m->n_gasoil++; }
    if (litros  > 0.0) m->gasoil_l += litros;
    apunta_moneda(g, moneda && moneda[0] ? moneda : "EUR");
}

void gastos_add_bombona(gastos_t *g, const char *mes, double precio,
                        const char *moneda)
{
    if (!g || !mes || !mes[0]) return;
    gasto_mes_t *m = gastos_mes(g, mes);
    if (!m) return;
    if (precio > 0.0) { m->gas_e += precio; m->n_gas++; }
    apunta_moneda(g, moneda && moneda[0] ? moneda : "EUR");
}

bool gastos_sumar_tipo(gastos_t *g, const char *tipo, FILE *f)
{
    if (!g || !tipo || !f) return false;

    char linea[LINEA_MAX];
    if (!fgets(linea, sizeof(linea), f)) return false;
    limpia_salto(linea);

    char *cab[MAX_COLS];
    int nc = trocear(linea, cab, MAX_COLS);
    if (nc < 2) return false;
    /* La primera columna es siempre la fecha (csv_por_tipo la pone ahi). Una
     * cabecera ajena -- "foo,bar" -- no es una hoja valida aunque tenga 2
     * columnas: debe devolver false, no pasar como "sin filas". */
    if (strcmp(cab[0], "fecha_hora") != 0) return false;

    const int c_moneda = columna(cab, nc, "moneda");
    const int c_importe = columna(cab, nc, "importe");
    const int c_litros  = columna(cab, nc, "litros");
    const int c_precio  = columna(cab, nc, "precio");
    const int c_coste   = columna(cab, nc, "coste");
    const int c_noches  = columna(cab, nc, "noches");
    const int c_minutos = columna(cab, nc, "minutos");
    const int c_cobro   = columna(cab, nc, "cobro");
    const int c_p_agua  = columna(cab, nc, "precio_agua");
    const int c_p_gris  = columna(cab, nc, "precio_grises");
    const int c_p_wc    = columna(cab, nc, "precio_wc");
    const int c_p_luz   = columna(cab, nc, "precio_luz");
    const int c_p_ducha = columna(cab, nc, "precio_duchas");
    const int c_p_bas   = columna(cab, nc, "precio_basura");

    const bool es_repo  = !strcmp(tipo, "repostaje");
    const bool es_peaje = !strcmp(tipo, "peaje");
    const bool es_pern  = !strcmp(tipo, "pernocta");
    const bool es_agua  = !strcmp(tipo, "agua");
    const bool es_bomb  = !strcmp(tipo, "bombona");
    const bool es_mant  = !strcmp(tipo, "mantenimiento");
    const bool es_itv   = !strcmp(tipo, "itv");
    if (!es_repo && !es_peaje && !es_pern && !es_agua && !es_bomb && !es_mant && !es_itv)
        return false;

    while (fgets(linea, sizeof(linea), f)) {
        limpia_salto(linea);
        if (!linea[0]) continue;
        char *campos[MAX_COLS];
        int nf = trocear(linea, campos, MAX_COLS);
        if (nf < 2) continue;
        gasto_mes_t *m = gastos_mes(g, campos[0]);
        if (!m) continue;                  /* fecha rara: no se inventa el mes */
        if (c_moneda >= 0 && c_moneda < nf) apunta_moneda(g, campos[c_moneda]);

        if (es_repo) {
            m->gasoil_e += numero(c_importe >= 0 && c_importe < nf ? campos[c_importe] : NULL);
            m->gasoil_l += numero(c_litros  >= 0 && c_litros  < nf ? campos[c_litros]  : NULL);
            m->n_gasoil++;
        } else if (es_peaje) {
            m->peajes_e += numero(c_importe >= 0 && c_importe < nf ? campos[c_importe] : NULL);
            m->n_peajes++;
        } else if (es_bomb) {
            m->gas_e += numero(c_precio >= 0 && c_precio < nf ? campos[c_precio] : NULL);
            m->n_gas++;
        } else if (es_mant) {
            m->manten_e += numero(c_coste >= 0 && c_coste < nf ? campos[c_coste] : NULL);
            m->n_manten++;
        } else if (es_itv) {
            m->itv_e += numero(c_precio >= 0 && c_precio < nf ? campos[c_precio] : NULL);
            m->n_itv++;
        } else if (es_agua) {
            double t = 0;
            if (c_p_agua >= 0 && c_p_agua < nf) t += numero(campos[c_p_agua]);
            if (c_p_gris >= 0 && c_p_gris < nf) t += numero(campos[c_p_gris]);
            if (c_p_wc   >= 0 && c_p_wc   < nf) t += numero(campos[c_p_wc]);
            m->agua_e += t;
            m->n_agua++;
        } else if (es_pern) {
            /* Misma cuenta que totales_sumar_en(): precio por unidad (noche o
             * 24 h), minimo una, tope 60, mas los servicios que se paguen
             * aparte. */
            double precio = numero(c_precio >= 0 && c_precio < nf ? campos[c_precio] : NULL);
            double unidades = numero(c_noches >= 0 && c_noches < nf ? campos[c_noches] : NULL);
            if (unidades < 1.0) unidades = 1.0;
            if (unidades > 60.0) unidades = 60.0;
            if (c_cobro >= 0 && c_cobro < nf &&
                strstr(campos[c_cobro], "24h")) {
                double min = numero(c_minutos >= 0 && c_minutos < nf ? campos[c_minutos] : NULL);
                if (min > 0) {
                    long u = (long)((min + 1439.0) / 1440.0);
                    if (u < 1) u = 1;
                    if (u > 60) u = 60;
                    unidades = (double)u;
                }
            }
            double extras = 0;
            if (c_p_agua  >= 0 && c_p_agua  < nf) extras += numero(campos[c_p_agua]);
            if (c_p_gris  >= 0 && c_p_gris  < nf) extras += numero(campos[c_p_gris]);
            if (c_p_wc    >= 0 && c_p_wc    < nf) extras += numero(campos[c_p_wc]);
            if (c_p_luz   >= 0 && c_p_luz   < nf) extras += numero(campos[c_p_luz]);
            if (c_p_ducha >= 0 && c_p_ducha < nf) extras += numero(campos[c_p_ducha]);
            if (c_p_bas   >= 0 && c_p_bas   < nf) extras += numero(campos[c_p_bas]);
            m->areas_e += precio * unidades + extras;
            m->n_areas++;
        }
    }
    /* La cabecera era valida: una hoja sin filas (p. ej. peajes.csv de un viaje
     * sin peajes) no es un error. Solo se devuelve false si el fichero estaba
     * vacio, no tenia la cabecera esperada o el tipo no es conocido. */
    return true;
}

void gastos_sumar_km(gastos_t *g, const char *mes, FILE *f)
{
    if (!g || !f) return;
    char linea[LINEA_MAX];
    if (!fgets(linea, sizeof(linea), f)) return;
    limpia_salto(linea);
    char *cab[MAX_COLS];
    int nc = trocear(linea, cab, MAX_COLS);
    if (nc < 2) return;
    const int c_km = columna(cab, nc, "km");
    if (c_km < 0) return;

    double ultimo = -1;
    while (fgets(linea, sizeof(linea), f)) {
        limpia_salto(linea);
        if (!linea[0]) continue;
        char *campos[MAX_COLS];
        int nf = trocear(linea, campos, MAX_COLS);
        if (c_km < nf) {
            double v = numero(campos[c_km]);
            if (v >= 0) ultimo = v;
        }
    }
    if (ultimo > 0) {
        gasto_mes_t *m = gastos_mes(g, mes);
        if (m) m->km += ultimo;
    }
}
