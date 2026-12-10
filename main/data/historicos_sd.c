/* historicos_sd.c — copia de los tres historicos en la tarjeta, para poder
 * llevarlos de una placa a otra cambiando la SD. Ver historicos_sd.h.
 *
 * Mismo patron que los lectores de repostajes.c y bombonas.c: el cerrojo del
 * bus SD (camera_sd_bus_lock) alrededor de TODO el uso del FILE*, y escritura
 * atomica a .tmp + rename() (como csv_quitar_fila), que es lo que deja el
 * fichero bueno si se corta la corriente a mitad.
 *
 * TRES DECISIONES QUE NO SON OBVIAS:
 *
 * 1) La exportacion automatica va por una TAREA PROPIA ("hist_sd") y no por una
 *    llamada directa desde quien apunta ni por un esp_timer de 5 s:
 *      - quien apunta o borra puede ser la tarea del httpd LIGERO (un apunte
 *        que manda la cabina) o la de LVGL (un boton de Ajustes). Ahora mismo
 *        el fichero se escribe en cuanto la tarea puede, sin congelar ni el
 *        portal ni la pantalla, y sin que la SD ocupada (una descarga .tar, una
 *        foto) se convierta en un tirón visible;
 *      - ademas, los lectores de la NVS que hacen falta para escribir el JSON
 *        (repostajes_cargar / bombonas_compras_cargar) pueden acabar en la
 *        importacion UNICA de los CSV de la tarjeta (recorrer /sdcard/viajes),
 *        que es cara y quiere pila: la tarea se crea con 8192 B, como las
 *        tareas "rephist"/"bombhist" que ya hacen esa misma lectura;
 *      - y no el callback del esp_timer (5 s), porque la tarea del esp_timer
 *        son 3584 B (sdkconfig) y ahi dentro acaba entrando FatFs/stdio y, la
 *        primera vez, ese recorrido de los viajes. Un desbordamiento de pila
 *        ahi seria un reinicio sin aviso.
 *    La tarea duerme hasta que se le avisa (xTaskNotifyGive) o 5 s, y si la
 *    escritura fallo la bandera sigue puesta y se reintenta: no se pierde un
 *    cambio por una tarjeta ocupada.
 *
 * 2) La bandera "hay cambios" se apaga ANTES de leer la NVS, no al terminar la
 *    escritura. Si un apunte entra mientras se esta haciendo la foto, su
 *    historicos_sd_pedir_exportar() la vuelve a poner y se exporta otra vez;
 *    asi no se queda fuera del fichero ninguno de los que lleguen a mitad.
 *
 * 3) Al importar se compara por EPOCH + TIPO, que es la clave que pidio el
 *    duenno. Las funciones de apuntar ya deduplican por su cuenta (y por eso
 *    un doble import no duplica nada), pero con la foto previa se puede decir
 *    cuantas faltaban de verdad y no reescribir la NVS por nada.
 */
#include "historicos_sd.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "camera.h"          /* camera_sd_bus_lock: la SD se comparte con el GDMA */
#include "cJSON.h"
#include "datalogger.h"      /* datalogger_sd_estado(): si hay tarjeta que leer */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "bombonas.h"
#include "repostajes.h"

static const char *TAG = "historicos_sd";

/* Los mismos caminos que usan repostajes.c y bombonas.c. */
#define HIST_DIR      "/sdcard/vehiculo"
#define HIST_RUTA     HIST_DIR "/historicos.json"
#define HIST_RUTA_TMP HIST_RUTA ".tmp"

/* Version del formato. Si un dia cambia la forma del JSON se sube esto, y las
 * placas con la version vieja se niegan a importar en vez de leer mal. */
#define HIST_VERSION  1

/* Tope del texto. Los tres historicos llenos (40 repostajes + 40 compras +
 * 12 cambios) ocupan ~8 KB; 12 KB dejan aire y valen tambien de tope al leer. */
#define HIST_JSON_MAX  (12 * 1024)

/* Tope de entradas que se miran de cada lista del JSON: un fichero retocado a
 * mano no puede dejar la placa escribiendo la NVS sin fin. */
#define HIST_ENTRADAS_MAX 100

/* Reintento de la exportacion pendiente (tarea "hist_sd"). */
#define HIST_REINTENTO_MS 5000

