/* historicos_borrados.c — la lista de lapidas, en la NVS. Ver el .h.
 *
 * Namespace propio ("hist_del") y una clave POR TIPO ("repostajes", "compras",
 * "cambios"): borrar o reescribir uno de esos blobs no puede dejar a medias los
 * otros dos, y cada uno son 260 B de los 16 KB de la NVS (3 x 64 epochs + los
 * contadores). Un unico blob con los tres ahorraria 8 B de cabecera y obligaria
 * a reescribir los tres en cada dedazo: no compensa.
 *
 * Se adopta el estado nuevo en RAM solo si la NVS lo acepta (mismo criterio que
 * A2-05 en bombonas.c): si la NVS rechaza el guardado, la memoria no puede
 * decir que el borrado esta apuntado cuando no lo esta.
 */
#include "historicos_borrados.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "hist_borrados";
static const char *NVS_NS = "hist_del";

/* Una clave por tipo, en el orden del enum. Claves cortas porque la NVS no
 * admite mas de 15 caracteres y aqui se leen a mano en nvs_tool. */
static const char *const NVS_CLAVES[HIST_LAPIDA_TIPOS] = {
    "repostajes", "compras", "cambios",
};

/* De la mas NUEVA a la mas vieja: la ultima es la que se tira al llenarse, y
 * enseñar la lista en el orden en que se borro hace legible el log. */
typedef struct {
    uint32_t epoch[HIST_LAPIDAS_POR_TIPO];
    uint8_t  n;
} lapidas_t;

static lapidas_t s[HIST_LAPIDA_TIPOS];   /* indexado por hist_lapida_tipo_t */
static SemaphoreHandle_t s_mtx;
static bool s_cargadas;

/* El reloj vale a partir de 2001; por debajo de eso la fecha no identifica nada
 * y una lapida con epoch 0 no protegeria de ninguna resurreccion. */
static bool hora_buena(uint32_t epoch) { return epoch >= 1000000000u; }

static int tipo_valido(hist_lapida_tipo_t tipo)
{
    return (int)tipo >= 0 && (int)tipo < HIST_LAPIDA_TIPOS;
}

/* Guarda la lista de UN tipo y, solo si la NVS lo acepta, la adopta en RAM. */
static bool guardar_locked(hist_lapida_tipo_t tipo, const lapidas_t *nueva)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        /* Blob y no una clave por lapida: el guardado es atomico (nvs_commit es
         * un no-op en IDF 5.5.6, la entrada se escribe ya en el set) y no se
         * puede quedar con la mitad de los borrados dentro. */
        err = nvs_set_blob(h, NVS_CLAVES[tipo], nueva, sizeof *nueva);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no se ha guardado la lapida de %s: %s",
                 historicos_borrados_nombre(tipo), esp_err_to_name(err));
        return false;
    }
    s[tipo] = *nueva;
    return true;
}

static void cargar_locked(void)
{
    /* Aunque falle la lectura se da por cargado: si no, cada importacion
     * volveria a abrir la NVS para nada. Lo que se pierde es el contenido, y de
     * eso se avisa abajo con lo que significa. */
    s_cargadas = true;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;

    int total = 0;
    for (int t = 0; t < HIST_LAPIDA_TIPOS; t++) {
        lapidas_t tmp;
        memset(&tmp, 0, sizeof tmp);
        size_t len = sizeof tmp;
        const esp_err_t e = nvs_get_blob(h, NVS_CLAVES[t], &tmp, &len);
        if (e == ESP_ERR_NVS_NOT_FOUND) continue;     /* primera vez: vacia */
        if (e != ESP_OK || len != sizeof tmp || tmp.n > HIST_LAPIDAS_POR_TIPO) {
            /* Un blob de otro firmware (o a medio escribir) leido como este
             * struct seria basura: se descarta y se dice lo que eso deja
             * abierto. */
            ESP_LOGW(TAG, "la NVS de lapidas (%s) no encaja (%s, %u B): se "
                          "descarta; los apuntes borrados que sigan en el CSV de "
                          "un viaje podrian volver",
                     NVS_CLAVES[t], esp_err_to_name(e), (unsigned)len);
            continue;
        }
        s[t] = tmp;
        total += tmp.n;
    }
    nvs_close(h);
    if (total > 0) ESP_LOGI(TAG, "lapidas guardadas en la NVS: %d", total);
}

static void asegurar(void)
{
    if (s_mtx == NULL) s_mtx = xSemaphoreCreateMutex();
    if (s_mtx == NULL) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (!s_cargadas) cargar_locked();
    xSemaphoreGive(s_mtx);
}

void historicos_borrados_init(void)
{
    asegurar();
}

