/* repostajes.c — historico de repostajes en la NVS. Ver repostajes.h.
 *
 * Mismo patron que bombonas.c (compras): la NVS es la fuente que se pinta y la
 * SD se lee UNA vez para importar lo que ya hubiera. Tres cosas que no se
 * pueden perder de vista:
 *   - el cerrojo de la SD (camera_sd_bus_lock) y sd_reader_abrir()/cerrar(),
 *     porque la tarjeta se comparte con la camara y con "Soltar tarjeta";
 *   - la cabecera de cada fichero se busca POR NOMBRE de columna, y puede
 *     cambiar a mitad del fichero (csv_por_tipo reescribe la cabecera si la
 *     cabina manda otros campos), asi que se refresca cuando aparece otra;
 *   - los duplicados: un apunte reintentado puede estar dos veces en la SD (el
 *     propio portal tiene un anillo de dedupe, pero la importacion no se fia).
 *
 * La importacion lee la tarjeta SIN el cerrojo de la lista y luego fusiona:
 * asi un apunte que llega por HTTP mientras se abre el historico no se queda
 * esperando a que termine de recorrer los viajes.
 */
#include "repostajes.h"

#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>
#include <dirent.h>
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "camera.h"          /* camera_sd_bus_lock: la SD se comparte con el GDMA */
#include "datalogger.h"      /* datalogger_sd_estado(): si hay tarjeta que leer */
#include "data/fs_publicar.h"
#include "historicos_sd.h"   /* copia de los historicos en la tarjeta (10-dic-2026) */
#include "historicos_borrados.h"  /* lapidas: un apunte borrado no puede volver */

static const char *TAG = "repostajes";
static const char *NVS_NS  = "repostajes";
static const char *NVS_KEY = "datos";
static const char *NVS_KEY_IMPORT = "importada";

#define CSV_DIR     "/sdcard/vehiculo"
#define CSV_RUTA    CSV_DIR "/repostajes.csv"   /* los sueltos, sin viaje abierto */
#define VIAJES_DIR  "/sdcard/viajes"            /* <fecha>_<destino>/repostajes.csv */

/* La linea mas larga que se espera: fecha + numeros + "calculado" (una frase
 * corta). 512 deja margen para una cabecera con columnas de mas. */
#define LINEA_MAX 512

static repostajes_t s;
static SemaphoreHandle_t s_mtx;
static bool s_importadas;

/* Mismo criterio que bombonas: una fecha por debajo de 2001 es un reloj sin
 * poner en hora, y no sirve para ordenar nada. */
static bool hora_buena(uint32_t epoch) { return epoch >= 1000000000u; }

static esp_err_t guardar_locked(const repostajes_t *r)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    /* Blob y no una clave por repostaje: el guardado es atomico y no se queda
     * a medias con la mitad de las filas nuevas y la mitad viejas. Se guardan
     * SOLO las filas usadas (n primero, luego v[]): el blob crece con el
     * historico y un REPOSTAJES_MAX distinto en el futuro no invalida lo ya
     * guardado. */
    const size_t len = sizeof(r->n) + (size_t)r->n * sizeof(repostaje_t);
    err = nvs_set_blob(h, NVS_KEY, r, len);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGW(TAG, "no se ha guardado: %s", esp_err_to_name(err));
    nvs_close(h);
    return err;
}

/* ¿Es el mismo repostaje? La fecha sola no basta: dos repostajes pueden caer
 * en el mismo segundo si se apuntan seguidos (o si un reintento duplica una
 * fila). Se comparan los numeros con el margen de un float. */
static bool mismo(const repostaje_t *a, const repostaje_t *b)
{
    if (a->epoch != b->epoch || a->km != b->km) return false;
    if (!(a->litros > b->litros - 0.001f && a->litros < b->litros + 0.001f)) return false;
    return a->importe > b->importe - 0.001f && a->importe < b->importe + 0.001f;
}

/* Pone 'r' en su sitio en la lista (del mas nuevo al mas viejo). false si ya
 * estaba o si es mas viejo que el ultimo que cabe (no hay nada que hacer). */
