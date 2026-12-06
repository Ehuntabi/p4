#include "bombonas.h"

#include <string.h>
#include <time.h>
#include <stdio.h>
#include <sys/stat.h>
#include <dirent.h>
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "camera.h"          /* camera_sd_bus_lock: la SD se comparte con el GDMA */
#include "datalogger.h"      /* datalogger_sd_estado(): si hay tarjeta que leer */

static const char *TAG = "bombonas";
static const char *NVS_NS  = "bombonas";
static const char *NVS_KEY = "cambios";

/* El log en la tarjeta va con el resto de cosas del VEHICULO (no de un viaje):
 * una bombona no pertenece a ningun viaje concreto.
 *
 * OJO CON EL NOMBRE (06-dic-2026): el portal escribe las COMPRAS que manda la
 * cabina en /sdcard/vehiculo/bombonas.csv (el nombre sale de <tipo>s.csv). El
 * diario de CAMBIOS se llamaba igual y compartia fichero, con otra cabecera:
 * si en la misma tarjeta habia una compra sin viaje y luego un cambio, las
 * filas quedaban mezcladas y una fila de cambio podia leerse como una compra
 * (62 "bombonas" en vez de 62 dias). Desde hoy los cambios van a
 * bombonas_cambios.csv. La verdad de los cambios sigue en la NVS; este CSV es
 * solo para llevarselo al ordenador. El lector de compras descarta la cabecera
 * vieja, por si la tarjeta trae el fichero mezclado. */
#define CSV_DIR     "/sdcard/vehiculo"
#define CSV_RUTA    CSV_DIR "/bombonas.csv"          /* compras (lo escribe el portal) */
#define CSV_CAMBIOS CSV_DIR "/bombonas_cambios.csv"  /* cambios (los escribe Ajustes) */
#define VIAJES_DIR  "/sdcard/viajes"                 /* <fecha>_<destino>/bombonas.csv */

static bombonas_t s;
static SemaphoreHandle_t s_mtx;

/* El reloj vale a partir de 2001; por debajo de eso aun no se ha puesto en hora. */
static bool hora_buena(time_t t) { return t >= 1000000000L; }

static void guardar_nvs_locked(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    /* Blob y no una clave por cambio: asi el guardado es atomico y no puede
     * quedarse a medias con la mitad de las fechas nuevas y la mitad viejas. */
    esp_err_t err = nvs_set_blob(h, NVS_KEY, &s, sizeof(s));
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGW(TAG, "no se ha guardado: %s", esp_err_to_name(err));
    nvs_close(h);
}

void bombonas_init(void)
{
    if (s_mtx == NULL) s_mtx = xSemaphoreCreateMutex();
    memset(&s, 0, sizeof(s));

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s);
        bombonas_t tmp;
        if (nvs_get_blob(h, NVS_KEY, &tmp, &len) == ESP_OK && len == sizeof(tmp)) {
            /* Se valida antes de fiarse: un blob de un firmware viejo o a medio
             * escribir con n fuera de rango recorreria el array por fuera. */
            if (tmp.n <= BOMBONAS_MAX) s = tmp;
            else ESP_LOGW(TAG, "registro descartado, n=%u fuera de rango", tmp.n);
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "cambios de bombona guardados: %u", s.n);
}

bool bombonas_cambio(void)
{
    if (!s_mtx) bombonas_init();
    time_t ahora = time(NULL);
    if (!hora_buena(ahora)) {
        /* Sin fecha de verdad no se apunta NADA. Guardar un cero o el uptime
         * daria una duracion inventada, y peor: creible. */
        ESP_LOGW(TAG, "el reloj no esta en hora, no apunto el cambio");
        return false;
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s.n == BOMBONAS_MAX) {
        /* Lleno: se va la mas antigua. Se pierde historia vieja, no la reciente. */
        memmove(&s.cambios[0], &s.cambios[1], sizeof(s.cambios[0]) * (BOMBONAS_MAX - 1));
        s.n--;
    }
    s.cambios[s.n++] = (uint32_t)ahora;
    guardar_nvs_locked();
    xSemaphoreGive(s_mtx);

    /* Copia en la tarjeta, para poder llevarselo al ordenador. Es un extra: si
     * la SD esta ocupada o llena NO se deshace el apunte, que ya esta a salvo
     * en la NVS. */
    if (camera_sd_bus_lock(1000)) {
        struct stat st;
        mkdir(CSV_DIR, 0777);
        bool nuevo = !(stat(CSV_CAMBIOS, &st) == 0 && st.st_size > 0);
        FILE *f = fopen(CSV_CAMBIOS, "a");
        if (f) {
            if (nuevo) fprintf(f, "fecha_hora,dias_de_la_anterior\n");
            struct tm tm_l;
            localtime_r(&ahora, &tm_l);
            char cuando[20];
            strftime(cuando, sizeof(cuando), "%Y-%m-%d %H:%M:%S", &tm_l);
            /* La duracion que se apunta es la de la bombona que ACABA de
             * terminar, no la de la que se pone: esa aun no ha durado nada. */
            if (s.n >= 2) {
                double d = (double)(s.cambios[s.n - 1] - s.cambios[s.n - 2]) / 86400.0;
                fprintf(f, "%s,%.1f\n", cuando, d);
            } else {
                fprintf(f, "%s,\n", cuando);
            }
            fclose(f);
        }
        camera_sd_bus_unlock();
    }

    ESP_LOGI(TAG, "cambio de bombona apuntado (van %u)", s.n);
    return true;
}