void historicos_borrados_anotar(hist_lapida_tipo_t tipo, uint32_t epoch)
{
    if (!tipo_valido(tipo) || !hora_buena(epoch)) return;
    asegurar();
    if (s_mtx == NULL) return;

    bool ya = false;
    bool guardada = true;
    bool rechazada = false;
    uint32_t descartada = 0;
    int quedan = 0;

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (int i = 0; i < s[tipo].n; i++) {
        if (s[tipo].epoch[i] == epoch) { ya = true; break; }
    }
    if (!ya) {
        lapidas_t nueva = s[tipo];
        bool cabe = true;
        if (nueva.n == HIST_LAPIDAS_POR_TIPO) {
            /* Llena. La lista va de la mas nueva a la mas vieja, asi que la
             * ultima es la mas antigua guardada. LA POLITICA ES DESCARTAR LA MAS
             * ANTIGUA: si la que llega no es mas nueva que esa (epoch <=
             * ultima), la mas antigua del conjunto es la que llega, y se
             * descarta ella sin tocar la lista. Tirar una guardada mas nueva
             * para meter esta dejaria sin proteger un borrado mas reciente, que
             * es justo el que interesa conservar. */
            if (epoch <= nueva.epoch[nueva.n - 1]) {
                cabe = false;
                rechazada = true;
            } else {
                descartada = nueva.epoch[nueva.n - 1];
                nueva.n--;
            }
        }
        if (cabe) {
            /* De la mas nueva a la mas vieja: se busca el hueco desde el final. */
            int pos = nueva.n;
            while (pos > 0 && nueva.epoch[pos - 1] < epoch) {
                nueva.epoch[pos] = nueva.epoch[pos - 1];
                pos--;
            }
            nueva.epoch[pos] = epoch;
            nueva.n++;
            guardada = guardar_locked(tipo, &nueva);
        }
    }
    quedan = s[tipo].n;
    xSemaphoreGive(s_mtx);

    if (descartada != 0) {
        /* La consecuencia va en el mismo mensaje a proposito: el que lea el log
         * tiene que saber que desde aqui hay un borrado que ya no se protege. */
        ESP_LOGW(TAG, "lapidas de %s llenas (%d): descarto la mas antigua (%lu). "
                      "Si ese apunte sigue en el CSV de un viaje, podria resucitar",
                 historicos_borrados_nombre(tipo), HIST_LAPIDAS_POR_TIPO,
                 (unsigned long)descartada);
    }
    if (rechazada) {
        /* La lista esta llena y esta lapida es mas vieja que todas: se descarta
         * ella. Se avisa porque es un borrado que se queda sin proteger. */
        ESP_LOGW(TAG, "lapidas de %s llenas (%d): la nueva (%lu) no es mas nueva "
                      "que la mas antigua guardada; se descarta ella. Si ese apunte "
                      "sigue en el CSV de un viaje, podria resucitar",
                 historicos_borrados_nombre(tipo), HIST_LAPIDAS_POR_TIPO,
                 (unsigned long)epoch);
    }
    if (!ya && !guardada) {
        ESP_LOGW(TAG, "no he podido guardar la lapida de %s epoch %lu: si su fila "
                      "sigue en el CSV de un viaje, podria resucitar",
                 historicos_borrados_nombre(tipo), (unsigned long)epoch);
    } else if (!ya && !rechazada) {
        ESP_LOGI(TAG, "lapida apuntada: %s epoch %lu (%d de %d)",
                 historicos_borrados_nombre(tipo), (unsigned long)epoch, quedan,
                 HIST_LAPIDAS_POR_TIPO);
    }
}

bool historicos_borrados_esta(hist_lapida_tipo_t tipo, uint32_t epoch)
{
    if (!tipo_valido(tipo) || !hora_buena(epoch)) return false;
    asegurar();
    if (s_mtx == NULL) return false;

    bool esta = false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (int i = 0; i < s[tipo].n; i++) {
        if (s[tipo].epoch[i] == epoch) { esta = true; break; }
    }
    xSemaphoreGive(s_mtx);
    return esta;
}

int historicos_borrados_lista(hist_lapida_tipo_t tipo, uint32_t *out, int max)
{
    if (!tipo_valido(tipo) || out == NULL || max <= 0) return 0;
    asegurar();
    if (s_mtx == NULL) return 0;

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const int n = (s[tipo].n < (unsigned)max) ? (int)s[tipo].n : max;
    memcpy(out, s[tipo].epoch, sizeof(out[0]) * (size_t)n);
    xSemaphoreGive(s_mtx);
    return n;
}

const char *historicos_borrados_nombre(hist_lapida_tipo_t tipo)
{
    switch (tipo) {
        case HIST_LAPIDA_REPOSTAJE:      return "repostaje";
        case HIST_LAPIDA_BOMBONA_COMPRA: return "bombona_compra";
        case HIST_LAPIDA_BOMBONA_CAMBIO: return "bombona_cambio";
        default:                         return "?";
    }
}

hist_lapida_tipo_t historicos_borrados_tipo(const char *nombre)
{
    if (nombre == NULL) return HIST_LAPIDA_TIPOS;
    for (int t = 0; t < HIST_LAPIDA_TIPOS; t++) {
        if (strcmp(nombre, historicos_borrados_nombre((hist_lapida_tipo_t)t)) == 0) {
            return (hist_lapida_tipo_t)t;
        }
    }
    return HIST_LAPIDA_TIPOS;
}