/* Cerrojo del bus SD, igual que csv_quitar_fila() (repostajes.c). */
#define HIST_ESPERA_SD_MS 3000
/* Al arrancar, no se puede esperar 3 s a la tarjeta: ~1 s y a seguir. */
#define HIST_ESPERA_ARRANQUE_MS 1000

static SemaphoreHandle_t s_fich_mtx;  /* un exportar/importar a la vez */
static SemaphoreHandle_t s_ini_mtx;   /* creacion de la tarea */
static TaskHandle_t s_tarea;          /* "hist_sd": escribe lo pendiente */

/* Hay cambios sin volcar. Es una sola palabra y la verdad esta en la NVS: si se
 * perdiera una marca no se pierde un dato (el siguiente apunte la pone otra vez
 * y el fichero se reescribe entero). Por eso basta volatile y no hace falta que
 * quien apunta espere a un cerrojo. */
static volatile bool s_sucio;

static void tarea_hist_sd(void *arg);

/* Crea (una sola vez) los cerrojos y la tarea. Barato e idempotente: se llama
 * desde pedir_exportar() y desde exportar()/importar(). */
static void asegurar(void)
{
    if (s_fich_mtx == NULL) s_fich_mtx = xSemaphoreCreateMutex();
    if (s_ini_mtx == NULL) s_ini_mtx = xSemaphoreCreateMutex();
    if (s_fich_mtx == NULL || s_ini_mtx == NULL || s_tarea != NULL) return;
    /* xTaskCreate no se puede llamar dentro de una seccion critica (reserva
     * pila): se serializa con un cerrojo para que dos llamadores a la vez no
     * creen dos tareas. */
    if (xSemaphoreTake(s_ini_mtx, pdMS_TO_TICKS(100)) != pdTRUE) return;
    if (s_tarea == NULL) {
        if (xTaskCreate(tarea_hist_sd, "hist_sd", 8192, NULL, 3, &s_tarea) != pdPASS) {
            s_tarea = NULL;
            ESP_LOGE(TAG, "no he podido crear la tarea que guarda el historico: "
                          "solo se escribira cuando lo pida el portal");
        }
    }
    xSemaphoreGive(s_ini_mtx);
}

/* Tarea de guardado: espera el aviso de pedir_exportar() o 5 s, y si hay algo
 * pendiente reescribe el JSON. Los 5 s son la red de seguridad: si la SD estaba
 * ocupada o llena y la exportacion fallo, se reintenta sola. */
static void tarea_hist_sd(void *arg)
{
    (void)arg;
    bool avisado = false;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(HIST_REINTENTO_MS));
        if (!s_sucio) { avisado = false; continue; }
        /* Sin tarjeta (o con la tarjeta soltada y pendiente de reiniciar) no se
         * intenta siquiera: si no, un aviso cada 5 s en el log para siempre. El
         * apunte sigue en la NVS y se escribira cuando vuelva la tarjeta o en el
         * siguiente arranque (la exportacion de la importacion del arranque). */
        if (datalogger_sd_estado() != DL_SD_OK) continue;
        if (historicos_sd_exportar()) {
            avisado = false;
        } else if (!avisado) {
            /* Un aviso por episodio: si la tarjeta esta fallando de verdad,
             * machacar el log cada 5 s no ayuda a nadie. */
            ESP_LOGW(TAG, "historico pendiente de guardar: se reintenta en %d s",
                     HIST_REINTENTO_MS / 1000);
            avisado = true;
        }
    }
}

void historicos_sd_pedir_exportar(void)
{
    asegurar();
    if (s_fich_mtx == NULL) return;
    s_sucio = true;
    if (s_tarea != NULL) xTaskNotifyGive(s_tarea);
}

/* ── Ayudas del JSON ─────────────────────────────────────────────────────── */

/* Copia la moneda dejando solo letras y numeros. En la NVS ya se guarda
 * filtrada (ver repostajes_apuntar / bombonas_compra_apuntar), pero el JSON no
 * puede llevar comillas ni barras aunque vengan de un blob viejo. */
static void moneda_para_json(const char *in, char *out, size_t out_len)
{
    size_t k = 0;
    for (const char *p = in; p != NULL && *p != '\0' && k + 1 < out_len; p++) {
        const char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9')) {
            out[k++] = c;
        }
    }
    out[k] = '\0';
}

/* Anade al buffer con vsnprintf y comprueba que quepa. Si no cabe, no se
 * escribe nada: mejor no publicar el fichero que publicarlo cortado. */