static bool poner_en(repostajes_t *l, repostaje_t r)
{
    if (!hora_buena(r.epoch)) return false;
    if (r.litros < 0.0f)  r.litros = 0.0f;
    if (r.importe < 0.0f) r.importe = 0.0f;

    for (int i = 0; i < l->n; i++) {
        if (mismo(&l->v[i], &r)) return false;
    }
    if (l->n == REPOSTAJES_MAX && r.epoch <= l->v[l->n - 1].epoch) return false;

    int pos = 0;
    while (pos < l->n && l->v[pos].epoch > r.epoch) pos++;
    int fin = l->n;
    if (fin == REPOSTAJES_MAX) fin--;          /* se tira el mas viejo */
    for (int i = fin; i > pos; i--) l->v[i] = l->v[i - 1];
    l->v[pos] = r;
    if (l->n < REPOSTAJES_MAX) l->n++;
    return true;
}

/* Lee un repostajes.csv entero y lo vuelca en 'acc' (que empieza vacio).
 * Devuelve false si hubo un error REAL de tarjeta (errno != ENOENT al abrir, o
 * lectura cortada); un fichero que no existe no es un error (A2-01, auditoria
 * del 07-dic-2026: mismo fallo que en bombonas.c). */
static bool leer_fichero(const char *ruta, repostajes_t *acc)
{
    FILE *f = fopen(ruta, "r");
    if (!f) {
        if (errno == ENOENT) return true;      /* no existe: no es un error */
        ESP_LOGW(TAG, "no puedo abrir %s (%s): la importacion no se da por hecha",
                 ruta, strerror(errno));
        return false;
    }
    char linea[LINEA_MAX];
    repostaje_csv_cabecera_t cab;
    bool hay_cab = false;
    while (fgets(linea, sizeof linea, f)) {
        /* Cabecera: la del principio o una nueva si cambio el formato. Una
         * fila de datos nunca la confunde (busca litros e importe por nombre). */
        if (repostaje_csv_cabecera(linea, &cab)) { hay_cab = true; continue; }
        if (!hay_cab) continue;                /* sin cabecera no se adivina */
        repostaje_t r;
        if (!repostaje_csv_fila(linea, &cab, &r)) continue;
        /* Borrado a mano: no vuelve aunque su fila siga en el CSV (de un viaje,
         * que es lo que esta lectura recorre entera). Ver
         * historicos_borrados.h: el caso es justo una placa con la NVS vacia. */
        if (historicos_borrados_esta(HIST_LAPIDA_REPOSTAJE, r.epoch)) continue;
        poner_en(acc, r);
    }
    bool ok = !ferror(f);
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        ESP_LOGW(TAG, "error leyendo %s: la importacion no se da por hecha", ruta);
    }
    return ok;
}

/* Lee la tarjeta UNA vez para volcar a la NVS los repostajes que solo estaban
 * en los CSV (historial del vehiculo y todos los viajes). Devuelve true solo si
 * TODA la lectura salio bien; si no, lo leido se volca igual pero NO se marca la
 * importacion (A2-01, auditoria del 07-dic-2026). */
static bool importar_de_la_sd(repostajes_t *tmp)
{
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA ||
        est == DL_SD_FALLOS) return false;   /* A2-01: tarjeta que falla, no se marca */
    if (!camera_sd_bus_lock(3000)) {
        ESP_LOGW(TAG, "SD ocupada: no importo los repostajes de la tarjeta");
        return false;
    }
    sd_reader_abrir();   /* que "Soltar tarjeta" no la desmonte a mitad */

    bool ok = leer_fichero(CSV_RUTA, tmp);

    DIR *d = sd_opendir(VIAJES_DIR);
    if (!d) {
        /* "no hay viajes" (ENOENT) no es un error; un fallo de tarjeta SI. */
        if (errno != ENOENT) {
            ESP_LOGW(TAG, "no puedo abrir %s (%s): la importacion no se da por hecha",
                     VIAJES_DIR, strerror(errno));
            ok = false;
        }
    } else {
        struct dirent *e;
        for (;;) {
            errno = 0;
            e = readdir(d);
            const int e_rd = errno;
            if (!e) {
                if (e_rd != 0) {
                    ESP_LOGW(TAG, "error leyendo %s (%s): la importacion no se da por hecha",
                             VIAJES_DIR, strerror(e_rd));
                    ok = false;
                }
                break;
            }
            if (e->d_name[0] == '.') continue;
            char ruta[384];
            snprintf(ruta, sizeof ruta, VIAJES_DIR "/%s/repostajes.csv", e->d_name);
            struct stat st;
            if (stat(ruta, &st) != 0) {
                if (errno != ENOENT) {
                    ESP_LOGW(TAG, "no puedo mirar %s (%s): la importacion no se da por hecha",
                             ruta, strerror(errno));
                    ok = false;
                }
                continue;
            }
            if (S_ISREG(st.st_mode) && !leer_fichero(ruta, tmp)) ok = false;
        }
        sd_closedir(d);
    }

    sd_reader_cerrar();
    camera_sd_bus_unlock();
    return ok;
}

