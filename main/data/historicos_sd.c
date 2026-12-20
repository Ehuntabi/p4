/* historicos_sd.c — copia de los tres historicos en la tarjeta, para poder
 * llevarlos de una placa a otra cambiando la SD. Ver historicos_sd.h.
 *
 * Mismo patron que los lectores de repostajes.c y bombonas.c: el cerrojo del
 * bus SD (camera_sd_bus_lock) alrededor de TODO el uso del FILE*, y escritura
 * atomica a .tmp + fs_publicar_tmp() (como csv_quitar_fila), que es lo que deja el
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
 *        que es cara y quiere pila: la tarea se crea con 12288 B, como las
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
 *
 * LAPIDAS: EL ESQUEMA v2 (10-dic-2026)
 *
 * El fichero sube a "v":2 y estrena la clave "borrados", que es la lista de
 * apuntes borrados a mano -- pares (tipo, epoch) de repostaje, bombona_compra y
 * bombona_cambio. NO es un adorno: borrar un apunte lo quitaba de la NVS y de
 * los CSV de /sdcard/vehiculo, pero su fila puede seguir en el repostajes.csv o el
 * bombonas.csv DE UN VIAJE, que es lo que lee la importacion unica. En una placa
 * con la NVS vacia, o al cambiar la tarjeta, el apunte volvia. Con la lapida,
 * TODOS los caminos de importacion preguntan antes de meterlo (los dos de este
 * fichero y los dos que leen los CSV de la tarjeta, ver repostajes.c y
 * bombonas.c), y el borrado viaja a la otra placa como viaja un apunte.
 *
 * Al IMPORTAR una lapida se hace algo mas que saltarsela: se apunta aqui (para
 * que siga viajando) y se quita el apunte de la NVS si estaba. Si solo se
 * saltara, esta placa lo conservaria y lo volveria a escribir en el JSON, o sea
 * que el borrado no llegaria nunca a la otra y volveria al cambiar la tarjeta.
 *
 * Se lee v1 y v2: un fichero v1 (sin "borrados") se importa como siempre, con
 * lista de lapidas vacia, para no dejar tirada una tarjeta de antes. Al
 * escribir siempre se pone v2.
 *
 * QUE SE VE SIN EL CABLE (10-dic-2026): el resultado de la importacion solo se
 * contaba por el log, asi que el duenno se enteraba con la placa enchufada.
 * Ahora cada importacion que TERMINA deja en la NVS (namespace "hist_sd") los
 * apuntes que trajo y la hora, `historicos_sd_ultima()` los da, y de ahi salen
 * el aviso de arranque (ver ui_aviso_breve en main/ui.c) y la linea de
 * Ajustes -> Autocaravana (ver repostaje_card.c). Los fallos de tarjeta NO se
 * apuntan: no son una recogida.
 */
#include "historicos_sd.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "camera.h"          /* camera_sd_bus_lock: la SD se comparte con el GDMA */
#include "cJSON.h"
#include "datalogger.h"      /* datalogger_sd_estado(): si hay tarjeta que leer */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "bombonas.h"
#include "fs_publicar.h"          /* .tmp -> nombre bueno pisando el de antes */
#include "historicos_borrados.h"
#include "repostajes.h"

static const char *TAG = "historicos_sd";

/* Los mismos caminos que usan repostajes.c y bombonas.c. */
#define HIST_DIR      "/sdcard/vehiculo"
#define HIST_RUTA     HIST_DIR "/historicos.json"
#define HIST_RUTA_TMP HIST_RUTA ".tmp"

/* Version del formato. Si un dia cambia la forma del JSON se sube esto, y las
 * placas con la version vieja se niegan a importar en vez de leer mal.
 * v2 = v1 + la clave "borrados" (las lapidas, ver la cabecera). Se ACEPTA v1
 * al leer porque una tarjeta de antes de esta version no tiene lapidas que
 * perder: se importa como siempre. Se reescribe en v2 en cuanto hay algo nuevo
 * que escribir; si esa v1 no trae novedades, el fichero se queda en v1 (leerlo
 * no necesita tocarlo) hasta el siguiente cambio real. */
#define HIST_VERSION  2
#define HIST_VERSION_MIN 1   /* la mas vieja que se entiende */

/* Tope del texto. Los tres historicos llenos (40 repostajes + 40 compras +
 * 12 cambios) ocupan ~7 KB, pero desde la v2 llevan compania: 64 lapidas por
 * tipo son 192 x ~44 B = ~8,5 KB. 24 KB dejan aire y valen tambien de tope al
 * leer; con los 12 KB de la v1, una placa con muchas lapidas habria dejado de
 * escribir el fichero sin mas sintoma que un error en el log. */