static bool poner(char **p, size_t *queda, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(*p, *queda, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= *queda) return false;
    *p += (size_t)n;
    *queda -= (size_t)n;
    return true;
}

/* Numero del objeto como epoch, 0 si no esta o no es creible. */
static uint32_t epoch_de(const cJSON *obj, const char *clave)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, clave);
    if (!cJSON_IsNumber(it)) return 0;
    const double v = it->valuedouble;
    if (!(v >= 0.0) || v > 4294967295.0) return 0;
    return (uint32_t)v;
}

/* Numero del objeto como double, 0 si no esta. */
static double numero_de(const cJSON *obj, const char *clave)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, clave);
    return cJSON_IsNumber(it) ? it->valuedouble : 0.0;
}

/* Litros / importe / precio con el mismo criterio que las funciones de apuntar:
 * lo que no sea un numero creible se queda a 0. */
static float float_de(const cJSON *obj, const char *clave, float tope)
{
    const double v = numero_de(obj, clave);
    if (!(v >= 0.0) || v > (double)tope) return 0.0f;
    return (float)v;
}

/* Km con el mismo criterio que el portal (config_server_viaje.c): 0 = sin
 * dato; un numero fuera de rango o negativo no ordena nada. */
static uint32_t km_de(const cJSON *obj)
{
    const double v = numero_de(obj, "km");
    if (!(v > 0.0) || v > 2000000.0) return 0;
    return (uint32_t)(v + 0.5);
}

/* Texto del objeto, filtrado como la moneda (vacio si no esta). */
static void texto_de(const cJSON *obj, const char *clave, char *out, size_t out_len)
{
    out[0] = '\0';
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, clave);
    if (cJSON_IsString(it) && it->valuestring != NULL) {
        moneda_para_json(it->valuestring, out, out_len);
    }
}

/* ── Exportar ────────────────────────────────────────────────────────────── */

