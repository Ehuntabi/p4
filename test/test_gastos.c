/* test_gastos.c - La suma de gastos por mes (gastos_logica.c), en el PC.
 *
 * Lo que se prueba es lo que se puede equivocar callando: columnas por NOMBRE
 * y no por posicion, campos vacios que NO son cero, la pernocta por noches o
 * por 24 h, y que el ITV no se mezcle con el mantenimiento. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "data/gastos_logica.h"

static int fallos;

static void ok(bool c, const char *q)
{
    if (!c) { printf("FALLO: %s\n", q); fallos++; }
}

static void aprox(double a, double b, const char *q)
{
    if (fabs(a - b) > 0.005) {
        printf("FALLO: %s (%.3f != %.3f)\n", q, a, b);
        fallos++;
    }
}

/* Escribe un CSV de prueba en /tmp y lo deja abierto para gastos_sumar_tipo. */
static FILE *csv(const char *nombre, const char *contenido)
{
    char ruta[128];
    snprintf(ruta, sizeof(ruta), "/tmp/gastos_%s", nombre);
    FILE *f = fopen(ruta, "w");
    if (!f) { printf("no puedo crear %s\n", ruta); fallos++; return NULL; }
    fputs(contenido, f);
    fclose(f);
    return fopen(ruta, "r");
}

static const gasto_mes_t *mes(const gastos_t *g, const char *m)
{
    for (int i = 0; i < g->n; i++)
        if (!strncmp(g->meses[i].mes, m, 7)) return &g->meses[i];
    return NULL;
}