void repostajes_init(void)
{
    /* Un corte entre los dos rename deja el CSV bueno en .bak: se recupera.
     * CON EL CERROJO DEL BUS (arbitraje de la SD del 12-dic-2026): es un
     * stat/rename sobre la tarjeta y el datalogger ya puede estar escribiendo.
     * Se toma aqui, que es lo primero que hace el fichero; el resto de funciones
     * toman el del bus despues de llamar a init. Si esta ocupado no se recupera
     * ahora: el dato bueno sigue en la NVS y el .bak se devuelve al arrancar. */
    if (camera_sd_bus_lock(1000)) {
        fs_publicar_recuperar(CSV_RUTA);
        camera_sd_bus_unlock();
    } else {
        ESP_LOGW(TAG, "SD ocupada: no he mirado si habia un .bak que devolver");
    }
    if (s_mtx == NULL) s_mtx = xSemaphoreCreateMutex();
    memset(&s, 0, sizeof(s));
    s_importadas = false;

    /* blob_ok = la NVS se ha leido bien (o no habia nada). Si el blob existe
     * pero no encaja (formato viejo, REPOSTAJES_MAX distinto), NO se puede dar
     * por importado: se vuelve a leer la tarjeta, que es lo unico que puede
     * recuperar el historico. */
    bool blob_ok = true;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s);
        repostajes_t tmp;
        memset(&tmp, 0, sizeof tmp);
        esp_err_t e = nvs_get_blob(h, NVS_KEY, &tmp, &len);
        if (e == ESP_OK && len >= sizeof(tmp.n) &&
            len == sizeof(tmp.n) + (size_t)tmp.n * sizeof(repostaje_t) &&
            tmp.n >= 0 && tmp.n <= REPOSTAJES_MAX) {
            memcpy(&s, &tmp, sizeof(s));
        } else if (e != ESP_ERR_NVS_NOT_FOUND) {
            blob_ok = false;
            ESP_LOGW(TAG, "la NVS de repostajes no se puede leer (err %s, %u B): "
                          "se reimportara de la tarjeta",
                     esp_err_to_name(e), (unsigned)len);
        }
        uint8_t imp = 0;
        if (blob_ok && nvs_get_u8(h, NVS_KEY_IMPORT, &imp) == ESP_OK && imp) {
            s_importadas = true;
        }
        nvs_close(h);
    }
    if (s.n) ESP_LOGI(TAG, "repostajes guardados en la NVS: %d", (int)s.n);
}

bool repostajes_apuntar(uint32_t epoch, uint32_t km, float litros,
                        float importe, const char *moneda)
{
    if (!hora_buena(epoch)) return true;       /* sin fecha no ordena nada */
    /* Lapida PRIMERO: esta es la puerta comun del apunte, y el portal
     * (config_server_viaje.c) entra por aqui sin pasar por los CSV. Si el
     * repostaje se borro a mano, un reintento del satelite no puede devolverlo
     * a la NVS aunque su id ya no este en el anillo de dedupe. */
    if (historicos_borrados_esta(HIST_LAPIDA_REPOSTAJE, epoch)) return true;
    if (!s_mtx) repostajes_init();

    repostaje_t r;
    memset(&r, 0, sizeof r);
    r.epoch   = epoch;
    r.km      = km > 2000000u ? 0u : km;
    r.litros  = (litros >= 0.0f && litros <= 2000.0f) ? litros : 0.0f;
    r.importe = (importe >= 0.0f && importe <= 100000.0f) ? importe : 0.0f;
    if (moneda) {
        size_t k = 0;
        for (const char *p = moneda; *p && k < sizeof(r.moneda) - 1; p++) {
            char ch = *p;
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9')) r.moneda[k++] = ch;
        }
        r.moneda[k] = 0;
    }
    if (!(r.litros > 0.0f || r.importe > 0.0f || r.km > 0u)) return true;

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    /* Copia y solo se adopta si la NVS acepta el blob (auditoria SD del
     * 20-dic-2026): antes se mutaba s y se ignoraba el error; la pantalla
     * creia el apunte guardado y desaparecia al reiniciar. */
    repostajes_t nuevo = s;
    const bool nuevo_flag = poner_en(&nuevo, r);
    bool guardado_ok = true;
    int en_nvs = s.n;
    if (nuevo_flag) {
        guardado_ok = (guardar_locked(&nuevo) == ESP_OK);
        if (guardado_ok) {
            s = nuevo;
            en_nvs = s.n;
        } else {
            ESP_LOGE(TAG, "no se ha podido guardar el repostaje nuevo en NVS; "
                          "no se adopta en RAM");
        }
    }
    xSemaphoreGive(s_mtx);

    if (nuevo_flag && guardado_ok) {
        ESP_LOGI(TAG, "repostaje guardado en NVS: %lu km, %.2f L, %.2f %s (%d en total)",
                 (unsigned long)r.km, (double)r.litros, (double)r.importe,
                 r.moneda, en_nvs);
        /* Copia en la tarjeta (bandera + tarea "hist_sd"): es lo que permite
         * llevarse el historico a otra placa cambiando la SD. */
        historicos_sd_pedir_exportar();
    }
    return guardado_ok;
}