bool historicos_sd_exportar(void)
{
    asegurar();
    if (s_fich_mtx == NULL) return false;

    xSemaphoreTake(s_fich_mtx, portMAX_DELAY);
    /* La bandera se apaga ANTES de fotografiar la NVS (ver la cabecera). */
    s_sucio = false;

    /* Sin tarjeta (o soltada a proposito desde Ajustes) no se intenta: la tarea
     * ya lo evita, y asi un /api/historicos/guardar sin tarjeta contesta el 500
     * de una vez en vez de pelearse con el bus. La bandera se queda puesta. */
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA) {
        ESP_LOGW(TAG, "no hay tarjeta: no he escrito %s (queda pendiente)", HIST_RUTA);
        s_sucio = true;
        xSemaphoreGive(s_fich_mtx);
        return false;
    }

    /* La fuente de la verdad es la NVS. Se lee ANTES de coger el cerrojo de la
     * SD: estos lectores pueden cogerlo ellos mismos. */
    repostajes_t rep;
    bombonas_compras_t compras;
    bombonas_t camb;
    memset(&rep, 0, sizeof rep);
    memset(&compras, 0, sizeof compras);
    memset(&camb, 0, sizeof camb);
    repostajes_cargar(&rep);
    bombonas_compras_cargar(&compras);
    bombonas_get(&camb);

    /* El texto va a PSRAM (la interna de esta placa va muy justa); si no hay,
     * se intenta en la normal antes de rendirse. */
    char *buf = heap_caps_malloc(HIST_JSON_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) buf = malloc(HIST_JSON_MAX);
    if (buf == NULL) {
        ESP_LOGE(TAG, "sin memoria para el JSON: no he guardado los historicos");
        s_sucio = true;
        xSemaphoreGive(s_fich_mtx);
        return false;
    }

    char *p = buf;
    size_t queda = HIST_JSON_MAX;
    bool cabe = poner(&p, &queda, "{\"v\":%d,\"repostajes\":[", HIST_VERSION);
    for (int i = 0; cabe && i < rep.n; i++) {
        char moneda[REPOSTAJE_MONEDA_MAX];
        moneda_para_json(rep.v[i].moneda, moneda, sizeof moneda);
        cabe = poner(&p, &queda,
                     "%s{\"epoch\":%lu,\"km\":%lu,\"litros\":%.2f,"
                     "\"importe\":%.2f,\"moneda\":\"%s\"}",
                     i ? "," : "",
                     (unsigned long)rep.v[i].epoch,
                     (unsigned long)rep.v[i].km,
                     (double)rep.v[i].litros,
                     (double)rep.v[i].importe,
                     moneda);
    }
    if (cabe) cabe = poner(&p, &queda, "],\"bombonas_compras\":[");
    for (int i = 0; cabe && i < compras.n; i++) {
        char moneda[BOMBONA_COMPRA_MONEDA_MAX];
        moneda_para_json(compras.v[i].moneda, moneda, sizeof moneda);
        cabe = poner(&p, &queda,
                     "%s{\"epoch\":%lu,\"cuantas\":%u,\"precio\":%.2f,"
                     "\"moneda\":\"%s\"}",
                     i ? "," : "",
                     (unsigned long)compras.v[i].epoch,
                     (unsigned)compras.v[i].cuantas,
                     (double)compras.v[i].precio,
                     moneda);
    }
    if (cabe) cabe = poner(&p, &queda, "],\"bombonas_cambios\":[");
    for (int i = 0; cabe && i < camb.n; i++) {
        cabe = poner(&p, &queda, "%s%lu", i ? "," : "",
                     (unsigned long)camb.cambios[i]);
    }
    if (cabe) cabe = poner(&p, &queda, "]}");
    if (!cabe) {
        ESP_LOGE(TAG, "el JSON no cabe en %d B: no se guarda", HIST_JSON_MAX);
        heap_caps_free(buf);
        s_sucio = true;
        xSemaphoreGive(s_fich_mtx);
        return false;
    }
    const size_t len = (size_t)(p - buf);

    bool escrito = false;
    if (!camera_sd_bus_lock(HIST_ESPERA_SD_MS)) {
        ESP_LOGW(TAG, "SD ocupada: no he podido escribir %s", HIST_RUTA);
    } else {
        mkdir(HIST_DIR, 0777);   /* una tarjeta nueva puede no tener la carpeta */
        FILE *f = fopen(HIST_RUTA_TMP, "w");
        if (f == NULL) {
            ESP_LOGW(TAG, "no puedo abrir %s (%s)", HIST_RUTA_TMP, strerror(errno));
        } else {
            escrito = (fwrite(buf, 1, len, f) == len);
            /* El error de la tarjeta (llena, contactos) se ve al cerrar: por eso
             * se comprueba, como en ne185_vlog.c/datalogger.c. */
            if (fflush(f) != 0) escrito = false;
            if (fclose(f) != 0) escrito = false;
            if (escrito && rename(HIST_RUTA_TMP, HIST_RUTA) != 0) {
                ESP_LOGW(TAG, "no he podido publicar %s (%s)", HIST_RUTA, strerror(errno));
                escrito = false;
            }
            if (!escrito) remove(HIST_RUTA_TMP);   /* nunca un .tmp a medias */
        }
        camera_sd_bus_unlock();
    }
    heap_caps_free(buf);

    if (escrito) {
        ESP_LOGI(TAG, "historicos guardados en %s (%u B): %d repostajes, "
                      "%d compras, %u cambios",
                 HIST_RUTA, (unsigned)len, rep.n, compras.n, (unsigned)camb.n);
    } else {
        /* Sin fichero bueno: queda pendiente y la tarea lo reintenta. */
        s_sucio = true;
    }
    xSemaphoreGive(s_fich_mtx);
    return escrito;
}

/* ── Importar ────────────────────────────────────────────────────────────── */

/* ¿Ya hay un apunte con ese epoch? La clave que se pidio es epoch + tipo, y el
 * tipo lo pone la lista en la que viene (cada historico es un anillo distinto).
 * Para compras y repostajes se mira la foto de la NVS; para los cambios lo
 * decide bombonas_cambio_poner(). */
static bool repostaje_en(const repostajes_t *l, uint32_t epoch)
{
    for (int i = 0; i < l->n; i++) {
        if (l->v[i].epoch == epoch) return true;
    }
    return false;
}

static bool compra_en(const bombonas_compras_t *l, uint32_t epoch)
{
    for (int i = 0; i < l->n; i++) {
        if (l->v[i].epoch == epoch) return true;
    }
    return false;
}

