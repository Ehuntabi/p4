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
#include <errno.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "camera.h"          /* camera_sd_bus_lock/unlock */
#include "datalogger.h"      /* datalogger_sd_montada */
#include "data/bombonas.h"
#include "data/bombonas_export.h"   /* la mezcla y el formato, probados en host */
#include "data/bombona_csv.h"
#include "portal/config_server_auth.h"
#include "portal/config_server_internal.h"

static const char *TAG = "data_bombonas";

#define CSV_BOMBONAS "/sdcard/vehiculo/bombonas.csv"
#define COMPRAS_MAX  64            /* tope de compras que se listan */
#define SALIDA_MAX   (16 * 1024)   /* tope del fichero generado */

/* Lee las compras del CSV del vehiculo. Devuelve cuantas ha metido, o -1 si no
 * se pudo leer porque la tarjeta estaba ocupada (que NO es lo mismo que "no hay
 * compras": servir un historial a medias sin avisar es peor que dar el error).
 * El cerrojo se mantiene durante TODA la lectura: el datalogger y el 1-wire
 * escriben en esa misma tarjeta, y FATFS no aguanta un fopen suelto a mitad. */
static int leer_compras(bombona_compra_t *out, int max)
{
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA) return 0;
    /* CON LA TARJETA EN FALLOS NO SE SIRVE UN HISTORIAL A MEDIAS: se contesta
     * 500, que es lo que dice el comentario de arriba (arbitraje del 11-dic). */
    if (est == DL_SD_FALLOS) return -1;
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
        /* Tope de 64 compras (I10, auditoria 20-dic-2026): si hay mas, decirlo
         * en el log; antes se cortaba en silencio. */
        bool truncado = false;
        if (n >= max) {
            while (fgets(linea, sizeof linea, f)) {
                bombona_compra_t c;
                if (bombona_csv_fila(linea, &cab, &c)) { truncado = true; break; }
            }
            if (truncado)
                ESP_LOGW(TAG, "hay mas de %d compras en %s: el CSV se corta ahi",
                         max, CSV_BOMBONAS);
        }
        /* Una lectura cortada por error de SD no es "estas son todas las
         * compras": se devuelve -1 y el endpoint contesta 500 (#11 de la
         * auditoria SD del 12-dic-2026). */
        bool io_err = (ferror(f) != 0);
        if (fclose(f) != 0) io_err = true;
        if (io_err) {
            sd_reader_cerrar();
            camera_sd_bus_unlock();
            return -1;
        }
    } else if (errno != ENOENT) {
        sd_reader_cerrar();
        camera_sd_bus_unlock();
        return -1;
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
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "la tarjeta esta ocupada o ha fallado la lectura");
        return ESP_FAIL;
    }
    if (nc > 1) qsort(compras, (size_t)nc, sizeof compras[0], cmp_compra);

    /* Y las compras que SOLO estan en la NVS (11-dic-2026): con la tarjeta caida
     * el apunte a mano se guarda en la placa pero su fila no llega al CSV, y
     * este fichero salia sin ella. La NVS es la fuente de verdad: se añaden las
     * que no esten ya (por epoch), sin duplicar. */
    {
        bombonas_compras_t nvs;
        bombonas_compras_copia(&nvs);
        for (int i = 0; i < nvs.n && nc < COMPRAS_MAX; i++) {
            const bombona_compra_t *c = &nvs.v[i];
            bool ya = false;
            for (int k = 0; k < nc && !ya; k++) if (compras[k].epoch == c->epoch) ya = true;
            if (!ya) {
                compras[nc++] = *c;
                ESP_LOGI(TAG, "compra solo en la NVS: epoch %lu", (unsigned long)c->epoch);
            }
        }
        if (nc > 1) qsort(compras, (size_t)nc, sizeof compras[0], cmp_compra);
    }

    /* La mezcla por fecha y el formato viven en un modulo puro (probado en
     * host). Aqui solo queda lo que necesita la placa: la NVS, la tarjeta y el
     * httpd. Con 12 cambios y 64 compras no llega ni al tope, pero si llegara
     * el CSV se corta por filas enteras y se dice en el log. */
    bool cortado = false;
    size_t pos = bombonas_export_csv(&b, compras, nc, buf, SALIDA_MAX, &cortado);
    if (cortado) {
        ESP_LOGW(TAG, "el CSV de bombonas no cabe en %d bytes: se corta por filas",
                 SALIDA_MAX);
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
