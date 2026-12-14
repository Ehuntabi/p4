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
 * pequeños y solo se pide cuando el usuario abre la pestaña de gastos.
 * Corre en el httpd PESADO (8081, ver config_server.c). */
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include "camera.h"                    /* camera_sd_bus_lock/unlock */
#include "datalogger.h"                /* datalogger_sd_estado: no dar total parcial */
#include "config_server_gastos.h"
#include "config_server_internal.h"    /* REQUIRE_AUTH, VEHICULO_DIR */
#include "data/gastos_logica.h"
#include "data/bombona_csv.h"          /* apunte_csv_hora: fecha del CSV -> epoch */
#include "data/bombonas.h"             /* las compras que solo estan en la NVS */
#include "data/repostajes.h"           /* los repostajes que solo estan en la NVS */

static const char *TAG = "gastos";

/* Epochs de las filas que YA se han sumado de los CSV (repostajes y compras).
 * Sirve para no contar dos veces lo que ademas esta en la NVS. Es de fichero
 * porque lo llena sumar_carpeta() al vuelo y se consulta al final; el handler
 * corre en la unica tarea del httpd ligero, asi que no hay dos a la vez (se
 * reinicia al empezar cada peticion). */
static uint32_t s_vistos[GASTOS_MAX_EPOCHS];
static int      s_nvistos;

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

/* Suma las hojas de una carpeta (un viaje o el historial del vehiculo).
 * Devuelve false si alguna lectura fallo a medias (ferror, fopen que no sea
 * ENOENT, fclose): el handler contesta 500 en vez de dar un total parcial como
 * bueno (#11 de la auditoria SD del 12-dic-2026). */