bool historicos_sd_importar(int *nuevas)
{
    if (nuevas != NULL) *nuevas = 0;
    asegurar();
    if (s_fich_mtx == NULL) return false;

    /* Tarjeta que falla (no montada, soltada o con las escrituras fallando) es
     * un error DE VERDAD: el portal contesta 500. Que el FICHERO no exista no
     * es error: una tarjeta nueva no tiene por que traer historicos. Mismo
     * criterio que repostajes.c/bombonas.c con sus CSV. */
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA || est == DL_SD_FALLOS) {
        ESP_LOGW(TAG, "no hay tarjeta que leer (estado %d): no importo historicos", (int)est);
        return false;
    }

    xSemaphoreTake(s_fich_mtx, portMAX_DELAY);

    char *buf = heap_caps_malloc(HIST_JSON_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) buf = malloc(HIST_JSON_MAX);
    if (buf == NULL) {
        ESP_LOGE(TAG, "sin memoria para leer %s", HIST_RUTA);
        xSemaphoreGive(s_fich_mtx);
        return false;
    }

    bool leido = false;
    bool no_existe = false;
    size_t len = 0;

    if (!camera_sd_bus_lock(HIST_ESPERA_ARRANQUE_MS)) {
        /* Se llama al arrancar: la placa no puede quedarse esperando a la SD. */
        ESP_LOGW(TAG, "SD ocupada: no he podido leer %s", HIST_RUTA);
    } else {
        FILE *f = fopen(HIST_RUTA, "r");
        if (f == NULL) {
            if (errno == ENOENT) {
                no_existe = true;
            } else {
                ESP_LOGW(TAG, "no puedo abrir %s (%s)", HIST_RUTA, strerror(errno));
            }
        } else {
            len = fread(buf, 1, HIST_JSON_MAX - 1, f);
            bool bien = !ferror(f);
            if (bien) {
                /* Un fichero mas grande que el tope no es de este firmware: no
                 * se parsea a medias (diria cosas que no son). */
                if (fgetc(f) != EOF) {
                    ESP_LOGW(TAG, "%s pasa de %d B: no se toca", HIST_RUTA, HIST_JSON_MAX);
                    bien = false;
                }
            }
            if (fclose(f) != 0) bien = false;
            leido = bien;
        }
        camera_sd_bus_unlock();
    }

    if (no_existe) {
        heap_caps_free(buf);
        xSemaphoreGive(s_fich_mtx);
        ESP_LOGI(TAG, "%s no existe: 0 nuevas (no es un error)", HIST_RUTA);
        return true;
    }
    if (!leido) {
        heap_caps_free(buf);
        xSemaphoreGive(s_fich_mtx);
        return false;
    }
    if (len == 0) {
        /* Un fichero vacio se trata como "no hay nada", no como tarjeta rota. */
        heap_caps_free(buf);
        xSemaphoreGive(s_fich_mtx);
        ESP_LOGW(TAG, "%s esta vacio: 0 nuevas", HIST_RUTA);
        return true;
    }
    buf[len] = '\0';

    /* cJSON copia el texto que necesita, asi que el buffer se puede soltar ya. */
    cJSON *j = cJSON_Parse(buf);
    heap_caps_free(buf);
    if (j == NULL) {
        ESP_LOGW(TAG, "%s no es un JSON valido: no importo nada", HIST_RUTA);
        xSemaphoreGive(s_fich_mtx);
        return false;
    }
    const cJSON *jv = cJSON_GetObjectItemCaseSensitive(j, "v");
    if (!cJSON_IsNumber(jv) || jv->valueint != HIST_VERSION) {
        ESP_LOGW(TAG, "%s: version no soportada (v=%d, se espera %d): no importo",
                 HIST_RUTA, cJSON_IsNumber(jv) ? jv->valueint : -1, HIST_VERSION);
        cJSON_Delete(j);
        xSemaphoreGive(s_fich_mtx);
        return false;
    }

    /* Foto de la NVS. Las funciones de apuntar ya deduplican solas, pero con
     * esto se contesta cuantos FALTABAN de verdad y no se reescribe la NVS por
     * un fichero que ya estaba todo. (En el caso extremo de que el anillo de la
     * NVS estuviera lleno y el apunte fuera mas viejo que el ultimo que cabe, el
     * modulo lo descarta igualmente y el numero contaria uno de mas; no se
     * duplica nada y el fichero se reescribe con lo que hay de verdad.) */
    repostajes_t rep;
    bombonas_compras_t compras;
    memset(&rep, 0, sizeof rep);
    memset(&compras, 0, sizeof compras);
    repostajes_cargar(&rep);
    bombonas_compras_cargar(&compras);

    int total = 0;
    const cJSON *arr = NULL;
    const cJSON *it = NULL;

    /* ── Repostajes ── */
    arr = cJSON_GetObjectItemCaseSensitive(j, "repostajes");
    if (cJSON_IsArray(arr)) {
        int vistos = 0;
        cJSON_ArrayForEach(it, arr) {
            if (++vistos > HIST_ENTRADAS_MAX) {
                ESP_LOGW(TAG, "mas de %d repostajes en el JSON: el resto se ignora",
                         HIST_ENTRADAS_MAX);
                break;
            }
            const uint32_t ep = epoch_de(it, "epoch");
            if (ep < 1000000000u) continue;          /* reloj sin poner en hora */
            if (repostaje_en(&rep, ep)) continue;    /* ya estaba en la NVS */
            const uint32_t km = km_de(it);
            const float litros = float_de(it, "litros", 2000.0f);
            const float importe = float_de(it, "importe", 100000.0f);
            /* Lo mismo que rechazaria repostajes_apuntar(): sin ningun dato no
             * hay apunte que enseñar. */
            if (km == 0 && !(litros > 0.0f) && !(importe > 0.0f)) continue;
            char moneda[REPOSTAJE_MONEDA_MAX];
            texto_de(it, "moneda", moneda, sizeof moneda);
            repostajes_apuntar(ep, km, litros, importe, moneda);
            ++total;
        }
    }

    /* ── Compras de bombona ── */
    arr = cJSON_GetObjectItemCaseSensitive(j, "bombonas_compras");
    if (cJSON_IsArray(arr)) {
        int vistos = 0;
        cJSON_ArrayForEach(it, arr) {
            if (++vistos > HIST_ENTRADAS_MAX) {
                ESP_LOGW(TAG, "mas de %d compras en el JSON: el resto se ignora",
                         HIST_ENTRADAS_MAX);
                break;
            }
            const uint32_t ep = epoch_de(it, "epoch");
            if (ep < 1000000000u) continue;
            if (compra_en(&compras, ep)) continue;
            /* Se filtra ANTES de convertir: pasar un double negativo o enorme a
             * unsigned es comportamiento indefinido. Mismo rango que el portal
             * (config_server_viaje.c): de 1 a 99 bombonas. */
            const double cuantas_d = numero_de(it, "cuantas");
            const unsigned cuantas = (cuantas_d >= 1.0 && cuantas_d <= 99.0)
                                   ? (unsigned)(cuantas_d + 0.5) : 1u;
            const float precio = float_de(it, "precio", 100000.0f);
            char moneda[BOMBONA_COMPRA_MONEDA_MAX];
            texto_de(it, "moneda", moneda, sizeof moneda);
            bombonas_compra_apuntar(ep, cuantas, precio, moneda);
            ++total;
        }
    }

    /* ── Cambios de bombona: la lista es de numeros sueltos ── */
    arr = cJSON_GetObjectItemCaseSensitive(j, "bombonas_cambios");
    if (cJSON_IsArray(arr)) {
        int vistos = 0;
        cJSON_ArrayForEach(it, arr) {
            if (++vistos > HIST_ENTRADAS_MAX) {
                ESP_LOGW(TAG, "mas de %d cambios en el JSON: el resto se ignora",
                         HIST_ENTRADAS_MAX);
                break;
            }
            if (!cJSON_IsNumber(it)) continue;
            const double v = it->valuedouble;
            if (!(v >= 1000000000.0) || v > 4294967295.0) continue;
            /* Este si dice si era nueva, asi que el conteo es exacto. */
            if (bombonas_cambio_poner((uint32_t)v)) ++total;
        }
    }

    cJSON_Delete(j);
    xSemaphoreGive(s_fich_mtx);

    if (nuevas != NULL) *nuevas = total;
    if (total > 0) {
        ESP_LOGW(TAG, "importados de la tarjeta %d apuntes que no estaban en la NVS", total);
        /* Se reescribe el fichero completo (lo de esta placa + lo importado):
         * si no, la otra placa se quedaria con la foto vieja y cada cambio de
         * tarjeta iria perdiendo lo de la anterior. */
        if (!historicos_sd_exportar()) {
            ESP_LOGW(TAG, "importado, pero no he podido reescribir %s (se reintenta)",
                     HIST_RUTA);
        }
    } else {
        ESP_LOGI(TAG, "historicos de la tarjeta: nada nuevo que sumar");
    }
    return true;
}
