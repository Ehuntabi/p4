/* config_server_gastos.c - GET /api/gastos: los gastos de la autocaravana por
 * mes y categoria, sumados de la tarjeta (08-dic-2026).
 *
 * PARA QUE. La app enseñaba los viajes uno a uno, pero no habia una vista de
 * "cuanto llevo gastado". Los importes ya estan en los CSV de cada viaje (y en
 * /sdcard/vehiculo para lo que no cae dentro de un viaje); aqui se recorren y
 * se suman por mes, con la aritmetica de gastos_logica.c (probada en el PC).
 *
 * NO se suman monedas distintas: si aparece mas de una, "varias":true y la app
 * lo avisa. Es lo mismo que hace el resumen de cada viaje.
 *
 * Se pide con la clave del PORTAL (como /api/state): es leer, no cambiar nada.
 * El barrido toca la SD, asi que va con el cerrojo del bus; son ficheros
 * pequeños y solo se pide cuando el usuario abre la pestaña de gastos. */
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include "camera.h"                    /* camera_sd_bus_lock/unlock */
#include "config_server_gastos.h"
#include "config_server_internal.h"    /* REQUIRE_AUTH, VEHICULO_DIR */
#include "data/gastos_logica.h"

static const char *TAG = "gastos";

#define VIAJES_DIR "/sdcard/viajes"

/* Una hoja por tipo; el nombre del fichero es "<tipo>s.csv". */
static const char *const TIPOS[] = {
    "repostaje", "peaje", "pernocta", "agua", "bombona", "mantenimiento", "itv",
};

static bool anade(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static bool anade(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n < 0 || *pos + (size_t)n >= cap) return false;
    *pos += (size_t)n;
    return true;
}

/* Suma las hojas de una carpeta (un viaje o el historial del vehiculo). */
static void sumar_carpeta(gastos_t *g, const char *carpeta, const char *mes_km)
{
    char ruta[256];
    for (size_t i = 0; i < sizeof(TIPOS) / sizeof(TIPOS[0]); i++) {
        snprintf(ruta, sizeof(ruta), "%s/%ss.csv", carpeta, TIPOS[i]);
        FILE *f = fopen(ruta, "r");
        if (!f) continue;
        gastos_sumar_tipo(g, TIPOS[i], f);
        fclose(f);
    }
    if (mes_km && mes_km[0]) {
        snprintf(ruta, sizeof(ruta), "%s/contadores.csv", carpeta);
        FILE *f = fopen(ruta, "r");
        if (f) {
            gastos_sumar_km(g, mes_km, f);
            fclose(f);
        }
    }
}

esp_err_t handle_api_gastos(httpd_req_t *req)
{
    REQUIRE_AUTH(req);

    gastos_t *g = heap_caps_calloc(1, sizeof(gastos_t), MALLOC_CAP_SPIRAM);
    if (!g) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "sin memoria");
        return ESP_FAIL;
    }
    gastos_init(g);

    if (!camera_sd_bus_lock(5000)) {
        free(g);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "la tarjeta esta ocupada");
        return ESP_FAIL;
    }

    DIR *d = opendir(VIAJES_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            char carpeta[sizeof(VIAJES_DIR) + 256];
            snprintf(carpeta, sizeof(carpeta), VIAJES_DIR "/%s", e->d_name);
            struct stat st;
            if (stat(carpeta, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            /* El mes del viaje, para colgarle los km de contadores.csv: el
             * nombre de la carpeta empieza por AAAA-MM-DD. */
            char mes[8] = {0};
            if (strlen(e->d_name) >= 7) {
                memcpy(mes, e->d_name, 7);
                mes[7] = 0;
            }
            sumar_carpeta(g, carpeta, mes);
        }
        closedir(d);
    } else {
        ESP_LOGW(TAG, "no puedo abrir %s", VIAJES_DIR);
    }
    /* Y lo que no es de ningun viaje (ITV en el taller, bombona fuera): su
     * fecha sale de cada fila, asi que aqui no hay mes de carpeta. */
    sumar_carpeta(g, VEHICULO_DIR, NULL);

    camera_sd_bus_unlock();

    gastos_ordenar(g);

    const size_t cap = 32 * 1024;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) {
        free(g);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "sin memoria");
        return ESP_FAIL;
    }
    size_t p = 0;
    bool ok = anade(buf, cap, &p,
                    "{\"ok\":true,\"varias\":%s,\"moneda\":\"%s\",\"meses\":[",
                    g->varias ? "true" : "false", g->moneda);
    for (int i = 0; i < g->n && ok; i++) {
        const gasto_mes_t *m = &g->meses[i];
        ok = anade(buf, cap, &p,
            "%s{\"m\":\"%s\",\"gasoil_e\":%.2f,\"gasoil_l\":%.2f,\"n_gasoil\":%d,"
            "\"peajes_e\":%.2f,\"n_peajes\":%d,"
            "\"areas_e\":%.2f,\"n_areas\":%d,"
            "\"agua_e\":%.2f,\"n_agua\":%d,"
            "\"gas_e\":%.2f,\"n_gas\":%d,"
            "\"manten_e\":%.2f,\"n_manten\":%d,"
            "\"itv_e\":%.2f,\"n_itv\":%d,"
            "\"km\":%.1f}",
            i ? "," : "", m->mes,
            m->gasoil_e, m->gasoil_l, m->n_gasoil,
            m->peajes_e, m->n_peajes,
            m->areas_e, m->n_areas,
            m->agua_e, m->n_agua,
            m->gas_e, m->n_gas,
            m->manten_e, m->n_manten,
            m->itv_e, m->n_itv,
            m->km);
    }
    if (ok) ok = anade(buf, cap, &p, "]}");

    free(g);
    if (!ok) {
        free(buf);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no cabe el JSON");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(req, buf, p);
    free(buf);
    return e;
}