int main(void)
{
    printf("test_gastos: suma de gastos por mes desde los CSV del viaje\n");
    gastos_t g;
    gastos_init(&g);

    /* repostajes con las columnas en OTRO orden y un importe vacio (no es 0,
     * es "no se anoto": no debe sumar y el apunte cuenta igual). */
    FILE *f = csv("repostajes.csv",
        "fecha_hora,moneda,importe,litros,km,calculado\n"
        "2026-09-26 10:00,EUR,60.50,40.0,1000,\n"
        "2026-09-27 11:00,EUR,,0,1010,\n"             /* importe vacio */
        "2026-09-28 12:00,EUR,55,38.5,1060,\n"
        "2026-10-02 09:00,EUR,40,30,1200,\n");
    ok(f && gastos_sumar_tipo(&g, "repostaje", f), "repostajes.csv se lee");
    if (f) fclose(f);

    f = csv("peajes.csv",
        "fecha_hora,moneda,importe\n"
        "2026-09-26 12:00,EUR,12.40\n"
        "2026-09-26 18:00,EUR,8.10\n");
    ok(f && gastos_sumar_tipo(&g, "peaje", f), "peajes.csv se lee");
    if (f) fclose(f);

    /* pernocta: 2 noches a 15 + agua 1,5 + luz 2; y otra cobrada por 24 h
     * (25 h = 2 dias de 24 h). */
    f = csv("pernoctas.csv",
        "fecha_hora,sitio,minutos,noches,cobro,moneda,precio,precio_agua,precio_luz\n"
        "2026-09-26 20:00,area,0,2,noche,EUR,15,1.5,2\n"
        "2026-09-30 20:00,camping,1500,1,24h,EUR,20,,\n");
    ok(f && gastos_sumar_tipo(&g, "pernocta", f), "pernoctas.csv se lee");
    if (f) fclose(f);

    f = csv("aguas.csv",
        "fecha_hora,moneda,precio_grises,precio_wc,precio_agua\n"
        "2026-09-27 09:00,EUR,3,,2\n");
    ok(f && gastos_sumar_tipo(&g, "agua", f), "aguas.csv se lee");
    if (f) fclose(f);

    f = csv("bombonas.csv",
        "fecha_hora,cuantas,moneda,precio\n"
        "2026-10-01 10:00,1,EUR,35.90\n");
    ok(f && gastos_sumar_tipo(&g, "bombona", f), "bombonas.csv se lee");
    if (f) fclose(f);

    f = csv("mantenimientos.csv",
        "fecha_hora,km,coste,otros_motivo\n"
        "2026-10-05 10:00,1500,120,frenos\n");
    ok(f && gastos_sumar_tipo(&g, "mantenimiento", f), "mantenimientos.csv se lee");
    if (f) fclose(f);

    f = csv("itvs.csv",
        "fecha_hora,resultado,km,moneda,precio\n"
        "2026-10-06 09:00,favorable,1600,EUR,45.20\n");
    ok(f && gastos_sumar_tipo(&g, "itv", f), "itvs.csv se lee");
    if (f) fclose(f);

    /* km de los viajes */
    f = csv("contadores.csv",
        "fecha_hora,horas_activo,wh_cargados,wh_gastados,wh_solar,horas_sol,km\n"
        "2026-09-26 10:00,0,0,0,0,0,0\n"
        "2026-09-28 18:00,5,100,50,20,1.5,250.0\n");
    if (f) { gastos_sumar_km(&g, "2026-09", f); fclose(f); }

    const gasto_mes_t *m9 = mes(&g, "2026-09");
    const gasto_mes_t *m10 = mes(&g, "2026-10");
    ok(m9 != NULL && m10 != NULL, "salen los dos meses");
    if (m9) {
        aprox(m9->gasoil_e, 115.50, "septiembre: gasoil 60,50+55 (el vacio no suma)");
        aprox(m9->gasoil_l, 78.5, "septiembre: litros");
        ok(m9->n_gasoil == 3, "septiembre: 3 repostajes");
        aprox(m9->peajes_e, 20.50, "septiembre: peajes");
        ok(m9->n_peajes == 2, "septiembre: 2 peajes");
        aprox(m9->areas_e, 30 + 3.5 + 40, "septiembre: areas (15*2+1,5+2 + 20*2)");
        ok(m9->n_areas == 2, "septiembre: 2 pernoctas");
        aprox(m9->agua_e, 5, "septiembre: aguas 3+2");
        aprox(m9->km, 250, "septiembre: km del viaje");
    }
    if (m10) {
        aprox(m10->gasoil_e, 40, "octubre: gasoil");
        aprox(m10->gas_e, 35.90, "octubre: bombona");
        ok(m10->n_gas == 1, "octubre: 1 bombona");
        aprox(m10->manten_e, 120, "octubre: mantenimiento");
        aprox(m10->itv_e, 45.20, "octubre: itv APARTE de mantenimiento");
        ok(m10->n_itv == 1, "octubre: 1 itv");
    }
    ok(!g.varias, "una sola moneda");
    ok(!strcmp(g.moneda, "EUR"), "moneda EUR");

    gastos_ordenar(&g);
    ok(g.n == 2 && !strncmp(g.meses[0].mes, "2026-09", 7) &&
       !strncmp(g.meses[1].mes, "2026-10", 7), "los meses salen ordenados");

    /* una segunda moneda levanta el aviso */
    f = csv("peajes2.csv",
        "fecha_hora,moneda,importe\n"
        "2026-10-07 10:00,CHF,5\n");
    if (f) { gastos_sumar_tipo(&g, "peaje", f); fclose(f); }
    ok(g.varias, "euro + franco suizo -> varias monedas");

    /* ── Lo que solo esta en la NVS (11-dic-2026) ─────────────────────────
     * Con la tarjeta caida el apunte se guarda en la placa pero no en el CSV.
     * El endpoint suma los CSV y, al final, los de la NVS que no esten: esto
     * fija la mitad pura. */
    {
        gastos_t g2;
        gastos_init(&g2);
        uint32_t vistos[8];
        int nv = 0;
        ok(gastos_epoch_visto(vistos, &nv, 8, 1000u), "epoch nuevo: se apunta");
        ok(!gastos_epoch_visto(vistos, &nv, 8, 1000u), "epoch repetido: no se apunta dos veces");
        ok(gastos_epoch_esta(vistos, nv, 1000u), "el epoch apuntado se encuentra");
        ok(!gastos_epoch_esta(vistos, nv, 2000u), "el que no esta, no se encuentra");
        /* Llena: no se apunta mas (y el que llama lo cuenta como no visto). */
        for (int i = 1; i < 8; i++) gastos_epoch_visto(vistos, &nv, 8, 1000u + (uint32_t)i * 10u);
        ok(!gastos_epoch_visto(vistos, &nv, 8, 9999u), "lista llena: no apunta y lo dice");

        gastos_add_repostaje(&g2, "2026-12", 45.60, 30.0, "EUR");
        gastos_add_bombona(&g2, "2026-12", 19.90, "EUR");
        gastos_ordenar(&g2);
        ok(g2.n == 1 && !strcmp(g2.meses[0].mes, "2026-12"), "los dos caen en su mes");
        ok(g2.meses[0].gasoil_e > 45.59 && g2.meses[0].gasoil_e < 45.61, "repostaje sumado");
        ok(g2.meses[0].gasoil_l > 29.9 && g2.meses[0].gasoil_l < 30.1, "litros sumados");
        ok(g2.meses[0].n_gasoil == 1, "cuenta el repostaje");
        ok(g2.meses[0].gas_e > 19.89 && g2.meses[0].gas_e < 19.91, "bombona sumada");
        ok(g2.meses[0].n_gas == 1, "cuenta la bombona");
        ok(!strcmp(g2.moneda, "EUR") && !g2.varias, "moneda EUR sin aviso de varias");
    }

    /* una cabecera que no es de un tipo conocido no suma nada */
    f = csv("raro.csv", "foo,bar\n1,2\n");
    ok(f && !gastos_sumar_tipo(&g, "peaje", f), "cabecera rara: no suma");
    if (f) fclose(f);

    if (fallos) { printf("test_gastos: %d FALLOS\n", fallos); return 1; }
    printf("test_gastos: OK\n");
    return 0;
}