/* Quita del CSV del vehiculo la fila de ese repostaje, si esta. Se reescribe en
 * un .tmp y se renombra: un corte a medias deja el fichero bueno. Sin esto, una
 * NVS vacia reimportaria el apunte borrado desde la tarjeta. */
static void csv_quitar_fila(uint32_t epoch)
{
    char fecha[24];
    time_t t = (time_t)epoch;
    struct tm tm_l;
    if (!localtime_r(&t, &tm_l)) return;
    if (!strftime(fecha, sizeof fecha, "%Y-%m-%d %H:%M:%S", &tm_l)) return;

    if (!camera_sd_bus_lock(3000)) return;
    FILE *in = fopen(CSV_RUTA, "r");
    if (!in) { camera_sd_bus_unlock(); return; }
    FILE *out = fopen(CSV_RUTA ".tmp", "w");
    if (!out) { fclose(in); camera_sd_bus_unlock(); return; }

    char linea[LINEA_MAX];
    bool quitada = false;
    while (fgets(linea, sizeof linea, in)) {
        /* La fila empieza por la misma fecha (el CSV la lleva en local). */
        if (!quitada && strncmp(linea, fecha, strlen(fecha)) == 0) {
            quitada = true;
            continue;
        }
        fputs(linea, out);
    }
    /* Un error de lectura a mitad publicaba el prefijo como CSV completo y
     * perdia las filas restantes (auditoria SD del 20-dic-2026, I2). */
    bool lectura_ok = !ferror(in);
    if (fclose(in) != 0) lectura_ok = false;
    bool ok = lectura_ok && (fflush(out) == 0);
    if (fclose(out) != 0) ok = false;
    if (!lectura_ok) ESP_LOGE(TAG, "error leyendo %s; no publico el borrado", CSV_RUTA);
    if (ok && quitada) {
        /* OJO: rename() NO pisa el destino en FatFs. Sin fs_publicar_tmp() el
         * CSV se quedaba con la fila y no habia ni un aviso (11-dic-2026). */
        const fs_pub_resultado_t pub = fs_publicar_tmp(CSV_RUTA ".tmp", CSV_RUTA);
        ok = (pub == FS_PUB_OK);
        if (!ok) ESP_LOGE(TAG, "no he podido publicar %s: %s", CSV_RUTA, fs_publicar_texto(pub));
    } else {
        remove(CSV_RUTA ".tmp");     /* no habia fila o fallo: no se toca nada */
    }
    camera_sd_bus_unlock();
    if (quitada && ok) ESP_LOGW(TAG, "fila %s quitada de %s", fecha, CSV_RUTA);
    else if (quitada) ESP_LOGE(TAG, "la fila %s NO se ha podido quitar de %s", fecha, CSV_RUTA);
}

bool repostajes_borrar(uint32_t epoch)
{
    if (!s_mtx) repostajes_init();

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool quitado = false;
    /* Copia y solo se adopta si la NVS la acepta (arbitraje del 14-dic-2026,
     * mismo arreglo que bombonas): antes se mutaba s y se ignoraba el error de
     * nvs_set_blob; se devolvia true aunque la NVS siguiera con la fila. */
    repostajes_t nuevo = s;
    for (int i = 0; i < s.n; i++) {
        if (nuevo.v[i].epoch != epoch) continue;
        for (int k = i; k + 1 < nuevo.n; k++) nuevo.v[k] = nuevo.v[k + 1];
        nuevo.n--;
        if (guardar_locked(&nuevo) == ESP_OK) {
            s = nuevo;
            quitado = true;
        }
        break;
    }
    const int quedan = s.n;
    xSemaphoreGive(s_mtx);

    if (quitado) {
        /* La LAPIDA va la primera: si el apunte sigue en el CSV de un viaje (que
         * no se toca aqui), sin esto volveria en cuanto la NVS se quede vacia o
         * la tarjeta cambie de placa. */
        historicos_borrados_anotar(HIST_LAPIDA_REPOSTAJE, epoch);
        csv_quitar_fila(epoch);      /* y su fila del CSV, si la hubiera */
        ESP_LOGW(TAG, "repostaje borrado del historico: epoch %lu (quedan %d)",
                 (unsigned long)epoch, quedan);
        /* Y que desaparezca del JSON de la tarjeta (si no, al cambiar de placa
         * resucitaria). */
        historicos_sd_pedir_exportar();
    }
    return quitado;
}