bool bombonas_deshacer(void)
{
    if (!s_mtx) bombonas_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool ok = (s.n > 0);
    if (ok) {
        s.n--;
        s.cambios[s.n] = 0;
        guardar_nvs_locked();
    }
    xSemaphoreGive(s_mtx);
    /* A proposito NO se toca el csv de la tarjeta: es un diario de lo que se
     * pulso, y reescribirlo para borrar una linea es mas peligroso que dejar
     * una linea de mas. La estadistica sale de la NVS. */
    if (ok) ESP_LOGI(TAG, "deshecho el ultimo cambio (quedan %u)", s.n);
    return ok;
}

void bombonas_get(bombonas_t *out)
{
    if (!out) return;
    if (!s_mtx) bombonas_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s;
    xSemaphoreGive(s_mtx);
}

int bombonas_dias_actual(void)
{
    bombonas_t b;
    bombonas_get(&b);
    if (b.n == 0) return -1;
    time_t ahora = time(NULL);
    if (!hora_buena(ahora)) return -1;
    if ((uint32_t)ahora < b.cambios[b.n - 1]) return -1;   /* reloj movido hacia atras */
    return (int)(((uint32_t)ahora - b.cambios[b.n - 1]) / 86400);
}

bool bombonas_pasada(void)
{
    float media = bombonas_media_dias();
    int dias = bombonas_dias_actual();
    if (media <= 0.0f || dias < 0) return false;   /* sin base para decir nada */
    return (float)dias > media;
}

float bombonas_media_dias(void)
{
    bombonas_t b;
    bombonas_get(&b);
    if (b.n < 2) return -1.0f;   /* con un solo cambio no ha terminado ninguna */
    double suma = 0.0;
    int cuenta = 0;
    for (int i = 1; i < b.n; i++) {
        if (b.cambios[i] <= b.cambios[i - 1]) continue;   /* dato raro, fuera */
        suma += (double)(b.cambios[i] - b.cambios[i - 1]) / 86400.0;
        cuenta++;
    }
    if (cuenta == 0) return -1.0f;
    return (float)(suma / cuenta);
}

/* ── Historial de COMPRAS (lectura de los CSV de la SD) ─────────────────────
 * Las compras NO se guardan en la NVS: ya las tiene la tarjeta, una por viaje
 * mas la red de seguridad de /sdcard/vehiculo. Duplicarlas aqui seria tener
 * dos verdades que se pueden desincronizar (y la NVS es chica). Se leen cada
 * vez que se abre el historico; son ficheros de unas pocas lineas. */

/* Pone una compra en el array ordenado, de la mas nueva a la mas vieja. Si ya
 * estan las MAX, solo entra si es mas nueva que la ultima (la mas vieja
 * guardada). 'total' cuenta todas, quepan o no. */
static void compra_poner(bombonas_compras_t *o, const bombona_compra_t *c)
{
    o->total++;
    int pos;
    if (o->n < BOMBONAS_COMPRAS_MAX)        pos = o->n++;
    else if (c->epoch > o->v[o->n - 1].epoch) pos = o->n - 1;
    else return;
    o->v[pos] = *c;
    while (pos > 0 && o->v[pos].epoch > o->v[pos - 1].epoch) {
        bombona_compra_t t = o->v[pos];
        o->v[pos]     = o->v[pos - 1];
        o->v[pos - 1] = t;
        pos--;
    }
}

/* Lee un bombonas.csv y añade sus compras. Devuelve las filas validas.
 *
 * Tope de 400 lineas por fichero: un viaje normal tiene una o dos compras, y
 * con este tope un fichero corrupto (o el CSV de cambios, que puede ser mas
 * largo) no nos deja leyendo la tarjeta sin fin. El CSV de cambios se
 * descarta por la CABECERA (bombona_csv_cabecera), no por el nombre. */
static int compras_de_csv(const char *ruta, bombonas_compras_t *o)
{
    FILE *f = fopen(ruta, "r");
    if (!f) return 0;   /* no hay compras en esa carpeta: no es un error */

    char linea[256];
    bombona_csv_cabecera_t cab;
    bool hay_cab = false;
    int leidas = 0, nlineas = 0;

    while (fgets(linea, sizeof linea, f) && nlineas++ < 400) {
        /* Cabecera al principio o en medio (csv_por_tipo la reescribe si la
         * cabina cambia los campos): se vuelve a leer y se sigue. */
        if (!strncmp(linea, "fecha_hora", 10)) {
            hay_cab = bombona_csv_cabecera(linea, &cab);
            continue;
        }
        if (!hay_cab) continue;
        bombona_compra_t c;
        if (bombona_csv_fila(linea, &cab, &c)) {
            compra_poner(o, &c);
            leidas++;
        }
    }
    fclose(f);
    return leidas;
}

void bombonas_compras_cargar(bombonas_compras_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);

    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA) {
        out->sd_ok = false;   /* sin tarjeta: la pantalla solo enseña cambios */
        return;
    }
    if (!camera_sd_bus_lock(3000)) {
        /* La camara esta usando el bus: mejor decir que falta que enseñar un
         * historico a medias como si fuera todo. */
        out->sd_ok = false;
        ESP_LOGW(TAG, "SD ocupada: no leo el historico de compras");
        return;
    }
    sd_reader_abrir();   /* que "Soltar tarjeta" no la desmonte a mitad */

    out->sd_ok = true;
    compras_de_csv(CSV_RUTA, out);

    DIR *d = opendir(VIAJES_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char ruta[320];
            snprintf(ruta, sizeof ruta, VIAJES_DIR "/%s/bombonas.csv", e->d_name);
            struct stat st;
            if (stat(ruta, &st) == 0 && S_ISREG(st.st_mode)) {
                compras_de_csv(ruta, out);
            }
        }
        closedir(d);
    }

    sd_reader_cerrar();
    camera_sd_bus_unlock();

    ESP_LOGI(TAG, "compras de bombona en la SD: %d (se guardan las %d mas nuevas)",
             out->total, out->n);
}