#define HIST_JSON_MAX  (24 * 1024)

/* Tope de entradas que se miran de cada lista del JSON: un fichero retocado a
 * mano no puede dejar la placa escribiendo la NVS sin fin. */
#define HIST_ENTRADAS_MAX 100

/* Tope de lapidas que se leen del JSON: mas de las que caben en las tres listas
 * (3 x 64) no puede venir de otra placa de este firmware. */
#define HIST_BORRADOS_MAX (HIST_LAPIDA_TIPOS * HIST_LAPIDAS_POR_TIPO)

/* Reintento de la exportacion pendiente (tarea "hist_sd"). */
#define HIST_REINTENTO_MS 5000

/* Cerrojo del bus SD, igual que csv_quitar_fila() (repostajes.c). */
#define HIST_ESPERA_SD_MS 3000
/* Al LEER no se puede esperar 3 s a la tarjeta: ~1 s y a seguir. Vale igual para
 * el arranque (la placa no puede quedarse parada) y para la descarga del portal
 * (mejor un 500 que un movil colgado esperando). */
#define HIST_ESPERA_LECTURA_MS 1000

/* NVS con el resultado de la ULTIMA importacion (ver historicos_sd_ultima).
 * Namespace propio, como el "hist_del" de las lapidas: son dos numeros que no
 * tienen nada que ver con el contenido del historico ni con su exportacion, y
 * asi se pueden leer desde la pantalla sin tocar la SD. Claves cortas porque
 * aqui se miran a mano con nvs_tool. */
#define HIST_ULT_NS  "hist_sd"
#define HIST_ULT_N   "ult_n"   /* int: apuntes que trajo la ultima recogida */
#define HIST_ULT_T   "ult_t"   /* u32: epoch de esa recogida (0 = nunca hubo) */

static SemaphoreHandle_t s_fich_mtx;  /* un exportar/importar a la vez */
static SemaphoreHandle_t s_ini_mtx;   /* creacion de la tarea */
static TaskHandle_t s_tarea;          /* "hist_sd": escribe lo pendiente */

/* Hay cambios sin volcar. Es una sola palabra y la verdad esta en la NVS: si se
 * perdiera una marca no se pierde un dato (el siguiente apunte la pone otra vez
 * y el fichero se reescribe entero). Por eso basta volatile y no hace falta que
 * quien apunta espere a un cerrojo. */
static volatile bool s_sucio;

/* El ultimo import dejo apuntes del JSON SIN guardar en la NVS. Mientras esto
 * sea true NO se exporta (ni automatico ni a peticion): reconstruir el JSON
 * desde la NVS borraria de la tarjeta la unica copia de esos apuntes. Se
 * limpia cuando un import posterior termina sin fallos (I1, 20-dic-2026). */
static volatile bool s_import_fallido;

/* Ya se ha mirado el respaldo .bak en este arranque (ver recuperar_bak()). */
static volatile bool s_bak_mirado;

static void tarea_hist_sd(void *arg);

/* Devuelve a su sitio el JSON que se quedo en .bak si un corte de corriente
 * pillo la publicacion entre los dos rename.
 *
 * CON EL CERROJO DEL BUS SD Y UNA VEZ POR ARRANQUE (arbitraje de la SD del
 * 12-dic-2026). Las dos cosas importan:
 *  - sin cerrojo, el rename podia caer en mitad de una escritura del propio
 *    exportador o de otro lector (aqui se llama desde el camino del dedo, cada
 *    apunte);
 *  - y mirarlo en cada apunte metia una toma del cerrojo en ese camino para
 *    nada: el .bak solo puede quedar de un corte de corriente, y para eso hace
 *    falta un arranque por medio. Si el cerrojo esta ocupado se deja para la
 *    siguiente llamada (no se marca como mirado). */
