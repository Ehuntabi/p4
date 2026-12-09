/* data_bombonas.c — /data/bombonas.csv: el historial de bombonas en un fichero.
 *
 * POR QUE EXISTE (09-dic-2026, lo pidio el dueño): la P4 ya guardaba el
 * historial, pero repartido en dos sitios y sin forma de sacarlo:
 *
 *   - los CAMBIOS de bombona (cuando se pone la nueva) viven en NVS, en el
 *     anillo de bombonas.h. Son los que dan la DURACION: la resta entre dos
 *     cambios seguidos.
 *   - las COMPRAS (cuando se compra) las apunta el cuaderno de la cabina en
 *     /sdcard/vehiculo/bombonas.csv.
 *
 * Aqui se juntan las dos, ordenadas por fecha, en un CSV de columnas fijas:
 *
 *   fecha_hora,tipo,dias,cuantas,moneda,precio
 *   cambio       -> dias = los que duro la bombona que se quito (vacio en la primera)
 *   compra       -> cuantas, moneda y precio; 'dias' vacio
 *
 * Se genera en PSRAM y se manda de una vez: son decenas de lineas, no miles
 * (12 cambios + las compras del fichero, con tope). No toca la NVS mas alla de
 * leerla y coge el cerrojo de la SD igual que el resto de descargas. */

#include "data_bombonas.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "camera.h"          /* camera_sd_bus_lock/unlock */
#include "datalogger.h"      /* datalogger_sd_montada */
#include "data/bombonas.h"
#include "data/bombona_csv.h"
#include "portal/config_server_auth.h"
#include "portal/config_server_internal.h"

static const char *TAG = "data_bombonas";

#define CSV_BOMBONAS "/sdcard/vehiculo/bombonas.csv"
#define COMPRAS_MAX  64            /* tope de compras que se listan */
#define SALIDA_MAX   (16 * 1024)   /* tope del fichero generado */

/* "YYYY-MM-DD HH:MM:SS" en hora local, que es como lo apunta la cabina. */
static void pon_fecha(char *dst, size_t n, uint32_t epoch)
{
    if (n) dst[0] = 0;
    if (epoch < 1000000000u) return;
    time_t t = (time_t)epoch;
    struct tm tm;
    if (!localtime_r(&t, &tm)) return;
    strftime(dst, n, "%Y-%m-%d %H:%M:%S", &tm);
}

/* Lee las compras del CSV del vehiculo. Devuelve cuantas ha metido, o -1 si no
 * se pudo leer porque la tarjeta estaba ocupada (que NO es lo mismo que "no hay
 * compras": servir un historial a medias sin avisar es peor que dar el error).
 * El cerrojo se mantiene durante TODA la lectura: el datalogger y el 1-wire
 * escriben en esa misma tarjeta, y FATFS no aguanta un fopen suelto a mitad. */
static int leer_compras(bombona_compra_t *out, int max)
{
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA || est == DL_SD_FALLOS) return 0;
    if (!camera_sd_bus_lock(3000)) return -1;
    sd_reader_abrir();   /* que "Soltar tarjeta" no la desmonte a mitad */

    int n = 0;
    FILE *f = fopen(CSV_BOMBONAS, "r");
    if (f) {
        char linea[256];
        bombona_csv_cabecera_t cab = { 0 };
        bool hay_cab = false;

        while (n < max && fgets(linea, sizeof linea, f)) {
            if (bombona_csv_cabecera(linea, &cab)) { hay_cab = true; continue; }
            if (!hay_cab) continue;      /* sin cabecera no se adivina */
            bombona_compra_t c;
            if (bombona_csv_fila(linea, &cab, &c)) out[n++] = c;
        }
        fclose(f);
    }

    sd_reader_cerrar();
    camera_sd_bus_unlock();
    return n;
}

static int cmp_compra(const void *a, const void *b)
{
    const bombona_compra_t *x = a, *y = b;
    if (x->epoch < y->epoch) return -1;
    if (x->epoch > y->epoch) return 1;
    return 0;
}

esp_err_t handle_data_bombonas_csv(httpd_req_t *req)
{
    /* Descarga de datos: valen las dos claves (misma regla que el resto). */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);

    char *buf = heap_caps_malloc(SALIDA_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(SALIDA_MAX);
    bombona_compra_t *compras = heap_caps_malloc(sizeof(bombona_compra_t) * COMPRAS_MAX,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!compras) compras = malloc(sizeof(bombona_compra_t) * COMPRAS_MAX);
    if (!buf || !compras) {
        free(buf); free(compras);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "sin memoria");
        return ESP_FAIL;
    }

    bombonas_t b;
    bombonas_get(&b);
    int nc = leer_compras(compras, COMPRAS_MAX);
    if (nc < 0) {
        free(buf); free(compras);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "la tarjeta esta ocupada");
        return ESP_FAIL;
    }
    if (nc > 1) qsort(compras, (size_t)nc, sizeof compras[0], cmp_compra);

    size_t pos = 0;
    int rc = snprintf(buf, SALIDA_MAX, "fecha_hora,tipo,dias,cuantas,moneda,precio\n");
    if (rc > 0) pos = (size_t)rc;

    /* Mezcla por fecha: los dos arrays ya vienen ordenados del mas viejo al mas
     * nuevo (el anillo de NVS y el qsort de arriba). */
    int ic = 0;      /* siguiente cambio */
    int ip = 0;      /* siguiente compra */
    while (pos + 128 < SALIDA_MAX && (ic < b.n || ip < nc)) {
        const bool toca_cambio = (ip >= nc) ||
            (ic < b.n && b.cambios[ic] <= compras[ip].epoch);
        char fecha[24];

        if (toca_cambio) {
            pon_fecha(fecha, sizeof fecha, b.cambios[ic]);
            /* Dias que duro la bombona ANTERIOR (el cambio que se hizo ahora
             * cierra la que estaba puesta). */
            long dias = -1;
            if (ic > 0) dias = (long)((b.cambios[ic] - b.cambios[ic - 1]) / 86400u);
            if (dias >= 0) {
                rc = snprintf(buf + pos, SALIDA_MAX - pos, "%s,cambio,%ld,,\n", fecha, dias);
            } else {
                rc = snprintf(buf + pos, SALIDA_MAX - pos, "%s,cambio,,,\n", fecha);
            }
            ic++;
        } else {
            pon_fecha(fecha, sizeof fecha, compras[ip].epoch);
            rc = snprintf(buf + pos, SALIDA_MAX - pos, "%s,compra,,%u,%s,%.2f\n",
                          fecha, (unsigned)compras[ip].cuantas,
                          compras[ip].moneda[0] ? compras[ip].moneda : "EUR",
                          (double)compras[ip].precio);
            ip++;
        }
        if (rc <= 0) break;
        pos += (size_t)rc;
    }

    httpd_resp_set_type(req, "text/csv");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"bombonas.csv\"");
    esp_err_t r = httpd_resp_send(req, buf, (ssize_t)pos);
    ESP_LOGI(TAG, "bombonas.csv servido: %u cambios, %d compras, %u bytes",
             (unsigned)b.n, nc, (unsigned)pos);
    free(buf);
    free(compras);
    return r;
}