static bool sumar_carpeta(gastos_t *g, const char *carpeta, const char *mes_km)
{
    bool ok = true;
    char ruta[256];
    for (size_t i = 0; i < sizeof(TIPOS) / sizeof(TIPOS[0]); i++) {
        snprintf(ruta, sizeof(ruta), "%s/%ss.csv", carpeta, TIPOS[i]);
        FILE *f = fopen(ruta, "r");
        if (!f) {
            if (errno != ENOENT) {
                ESP_LOGW(TAG, "no puedo abrir %s: %s", ruta, strerror(errno));
                ok = false;
            }
            continue;
        }
        gastos_sumar_tipo(g, TIPOS[i], f);
        /* Y de paso, los epochs de repostajes y compras: al final se suman los
         * de la NVS que no esten aqui (los apuntados con la tarjeta caida). */
        if (!strcmp(TIPOS[i], "repostaje") || !strcmp(TIPOS[i], "bombona")) {
            rewind(f);
            char linea[512];
            bool primera = true;
            while (fgets(linea, sizeof linea, f)) {
                if (primera) { primera = false; continue; }   /* la cabecera */
                char fecha[24];
                size_t k = 0;
                while (linea[k] && linea[k] != ',' && linea[k] != '\n' &&
                       linea[k] != '\r' && k + 1 < sizeof fecha) {
                    fecha[k] = linea[k];
                    k++;
                }
                fecha[k] = 0;
                uint32_t ep = 0;
                if (apunte_csv_hora(fecha, &ep))
                    gastos_epoch_visto(s_vistos, &s_nvistos, GASTOS_MAX_EPOCHS, ep);
            }
        }
        if (ferror(f)) {
            ESP_LOGW(TAG, "lectura incompleta de %s", ruta);
            ok = false;
        }
        if (fclose(f) != 0) {
            ESP_LOGW(TAG, "cierre fallido de %s", ruta);
            ok = false;
        }
    }
    if (mes_km && mes_km[0]) {
        snprintf(ruta, sizeof(ruta), "%s/contadores.csv", carpeta);
        FILE *f = fopen(ruta, "r");
        if (f) {
            gastos_sumar_km(g, mes_km, f);
            if (ferror(f)) {
                ESP_LOGW(TAG, "lectura incompleta de %s", ruta);
                ok = false;
            }
            if (fclose(f) != 0) ok = false;
        } else if (errno != ENOENT) {
            ESP_LOGW(TAG, "no puedo abrir %s: %s", ruta, strerror(errno));
            ok = false;
        }
    }
    return ok;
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
    s_nvistos = 0;   /* los CSV que se van a sumar en esta peticion */

    /* Sin tarjeta util NO se contesta 200 con lo que solo esta en NVS: los CSV
     * de los viajes viven en la SD y el total pareceria completo sin serlo
     * (auditoria SD del 12-dic-2026, #10). 503 y que la app lo diga. */
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA || est == DL_SD_FALLOS) {
        free(g);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "tarjeta SD no disponible");
        return ESP_FAIL;
    }

    if (!camera_sd_bus_lock(5000)) {
        free(g);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "la tarjeta esta ocupada");
        return ESP_FAIL;
    }

    bool sd_ok = true;
    DIR *d = opendir(VIAJES_DIR);
    if (d) {
        /* errno se limpia JUSTO antes de cada readdir: si se dejara el de
         * stat() o el de un fopen de dentro del bucle, al llegar al final
         * (readdir devuelve NULL sin tocar errno) pareceria un error de
         * readdir y se contestaria un 500 falso (arbitraje del 14-dic). */
        for (;;) {
            errno = 0;
            struct dirent *e = readdir(d);
            if (!e) {
                if (errno != 0) {
                    sd_ok = false;
                    ESP_LOGW(TAG, "readdir de %s fallo: %s", VIAJES_DIR, strerror(errno));
                }
                break;
            }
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
            if (!sumar_carpeta(g, carpeta, mes)) sd_ok = false;
        }
        if (closedir(d) != 0) sd_ok = false;
    } else {
        if (errno != ENOENT) sd_ok = false;
        ESP_LOGW(TAG, "no puedo abrir %s: %s", VIAJES_DIR, strerror(errno));
    }
    /* Y lo que no es de ningun viaje (ITV en el taller, bombona fuera): su
     * fecha sale de cada fila, asi que aqui no hay mes de carpeta. */
    if (!sumar_carpeta(g, VEHICULO_DIR, NULL)) sd_ok = false;

    camera_sd_bus_unlock();

    if (!sd_ok) {
        free(g);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "no he podido leer la tarjeta completa");
        return ESP_FAIL;
    }

    /* ── LO QUE SOLO ESTA EN LA NVS (11-dic-2026) ─────────────────────────────
     *
     * Con la tarjeta caida, un apunte a mano se guarda en la NVS pero su fila no
     * llega al CSV, que es lo que suma esta funcion: el importe desaparecia del
     * total. La NVS es la fuente de verdad, asi que se suman aqui los que no
     * estaban en ningun CSV. No se escribe nada en la tarjeta ni se duplica:
     * solo se cuenta lo que faltaba. */
    {
        char mes[8];
        repostajes_t rep;
        repostajes_copia(&rep);
        for (int i = 0; i < rep.n; i++) {
            const repostaje_t *r = &rep.v[i];
            if (gastos_epoch_esta(s_vistos, s_nvistos, r->epoch)) continue;
            struct tm tm_l;
            const time_t t = (time_t)r->epoch;
            if (!localtime_r(&t, &tm_l)) continue;
            if (strftime(mes, sizeof mes, "%Y-%m", &tm_l) == 0) continue;
            gastos_add_repostaje(g, mes, (double)r->importe, (double)r->litros,
                                 r->moneda);
            ESP_LOGI(TAG, "repostaje solo en la NVS: %s  %.2f %s", mes,
                     (double)r->importe, r->moneda);
        }

        bombonas_compras_t compras;
        bombonas_compras_copia(&compras);
        for (int i = 0; i < compras.n; i++) {
            const bombona_compra_t *c = &compras.v[i];
            if (gastos_epoch_esta(s_vistos, s_nvistos, c->epoch)) continue;
            struct tm tm_l;
            const time_t t = (time_t)c->epoch;
            if (!localtime_r(&t, &tm_l)) continue;
            if (strftime(mes, sizeof mes, "%Y-%m", &tm_l) == 0) continue;
            gastos_add_bombona(g, mes, (double)c->precio, c->moneda);
            ESP_LOGI(TAG, "compra de bombona solo en la NVS: %s  %.2f %s", mes,
                     (double)c->precio, c->moneda);
        }
    }

    gastos_ordenar(g);

    /* 96 KB y no 32 (auditoria de memoria del 10-dic-2026): GASTOS_MAX_MESES
     * son 240 meses y cada mes ocupa ~250 B en el JSON (~60 KB). Con 32 KB el
     * endpoint devolvia 500 "no cabe el JSON" a partir de ~120 meses. Va en
     * PSRAM, donde sobra. */
    const size_t cap = 96 * 1024;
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