static void recuperar_bak(void)
{
    if (s_bak_mirado) return;
    /* Si ya tenemos el cerrojo del bus (p. ej. op_registro llama aqui con el
     * cerrojo tomado al guardar el historico), no se vuelve a pedir: el mutex
     * no es recursivo. La recuperacion se hace bajo el cerrojo que ya hay. */
    const bool tenia = camera_sd_bus_tengo();
    if (!tenia && !camera_sd_bus_lock(HIST_ESPERA_LECTURA_MS)) {
        ESP_LOGW(TAG, "SD ocupada: no he mirado el respaldo de %s", HIST_RUTA);
        return;
    }
    const bool recuperado = fs_publicar_recuperar(HIST_RUTA);
    s_bak_mirado = true;
    if (!tenia) camera_sd_bus_unlock();
    if (recuperado) ESP_LOGW(TAG, "el JSON bueno estaba en .bak: devuelto a %s", HIST_RUTA);
}

/* Crea (una sola vez) los cerrojos y la tarea. Barato e idempotente: se llama
 * desde pedir_exportar() y desde exportar()/importar(). */
static void asegurar(void)
{
    recuperar_bak();
    if (s_fich_mtx == NULL) s_fich_mtx = xSemaphoreCreateMutex();
    if (s_ini_mtx == NULL) s_ini_mtx = xSemaphoreCreateMutex();
    if (s_fich_mtx == NULL || s_ini_mtx == NULL || s_tarea != NULL) return;
    /* xTaskCreate no se puede llamar dentro de una seccion critica (reserva
     * pila): se serializa con un cerrojo para que dos llamadores a la vez no
     * creen dos tareas. */
    if (xSemaphoreTake(s_ini_mtx, pdMS_TO_TICKS(100)) != pdTRUE) return;
    if (s_tarea == NULL) {
        /* 12 KB y no 8 (11-dic-2026): construir_json() lleva en su pila una
         * copia de los anillos (repostajes_t son ~1,9 KB con 80 apuntes, mas
         * las compras) y con 8 KB se desbordaba al crecer los anillos. Lo cazo
         * una prueba en placa ("Stack protection fault" en hist_sd). */
        /* Pila INTERNA a proposito (14-dic-2026): esta tarea llama a
         * construir_json(), que a su vez llama a repostajes_cargar() y
         * bombonas_compras_cargar(); esas pueden escribir NVS (importacion
         * unica / guardado). Las operaciones de flash/NVS no pueden correr con
         * pila en PSRAM (guia de RAM externa de ESP-IDF), asi que hist_sd se
         * queda en RAM interna aunque bh_loader/frigo_loader si vayan a PSRAM. */
        if (xTaskCreate(tarea_hist_sd, "hist_sd", 12288, NULL, 3, &s_tarea) != pdPASS) {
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
    /* Si un import quedo a medias, el JSON de la tarjeta tiene apuntes que aun
     * no estan en la NVS: exportar ahora los borraria. Se reintenta el import
     * al siguiente arranque / recuperacion. */
    if (s_import_fallido) return;
    s_sucio = true;
    if (s_tarea != NULL) xTaskNotifyGive(s_tarea);
}

TaskHandle_t historicos_sd_task_handle(void)
{
    return s_tarea;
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

/* ── Leer el fichero de la tarjeta (lo comparten importar y descargar) ───── */

/* Lee /sdcard/vehiculo/historicos.json entero en un buffer nuevo. Devuelve
 * false si no se ha podido LEER (tarjeta ocupada o caida, o un fichero mas
 * grande que el tope, que no es de este firmware y a medias diria cosas que no
 * son). *no_existe se pone a true cuando el fichero simplemente NO ESTA, que no
 * es un error: una tarjeta nueva no tiene por que traer historicos.
 *
 * Si devuelve true y no es "no existe", *buf trae el texto y *len su tamano; el
 * buffer se libera con heap_caps_free(). Un fichero VACIO devuelve buffer y
 * len 0: quien llama decide si eso es "no hay nada". */
static bool leer_json(char **buf, size_t *len, bool *no_existe)
{
    *buf = NULL;
    *len = 0;
    *no_existe = false;

    if (!camera_sd_bus_lock(HIST_ESPERA_LECTURA_MS)) {
        ESP_LOGW(TAG, "SD ocupada: no he podido leer %s", HIST_RUTA);
        return false;
    }
    FILE *f = fopen(HIST_RUTA, "r");
    if (f == NULL) {
        const int e_abrir = errno;   /* soltar el cerrojo puede pisar errno */
        camera_sd_bus_unlock();
        if (e_abrir == ENOENT) {
            *no_existe = true;
            return true;
        }
        ESP_LOGW(TAG, "no puedo abrir %s (%s)", HIST_RUTA, strerror(e_abrir));
        return false;
    }

    char *tmp = heap_caps_malloc(HIST_JSON_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (tmp == NULL) tmp = malloc(HIST_JSON_MAX);
    if (tmp == NULL) {
        fclose(f);
        camera_sd_bus_unlock();
        ESP_LOGE(TAG, "sin memoria para leer %s", HIST_RUTA);
        return false;
    }

    const size_t n = fread(tmp, 1, HIST_JSON_MAX - 1, f);
    bool bien = !ferror(f);
    if (bien && fgetc(f) != EOF) {
        /* Un fichero mas grande que el tope no es de este firmware: no se
         * parsea a medias (diria cosas que no son). */
        ESP_LOGW(TAG, "%s pasa de %d B: no se toca", HIST_RUTA, HIST_JSON_MAX);
        bien = false;
    }
    if (fclose(f) != 0) bien = false;
    camera_sd_bus_unlock();

    if (!bien) {
        heap_caps_free(tmp);
        return false;
    }
    *buf = tmp;
    *len = n;
    return true;
}

/* ── Texto del JSON (lo comparten el guardado y la descarga) ─────────────── */

/* Cuantos apuntes de cada tipo han entrado en el texto. Es lo que se dice por el
 * log: sin esto habria que volver a leer la NVS solo para contarlo. */
typedef struct {
    int repostajes;
    int compras;
    int cambios;
    int lapidas;
} cuentas_t;

/* Construye el JSON con lo que hay AHORA en la NVS: los tres historicos y las
 * lapidas. El buffer lo libera quien llama con heap_caps_free(). NULL si no hay
 * memoria o si el texto no cabe en HIST_JSON_MAX (mejor no publicar el fichero
 * que publicarlo cortado). NO toca la tarjeta: la usan igual el guardado (que
 * luego lo escribe) y la descarga (que lo sirve si el fichero no esta). */
static char *construir_json(cuentas_t *cta, size_t *len)
{
    *len = 0;
    memset(cta, 0, sizeof *cta);

    /* La fuente de la verdad es la NVS. Se lee ANTES de coger el cerrojo de la
     * SD: estos lectores pueden cogerlo ellos mismos (la importacion unica de
     * los CSV de la tarjeta). */
    repostajes_t rep;
    bombonas_compras_t compras;
    bombonas_t camb;
    memset(&rep, 0, sizeof rep);
    memset(&compras, 0, sizeof compras);
    memset(&camb, 0, sizeof camb);
    repostajes_cargar(&rep);
    bombonas_compras_cargar(&compras);
    bombonas_get(&camb);
    cta->repostajes = rep.n;
    cta->compras    = compras.n;
    cta->cambios    = (int)camb.n;

    /* El texto va a PSRAM (la interna de esta placa va muy justa); si no hay,
     * se intenta en la normal antes de rendirse. */
    char *buf = heap_caps_malloc(HIST_JSON_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) buf = malloc(HIST_JSON_MAX);
    if (buf == NULL) {
        ESP_LOGE(TAG, "sin memoria para el JSON");
        return NULL;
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
    /* Las lapidas SIEMPRE, aunque esten vacias: es lo que le dice a la otra
     * placa (y a quien mire el fichero) que esta version las tiene en cuenta. */
    if (cabe) cabe = poner(&p, &queda, "],\"borrados\":[");
    bool primera = true;
    for (int t = 0; cabe && t < HIST_LAPIDA_TIPOS; t++) {
        uint32_t ep[HIST_LAPIDAS_POR_TIPO];
        const int n = historicos_borrados_lista((hist_lapida_tipo_t)t, ep,
                                                HIST_LAPIDAS_POR_TIPO);
        for (int i = 0; i < n && cabe; i++) {
            cabe = poner(&p, &queda, "%s{\"tipo\":\"%s\",\"epoch\":%lu}",
                         primera ? "" : ",",
                         historicos_borrados_nombre((hist_lapida_tipo_t)t),
                         (unsigned long)ep[i]);
            primera = false;
            cta->lapidas++;
        }
    }
    if (cabe) cabe = poner(&p, &queda, "]}");
    if (!cabe) {
        ESP_LOGE(TAG, "el JSON no cabe en %d B: no se publica", HIST_JSON_MAX);
        heap_caps_free(buf);
        return NULL;
    }
    *len = (size_t)(p - buf);
    return buf;
}

bool historicos_sd_exportar(void)
{
    asegurar();
    if (s_fich_mtx == NULL) return false;

    xSemaphoreTake(s_fich_mtx, portMAX_DELAY);
    /* Si el ultimo import dejo apuntes sin guardar en NVS, no se reescribe el
     * JSON: borraria de la tarjeta lo que aun no esta en la NVS. */
    if (s_import_fallido) {
        ESP_LOGW(TAG, "no exporto %s: hay apuntes del JSON pendientes de importar",
                 HIST_RUTA);
        xSemaphoreGive(s_fich_mtx);
        return false;
    }
    /* La bandera se apaga ANTES de fotografiar la NVS (ver la cabecera). */
    s_sucio = false;

    /* Sin tarjeta (o soltada a proposito desde Ajustes) no se intenta: la tarea
     * ya lo evita, y asi un /api/historicos/guardar sin tarjeta contesta el 500
     * de una vez en vez de pelearse con el bus. La bandera se queda puesta. */
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est != DL_SD_OK) {
        ESP_LOGW(TAG, "tarjeta no disponible (estado %d): no he escrito %s (queda pendiente)",
                 (int)est, HIST_RUTA);
        s_sucio = true;
        xSemaphoreGive(s_fich_mtx);
        return false;
    }

    cuentas_t cta;
    size_t len = 0;
    char *buf = construir_json(&cta, &len);
    if (buf == NULL) {
        s_sucio = true;
        xSemaphoreGive(s_fich_mtx);
        return false;
    }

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
            /* fs_publicar_tmp() y no rename(): el rename de FatFs NO pisa el
             * destino, asi que desde que el JSON existia TODAS las
             * actualizaciones fallaban (y se reintentaban cada 5 s) sin que se
             * notara mas que en el log (11-dic-2026). */
            if (escrito) {
                const fs_pub_resultado_t pub = fs_publicar_tmp(HIST_RUTA_TMP, HIST_RUTA);
                if (pub != FS_PUB_OK) {
                    ESP_LOGW(TAG, "no he podido publicar %s: %s", HIST_RUTA,
                             fs_publicar_texto(pub));
                    escrito = false;
                }
            }
            if (!escrito) remove(HIST_RUTA_TMP);   /* nunca un .tmp a medias */
        }
        camera_sd_bus_unlock();
    }
    heap_caps_free(buf);

    if (escrito) {
        ESP_LOGI(TAG, "historicos guardados en %s (%u B): %d repostajes, "
                      "%d compras, %d cambios, %d lapidas",
                 HIST_RUTA, (unsigned)len, cta.repostajes, cta.compras,
                 cta.cambios, cta.lapidas);
    } else {
        /* Sin fichero bueno: queda pendiente y la tarea lo reintenta. */
        s_sucio = true;
    }
    xSemaphoreGive(s_fich_mtx);
    return escrito;
}

/* ── El JSON, tal cual, para la descarga del portal ──────────────────────── */

char *historicos_sd_texto_json(size_t *len)
{
    if (len != NULL) *len = 0;
    asegurar();
    if (s_fich_mtx == NULL) return NULL;

    xSemaphoreTake(s_fich_mtx, portMAX_DELAY);

    /* Tarjeta que falla (no montada, soltada, con escrituras fallando) es un
     * error DE VERDAD: el portal contesta 500, mismo criterio que al importar. */
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA || est == DL_SD_FALLOS) {
        ESP_LOGW(TAG, "no hay tarjeta que leer (estado %d): no hay JSON que dar",
                 (int)est);
        xSemaphoreGive(s_fich_mtx);
        return NULL;
    }

    char *buf = NULL;
    size_t n = 0;
    bool no_existe = false;
    if (!leer_json(&buf, &n, &no_existe)) {
        xSemaphoreGive(s_fich_mtx);
        return NULL;
    }

    if (no_existe || n == 0) {
        /* No hay fichero (tarjeta nueva) o esta vacio: se GENERA. Lo que NO se
         * hace es exportar primero, porque exportar reescribe la tarjeta con la
         * NVS de ESTA placa y borraria los apuntes que traiga de otra y todavia
         * no se hayan importado (para eso esta /api/historicos/recuperar). Aqui
         * solo se lee. */
        heap_caps_free(buf);
        cuentas_t cta;
        buf = construir_json(&cta, &n);
        if (buf == NULL) {
            ESP_LOGW(TAG, "no he podido generar el JSON de la descarga");
            xSemaphoreGive(s_fich_mtx);
            return NULL;
        }
        ESP_LOGI(TAG, "%s no estaba: se da el JSON generado de la NVS (%u B)",
                 HIST_RUTA, (unsigned)n);
    }

    xSemaphoreGive(s_fich_mtx);
    if (len != NULL) *len = n;
    return buf;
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

/* ── Apuntar como fue la ultima recogida (para verla en pantalla) ────────── */

/* Guarda en la NVS cuantos apuntes trajo esta pasada y a que hora, que es lo
 * que enseña Ajustes -> Autocaravana (ver historicos_sd_ultima). Se llama al
 * TERMINAR la importacion, tambien cuando no habia nada que sumar (el caso
 * normal de cada arranque): si solo se guardara cuando trae algo, la pantalla
 * no podria distinguir "la tarjeta se leyo y venia vacia" de "nunca se ha
 * leido", y el "--" de la linea se quedaria para siempre.
 *
 * NO se guarda cuando la tarjeta FALLA (no montada, soltada, fichero ilegible
 * o JSON roto): una lectura que no se ha podido hacer no es una recogida, y
 * pisar con un 0 la ultima buena dejaria la pantalla diciendo "0 apuntes"
 * cuando en la tarjeta puede haber apuntes que aun no se han podido leer.
 * Mismo criterio que el valor de retorno de historicos_sd_importar().
 *
 * Si la NVS rechaza el guardado se avisa y se sigue: es un dato de pantalla,
 * no algo de lo que dependa el historico (que ya esta en la NVS y en el JSON). */
static void apuntar_ultima(int n)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(HIST_ULT_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_i32(h, HIST_ULT_N, (int32_t)n);
        /* El epoch es el del reloj del sistema (UTC) y la pantalla lo pinta en
         * hora local con localtime_r(). Si el reloj aun no esta en hora queda
         * un epoch pequeno: quien lo lea decide si hay fecha que enseñar. */
        if (err == ESP_OK) err = nvs_set_u32(h, HIST_ULT_T, (uint32_t)time(NULL));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no he podido apuntar como fue la ultima recogida (%s)",
                 esp_err_to_name(err));
    }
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
        /* No sabemos que trae la tarjeta: hasta que un import completo lo
         * confirme, no se reescribe su JSON desde la NVS. */
        s_import_fallido = true;
        return false;
    }

    xSemaphoreTake(s_fich_mtx, portMAX_DELAY);
    /* Si venimos de un import fallido, al terminar bien conviene reexportar
     * aunque no haya apuntes nuevos, para reconciliar el JSON. */
    const bool estaba_fallido = s_import_fallido;

    char *buf = NULL;
    size_t len = 0;
    bool no_existe = false;
    if (!leer_json(&buf, &len, &no_existe)) {
        s_import_fallido = true;
        xSemaphoreGive(s_fich_mtx);
        return false;
    }
    if (no_existe) {
        s_import_fallido = false;   /* no hay JSON: no hay nada que proteger */
        xSemaphoreGive(s_fich_mtx);
        ESP_LOGI(TAG, "%s no existe: 0 nuevas (no es un error)", HIST_RUTA);
        apuntar_ultima(0);   /* la tarjeta se ha mirado: es una recogida de 0 */
        return true;
    }
    if (len == 0) {
        /* Un fichero vacio se trata como "no hay nada", no como tarjeta rota. */
        heap_caps_free(buf);
        s_import_fallido = false;
        xSemaphoreGive(s_fich_mtx);
        ESP_LOGW(TAG, "%s esta vacio: 0 nuevas", HIST_RUTA);
        apuntar_ultima(0);
        return true;
    }
    buf[len] = '\0';

    /* cJSON copia el texto que necesita, asi que el buffer se puede soltar ya. */
    cJSON *j = cJSON_Parse(buf);
    heap_caps_free(buf);
    if (j == NULL) {
        ESP_LOGW(TAG, "%s no es un JSON valido: no importo nada", HIST_RUTA);
        s_import_fallido = true;
        xSemaphoreGive(s_fich_mtx);
        return false;
    }
    /* Se entiende de HIST_VERSION_MIN a HIST_VERSION. La v1 (una tarjeta de
     * antes de las lapidas) entra igual: no trae la clave "borrados" y se lee
     * con la lista vacia, que es la verdad de lo que aquel firmware sabia. */
    const cJSON *jv = cJSON_GetObjectItemCaseSensitive(j, "v");
    const int v = cJSON_IsNumber(jv) ? jv->valueint : -1;
    if (v < HIST_VERSION_MIN || v > HIST_VERSION) {
        ESP_LOGW(TAG, "%s: version no soportada (v=%d, se entiende de %d a %d): no importo",
                 HIST_RUTA, v, HIST_VERSION_MIN, HIST_VERSION);
        cJSON_Delete(j);
        s_import_fallido = true;
        xSemaphoreGive(s_fich_mtx);
        return false;
    }

    int total = 0;
    /* Apuntes nuevos que NO se pudieron guardar en la NVS (I1, auditoria
     * 20-dic-2026). Si queda alguno, el importador devuelve false y NO reexporta
     * el JSON: reconstruirlo desde la NVS borraria de la tarjeta justo los
     * apuntes que fallaron, que es la unica copia que queda. */
    int fallos_nvs = 0;
    /* Lo que de verdad ha cambiado con las lapidas: una que no estaba en la NVS
     * o un apunte que se acaba de quitar de ella. Es lo que decide si se
     * reescribe el fichero; contar todas las leidas lo reescribia en cada
     * arranque, porque el JSON lleva tambien las de esta placa. */
    int novedades_borrados = 0;
    const cJSON *arr = NULL;
    const cJSON *it = NULL;

    /* ── Lapidas: LO PRIMERO, antes de sumar nada ──
     * El borrado de la otra placa tiene que valer aqui: se apunta (para que siga
     * viajando) y, si el apunte esta en la NVS de esta placa, se quita. Si solo
     * se saltara, esta placa lo conservaria y lo volveria a escribir en el JSON,
     * o sea que el borrado no llegaria nunca a la otra y volveria al cambiar la
     * tarjeta. Va ANTES de leer la NVS a proposito: esa lectura puede acabar en
     * la importacion unica de los CSV de la tarjeta, y para entonces las lapidas
     * ya tienen que estar apuntadas. */
    arr = cJSON_GetObjectItemCaseSensitive(j, "borrados");
    if (cJSON_IsArray(arr)) {
        int vistas = 0;
        cJSON_ArrayForEach(it, arr) {
            if (++vistas > HIST_BORRADOS_MAX) {
                ESP_LOGW(TAG, "mas de %d lapidas en el JSON: el resto se ignora",
                         HIST_BORRADOS_MAX);
                break;
            }
            const cJSON *jtipo = cJSON_GetObjectItemCaseSensitive(it, "tipo");
            if (!cJSON_IsString(jtipo) || jtipo->valuestring == NULL) continue;
            /* Tipo que no conocemos (otro firmware mas nuevo): se ignora, que es
             * lo unico que se puede hacer con el sin inventarse su historico. */
            const hist_lapida_tipo_t tipo = historicos_borrados_tipo(jtipo->valuestring);
            if (tipo == HIST_LAPIDA_TIPOS) continue;
            const uint32_t ep = epoch_de(it, "epoch");
            if (ep < 1000000000u) continue;          /* reloj sin poner en hora */
            /* Antes de anotar: lo que decide si hay algo nuevo que exportar. */
            const bool ya_estaba = historicos_borrados_esta(tipo, ep);
            historicos_borrados_anotar(tipo, ep);
            /* Los tres borrados devuelven true si han quitado el apunte de la
             * NVS de esta placa: eso tambien es novedad, aunque la lapida ya la
             * tuvieramos (el JSON tiene que dejar de llevarlo). */
            bool quitado_de_nvs = false;
            switch (tipo) {
                case HIST_LAPIDA_REPOSTAJE:      quitado_de_nvs = repostajes_borrar(ep); break;
                case HIST_LAPIDA_BOMBONA_COMPRA: quitado_de_nvs = bombonas_compra_borrar(ep); break;
                case HIST_LAPIDA_BOMBONA_CAMBIO: quitado_de_nvs = bombonas_cambio_borrar(ep); break;
                default: break;
            }
            if (!ya_estaba || quitado_de_nvs) ++novedades_borrados;
        }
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
            /* Borrado a mano: no vuelve. Es el caso que las lapidas existen
             * para tapar. */
            if (historicos_borrados_esta(HIST_LAPIDA_REPOSTAJE, ep)) continue;
            if (repostaje_en(&rep, ep)) continue;    /* ya estaba en la NVS */
            const uint32_t km = km_de(it);
            const float litros = float_de(it, "litros", 2000.0f);
            const float importe = float_de(it, "importe", 100000.0f);
            /* Lo mismo que rechazaria repostajes_apuntar(): sin ningun dato no
             * hay apunte que enseñar. */
            if (km == 0 && !(litros > 0.0f) && !(importe > 0.0f)) continue;
            char moneda[REPOSTAJE_MONEDA_MAX];
            texto_de(it, "moneda", moneda, sizeof moneda);
            if (!repostajes_apuntar(ep, km, litros, importe, moneda)) {
                ESP_LOGW(TAG, "repostaje del JSON no guardado en NVS; se reintentara");
                ++fallos_nvs;
                continue;
            }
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
            if (historicos_borrados_esta(HIST_LAPIDA_BOMBONA_COMPRA, ep)) continue;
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
            if (!bombonas_compra_apuntar(ep, cuantas, precio, moneda)) {
                ESP_LOGW(TAG, "compra del JSON no guardada en NVS; se reintentara");
                ++fallos_nvs;
                continue;
            }
            ++total;
        }
    }

    /* ── Cambios de bombona: la lista es de numeros sueltos ──
     * La lapida la mira bombonas_cambio_poner(), que es la otra puerta por la
     * que entra un cambio con fecha (y asi cualquier llamador futuro la ve). */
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
            bool fallo_nvs = false;
            if (bombonas_cambio_importar((uint32_t)v, &fallo_nvs)) {
                ++total;
            } else if (fallo_nvs) {
                ESP_LOGW(TAG, "cambio del JSON no guardado en NVS; se reintentara");
                ++fallos_nvs;
            }
        }
    }

    /* Si algun apunte fallo en NVS, se bloquea toda exportacion hasta que un
     * import posterior termine sin fallos; si no, el JSON de la tarjeta se
     * reconstruiria desde la NVS y perderia justo los que fallaron. */
    if (fallos_nvs > 0) {
        s_import_fallido = true;
        s_sucio = false;   /* anula avisos que hayan dejado los apuntes parciales */
    } else {
        s_import_fallido = false;
    }
    cJSON_Delete(j);
    xSemaphoreGive(s_fich_mtx);

    if (nuevas != NULL) *nuevas = total;
    /* Si alguno no llego a la NVS, NO se reexporta: el JSON de la tarjeta es la
     * unica copia de ese apunte y reescribirlo desde la NVS lo borraria. El
     * llamador recibe false y lo reintenta en el siguiente arranque o recarga.
     * Tampoco se apunta como "ultima recogida": no fue una recogida completa. */
    if (fallos_nvs > 0) {
        ESP_LOGW(TAG, "%d apunte(s) del JSON no se guardaron en NVS: no reexporto "
                      "%s para no borrarlos de la tarjeta (se reintentara)",
                 fallos_nvs, HIST_RUTA);
        return false;
    }
    /* Como fue ESTA recogida, para la linea de Ajustes -> Autocaravana. Va aqui
     * (y no dentro de los dos return de arriba) para que la recogida con
     * apuntes y la que no traia nada dejen el mismo rastro. Las lapidas no
     * cuentan como "apuntes": el numero que se enseña es el que devuelve
     * *nuevas, que es lo que el duenno pidio ver. */
    apuntar_ultima(total);
    /* Se reexporta solo si hay algo NUEVO que escribir: apuntes que faltaban, o
     * una lapida que no estaba en la NVS / un borrado que ha quitado algo de
     * ella. Si el fichero traia justo lo que esta placa ya sabia (lo normal en
     * cada arranque, porque el JSON lleva sus propias lapidas), no se toca: leer
     * la tarjeta no puede reescribirla sin motivo. */
    if (total > 0 || novedades_borrados > 0 || estaba_fallido) {
        ESP_LOGW(TAG, "importado de la tarjeta: %d apuntes nuevos, %d lapidas nuevas "
                      "o aplicadas", total, novedades_borrados);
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

/* ── La ultima recogida, tal cual, para la pantalla ──────────────────────── */

void historicos_sd_ultima(int *n, uint32_t *epoch)
{
    if (n != NULL) *n = 0;
    if (epoch != NULL) *epoch = 0;
    /* Sin namespace abierto no hay nada apuntado (nunca se ha leido la tarjeta
     * en esta placa, o la NVS se borro): se contesta el "--" sin mas. */
    nvs_handle_t h;
    if (nvs_open(HIST_ULT_NS, NVS_READONLY, &h) != ESP_OK) return;
    int32_t nv = 0;
    uint32_t tv = 0;
    if (nvs_get_i32(h, HIST_ULT_N, &nv) == ESP_OK && n != NULL) *n = (int)nv;
    if (nvs_get_u32(h, HIST_ULT_T, &tv) == ESP_OK && epoch != NULL) *epoch = tv;
    nvs_close(h);
}