void repostajes_copia(repostajes_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!s_mtx) repostajes_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s;
    xSemaphoreGive(s_mtx);
}

bool repostajes_tiene(uint32_t epoch)
{
    if (!s_mtx) repostajes_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool esta = false;
    for (int i = 0; i < s.n && !esta; i++) {
        if (s.v[i].epoch == epoch) esta = true;
    }
    xSemaphoreGive(s_mtx);
    return esta;
}

void repostajes_cargar(repostajes_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!s_mtx) repostajes_init();

    /* SI LA NVS ESTA VACIA SE MIRA LA TARJETA AUNQUE LA IMPORTACION YA ESTE
     * MARCADA (10-dic-2026): el duenno vio que el repostaje del 06-12 no salia.
     * La importacion se hace UNA vez y aquella vez ese viaje no estaba en la
     * tarjeta de esta placa, asi que su apunte no entro nunca. Mientras no haya
     * nada que borrar, volver a leer es inofensivo (poner_en filtra duplicados);
     * en cuanto haya repostajes guardados no se toca. Mismo criterio que las
     * compras de bombona. */
    if (s.n == 0) s_importadas = false;

    bool sd_ok = true;
    bool guardado_ok = true;
    if (!s_importadas) {
        repostajes_t tmp;
        memset(&tmp, 0, sizeof tmp);
        sd_ok = importar_de_la_sd(&tmp);

        xSemaphoreTake(s_mtx, portMAX_DELAY);
        /* Copia y solo se adopta si la NVS la acepta (auditoria SD del
         * 20-dic-2026): antes se mutaba s y se ignoraba el error de
         * guardar_locked(). */
        repostajes_t nuevo = s;
        bool nuevas = false;
        for (int i = 0; i < tmp.n; i++) {
            if (poner_en(&nuevo, tmp.v[i])) nuevas = true;
        }
        if (nuevas) {
            guardado_ok = (guardar_locked(&nuevo) == ESP_OK);
            if (guardado_ok) s = nuevo;
            else ESP_LOGW(TAG, "no se ha podido guardar la importacion de repostajes "
                               "en NVS; no se adopta y se reintentara");
        }
        int en_nvs = s.n;
        if (sd_ok && guardado_ok) {
            /* Se marca tambien si no habia nada: si no, cada apertura de la
             * pantalla volveria a recorrer los viajes de la tarjeta. */
            nvs_handle_t h;
            if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
                if (nvs_set_u8(h, NVS_KEY_IMPORT, 1) == ESP_OK) nvs_commit(h);
                nvs_close(h);
            }
            s_importadas = true;
        }
        xSemaphoreGive(s_mtx);

        if (sd_ok && guardado_ok) ESP_LOGI(TAG, "repostajes importados de la tarjeta: %d leidos, %d en la NVS",
                            tmp.n, en_nvs);
        else if (!guardado_ok) ESP_LOGW(TAG, "importacion de repostajes NO marcada: "
                                           "la NVS no la pudo guardar (%d leidos, %d en la NVS); se reintenta",
                                           tmp.n, en_nvs);
        else ESP_LOGW(TAG, "importacion de repostajes NO marcada: la tarjeta no se ha "
                           "podido leer entera (%d leidos, %d en la NVS); se reintenta",
                      tmp.n, en_nvs);
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    out->n = s.n;
    if (s.n > 0) memcpy(out->v, s.v, sizeof(repostaje_t) * (size_t)s.n);
    xSemaphoreGive(s_mtx);
    /* false: no se pudo hacer la importacion inicial (lectura de SD o guardado
     * en NVS); la UI debe avisar de que el historico puede estar incompleto. */
    out->sd_ok = sd_ok && guardado_ok;
}
