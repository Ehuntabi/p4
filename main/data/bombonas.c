#include "bombonas.h"

#include <string.h>
#include <time.h>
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
#include "portal/config_server_viaje.h"   /* viaje_apunta_evento(): diario del viaje */

static const char *TAG = "bombonas";
static const char *NVS_NS  = "bombonas";
static const char *NVS_KEY = "cambios";
static const char *NVS_KEY_COMPRAS = "compras";
static const char *NVS_KEY_IMPORT   = "importada";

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

/* Las COMPRAS tambien en la NVS (pedido del dueno, 06-dic-2026): la tarjeta
 * puede fallar o cambiarse, y el historico de compras no puede depender de
 * ella. Se guardan las MAX mas recientes y se mantienen ordenadas de la mas
 * nueva a la mas vieja, igual que la vista. 'importada' recuerda que ya se
 * volcaron a la NVS las que solo estaban en los CSV de la tarjeta. */
typedef struct {
    bombona_compra_t v[BOMBONAS_COMPRAS_MAX];
    uint8_t n;
} compras_nvs_t;
static compras_nvs_t s_compras;
static bool s_compras_importadas;

/* El reloj vale a partir de 2001; por debajo de eso aun no se ha puesto en hora. */
static bool hora_buena(time_t t) { return t >= 1000000000L; }

/* Guarda 'b' en la NVS. DEVUELVE el resultado (A2-05, auditoria del
 * 07-dic-2026): antes era void y solo dejaba un LOGW; bombonas_cambio()
 * devolvia true igualmente y la pantalla daba por guardado lo que la NVS
 * habia rechazado. Se mira el nvs_set_blob, no solo el commit:
 * en IDF 5.5.6 nvs_commit() es un no-op (la entrada se escribe ya en el set,
 * mismo aviso que en trip_computer.c). */
static esp_err_t guardar_nvs_locked(const bombonas_t *b)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no se ha guardado: %s", esp_err_to_name(err));
        return err;
    }
    /* Blob y no una clave por cambio: asi el guardado es atomico y no puede
     * quedarse a medias con la mitad de las fechas nuevas y la mitad viejas. */
    err = nvs_set_blob(h, NVS_KEY, b, sizeof(*b));
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGW(TAG, "no se ha guardado: %s", esp_err_to_name(err));
    nvs_close(h);
    return err;
}

void bombonas_init(void)
{
    /* Un corte entre los dos rename deja el CSV bueno en .bak: se recupera.
     * CON EL CERROJO DEL BUS (arbitraje de la SD del 12-dic-2026): son dos
     * stat/rename sobre la tarjeta y el datalogger ya puede estar escribiendo.
     * Se toma AQUI, antes que s_mtx y antes de que ninguna funcion de este
     * fichero tome el del bus (todas lo hacen despues de llamar a init). Si la
     * tarjeta esta ocupada se sigue: el dato bueno esta en la NVS y el .bak se
     * recupera en el proximo arranque. */
    if (camera_sd_bus_lock(1000)) {
        fs_publicar_recuperar(CSV_RUTA);
        fs_publicar_recuperar(CSV_CAMBIOS);
        camera_sd_bus_unlock();
    } else {
        ESP_LOGW(TAG, "SD ocupada: no he mirado si habia un .bak que devolver");
    }
    if (s_mtx == NULL) s_mtx = xSemaphoreCreateMutex();
    memset(&s, 0, sizeof(s));
    memset(&s_compras, 0, sizeof(s_compras));
    s_compras_importadas = false;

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
        size_t lenc = sizeof(s_compras);
        compras_nvs_t tmpc;
        if (nvs_get_blob(h, NVS_KEY_COMPRAS, &tmpc, &lenc) == ESP_OK &&
            lenc == sizeof(tmpc) && tmpc.n <= BOMBONAS_COMPRAS_MAX) {
            s_compras = tmpc;
        }
        uint8_t imp = 0;
        if (nvs_get_u8(h, NVS_KEY_IMPORT, &imp) == ESP_OK && imp) s_compras_importadas = true;
        nvs_close(h);
    }
    ESP_LOGI(TAG, "cambios de bombona guardados: %u; compras en NVS: %u%s",
             s.n, s_compras.n, s_compras_importadas ? "" : " (sin importar la tarjeta)");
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
    /* Se prepara el estado nuevo en una COPIA y solo se adopta si la NVS lo
     * acepta (A2-05, auditoria del 07-dic-2026). Si falla, en RAM sigue el
     * registro anterior -- la NVS es la verdad -- y no se escribe ni el CSV ni
     * el diario, que dirian lo contrario de lo que la pantalla contesta. */
    bombonas_t s_nuevo = s;
    if (s_nuevo.n == BOMBONAS_MAX) {
        /* Lleno: se va la mas antigua. Se pierde historia vieja, no la reciente. */
        memmove(&s_nuevo.cambios[0], &s_nuevo.cambios[1],
                sizeof(s_nuevo.cambios[0]) * (BOMBONAS_MAX - 1));
        s_nuevo.n--;
    }
    s_nuevo.cambios[s_nuevo.n++] = (uint32_t)ahora;
    const esp_err_t guardado = guardar_nvs_locked(&s_nuevo);
    if (guardado == ESP_OK) s = s_nuevo;
    xSemaphoreGive(s_mtx);
    if (guardado != ESP_OK) return false;

    /* Copia en la tarjeta, para poder llevarselo al ordenador. Es un extra: si
     * la SD esta ocupada o llena NO se deshace el apunte, que ya esta a salvo
     * en la NVS. */
    if (camera_sd_bus_lock(1000)) {
        struct stat st;
        mkdir(CSV_DIR, 0777);
        errno = 0;
        const bool existe = (stat(CSV_CAMBIOS, &st) == 0);
        if (!existe && errno != ENOENT) {
            ESP_LOGW(TAG, "stat %s fallo (%s): no copio el cambio a la tarjeta",
                     CSV_CAMBIOS, strerror(errno));
        } else {
            bool nuevo = (!existe || st.st_size == 0);
            FILE *f = fopen(CSV_CAMBIOS, "a");
            if (f) {
                bool ok = true;
                if (nuevo && fprintf(f, "fecha_hora,dias_de_la_anterior\n") < 0) ok = false;
                struct tm tm_l;
                localtime_r(&ahora, &tm_l);
                char cuando[20];
                strftime(cuando, sizeof(cuando), "%Y-%m-%d %H:%M:%S", &tm_l);
                /* La duracion que se apunta es la de la bombona que ACABA de
                 * terminar, no la de la que se pone: esa aun no ha durado nada. */
                if (s.n >= 2) {
                    double d = (double)(s.cambios[s.n - 1] - s.cambios[s.n - 2]) / 86400.0;
                    if (fprintf(f, "%s,%.1f\n", cuando, d) < 0) ok = false;
                } else {
                    if (fprintf(f, "%s,\n", cuando) < 0) ok = false;
                }
                if (fflush(f) != 0) ok = false;
                if (fclose(f) != 0) ok = false;
                if (!ok) ESP_LOGW(TAG, "la copia del cambio en %s quedo incompleta",
                                  CSV_CAMBIOS);
            } else {
                ESP_LOGW(TAG, "no puedo abrir %s para copiar el cambio", CSV_CAMBIOS);
            }
        }
        camera_sd_bus_unlock();
    }

    /* Y AL DIARIO DEL VIAJE, si hay uno abierto (pedido del dueno, 06-dic-2026):
     * un cambio de bombona es un evento del viaje como un repostaje o una
     * pernocta. Va DESPUES del CSV (con su cerrojo ya suelto) y es best-effort:
     * si la tarjeta esta ocupada se pierde la linea del diario, pero el cambio
     * ya esta a salvo en la NVS. */
    {
        char det[96];
        if (s.n >= 2 && s.cambios[s.n - 1] > s.cambios[s.n - 2]) {
            int d = (int)((s.cambios[s.n - 1] - s.cambios[s.n - 2]) / 86400);
            snprintf(det, sizeof det, "bombona nueva; la anterior duro %d dia%s",
                     d, d == 1 ? "" : "s");
        } else {
            snprintf(det, sizeof det, "bombona nueva (primera apuntada)");
        }
        viaje_apunta_evento("cambio_bombona", det);
    }

    ESP_LOGI(TAG, "cambio de bombona apuntado (van %u)", s.n);
    /* Copia en la tarjeta (bandera + tarea "hist_sd"): es lo que permite
     * llevarse el historico a otra placa cambiando la SD. */
    historicos_sd_pedir_exportar();
    return true;
}

/* Cambio con fecha DADA: lo usa la importacion de /sdcard/vehiculo/
 * historicos.json (historicos_sd.c) al cambiar la tarjeta de placa. Ver
 * bombonas.h. Mismo criterio que bombonas_cambio() en todo lo que importa:
 * fecha creible, se adopta solo si la NVS lo acepta (A2-05) y, si el anillo
 * esta lleno, se va el mas antiguo. La diferencia es que aqui la fecha no es
 * "ahora", asi que el apunte entra EN SU SITIO (el anillo va del mas viejo al
 * mas nuevo) en vez de al final. */
static bool cambio_poner_impl(uint32_t epoch, bool *fallo_nvs)
{
    if (!hora_buena((time_t)epoch)) return false;   /* sin fecha no ordena nada */
    /* Borrado a mano: no vuelve. Esta es la unica puerta por la que entra un
     * cambio con fecha de fuera (la importacion del historicos.json), asi que
     * la lapida se mira aqui y no en el que llama. */
    if (historicos_borrados_esta(HIST_LAPIDA_BOMBONA_CAMBIO, epoch)) return false;
    if (!s_mtx) bombonas_init();

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool ya = false;
    for (int i = 0; i < s.n; i++) {
        if (s.cambios[i] == epoch) { ya = true; break; }
    }
    bool puesto = false;
    if (!ya) {
        /* Se prepara en una COPIA y solo se adopta si la NVS lo acepta, igual
         * que bombonas_cambio(): si falla, la NVS manda y en RAM no se toca. */
        bombonas_t s_nuevo = s;
        bool cabe = true;
        if (s_nuevo.n == BOMBONAS_MAX) {
            /* Lleno: solo entra si es mas nueva que la mas antigua guardada. */
            if (epoch <= s_nuevo.cambios[0]) {
                cabe = false;
            } else {
                memmove(&s_nuevo.cambios[0], &s_nuevo.cambios[1],
                        sizeof(s_nuevo.cambios[0]) * (BOMBONAS_MAX - 1));
                s_nuevo.n--;
            }
        }
        if (cabe) {
            int pos = s_nuevo.n;
            while (pos > 0 && s_nuevo.cambios[pos - 1] > epoch) {
                s_nuevo.cambios[pos] = s_nuevo.cambios[pos - 1];
                pos--;
            }
            s_nuevo.cambios[pos] = epoch;
            s_nuevo.n++;
            if (guardar_nvs_locked(&s_nuevo) == ESP_OK) {
                s = s_nuevo;
                puesto = true;
            } else if (fallo_nvs) {
                /* Entraba en el anillo y ha sido la NVS la que no lo acepto:
                 * el importador no debe darlo por visto ni reexportar el JSON
                 * sin el (I1, auditoria 20-dic-2026). */
                *fallo_nvs = true;
            }
        }
    }
    xSemaphoreGive(s_mtx);

    if (puesto) {
        ESP_LOGI(TAG, "cambio de bombona importado de la tarjeta: epoch %lu (van %u)",
                 (unsigned long)epoch, s.n);
        historicos_sd_pedir_exportar();
    }
    return puesto;
}

bool bombonas_cambio_poner(uint32_t epoch)
{
    return cambio_poner_impl(epoch, NULL);
}

bool bombonas_cambio_importar(uint32_t epoch, bool *fallo_nvs)
{
    if (fallo_nvs) *fallo_nvs = false;
    return cambio_poner_impl(epoch, fallo_nvs);
}

/* Declaradas aqui porque se usan antes de definirse (estan junto a las lecturas
 * de CSV, mas abajo). */
static void cambio_csv_quitar_fila(uint32_t epoch);
static void compra_csv_quitar_fila(uint32_t epoch);

bool bombonas_cambio_borrar(uint32_t epoch)
{
    if (!s_mtx) bombonas_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool quitado = false;
    /* Se muta la COPIA y solo se adopta si la NVS la acepta (14-dic-2026;
    * antes se mutaba s y, si la NVS fallaba, la RAM quedaba sin el cambio
    * mientras la NVS lo conservaba: se veia borrado hasta reiniciar). */
    bombonas_t s_nuevo = s;
    for (int i = 0; i < s_nuevo.n; i++) {
        if (s_nuevo.cambios[i] != epoch) continue;
        for (int k = i; k + 1 < s_nuevo.n; k++) s_nuevo.cambios[k] = s_nuevo.cambios[k + 1];
        s_nuevo.n--;
        s_nuevo.cambios[s_nuevo.n] = 0;
        if (guardar_nvs_locked(&s_nuevo) == ESP_OK) {
            s = s_nuevo;
            quitado = true;
        }
        break;
    }
    xSemaphoreGive(s_mtx);
    if (quitado) {
        /* La LAPIDA: el CSV de cambios no se reimporta hoy, pero el apunte
         * borrado puede estar en la otra placa y volver con la tarjeta. */
        historicos_borrados_anotar(HIST_LAPIDA_BOMBONA_CAMBIO, epoch);
        cambio_csv_quitar_fila(epoch);   /* y su fila del diario de la tarjeta */
        ESP_LOGW(TAG, "cambio de bombona borrado: epoch %lu (quedan %u)",
                 (unsigned long)epoch, s.n);
    }
    /* Y que desaparezca del JSON de la tarjeta (si no, al cambiar de placa
     * resucitaria). */
    if (quitado) historicos_sd_pedir_exportar();
    return quitado;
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

/* ── Historial de COMPRAS (NVS + lectura UNA vez de los CSV de la SD) ───────
 * DESDE EL 06-DIC-2026 LAS COMPRAS TAMBIEN VIVEN EN LA NVS, igual que los
 * cambios: la tarjeta puede fallar o cambiarse y el historico no puede depender
 * de ella. Se guardan las BOMBONAS_COMPRAS_MAX mas recientes, de la mas nueva a
 * la mas vieja, y la primera vez tras actualizar se leen los CSV de la SD (el
 * del vehiculo y un bombonas.csv por viaje) para volcarlas a la NVS. A partir de
 * ahi la fuente es la NVS y la tarjeta solo se vuelve a leer si aquella
 * importacion no llego a completarse.
 *
 * OJO CON EL BLOB (A2-07, auditoria del 07-dic-2026): se guarda el struct
 * ENTERO con su tope, asi que tocar BOMBONAS_COMPRAS_MAX deja ilegible lo ya
 * guardado. Hoy no duele (40 filas, ~1 KB de los 16 KB de la NVS), pero quien
 * cambie el tope tiene que migrar o reimportar, no dar el historico por vacio. */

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

/* Lee un bombonas.csv y añade sus compras. Devuelve false si hubo un error REAL
 * de tarjeta (errno != ENOENT al abrir, o fallo a mitad de lectura); un fichero
 * que no esta NO es un error: aporta cero filas y se sigue.
 *
 * A2-01 (auditoria del 07-dic-2026): antes esto devolvia las filas leidas sin
 * distinguir "no hay fichero" de "no se ha podido leer", asi que una sola
 * lectura fallida marcaba la importacion como hecha PARA SIEMPRE y el historico
 * anterior a la actualizacion no llegaba nunca a la NVS.
 *
 * Tope de 400 lineas por fichero: un viaje normal tiene una o dos compras, y
 * con este tope un fichero corrupto (o el CSV de cambios, que puede ser mas
 * largo) no nos deja leyendo la tarjeta sin fin. El CSV de cambios se
 * descarta por la CABECERA (bombona_csv_cabecera), no por el nombre. */
static bool compras_de_csv(const char *ruta, bombonas_compras_t *o)
{
    FILE *f = fopen(ruta, "r");
    if (!f) {
        if (errno == ENOENT) return true;   /* no hay compras en esa carpeta */
        ESP_LOGW(TAG, "no puedo abrir %s (%s): la importacion no se da por hecha",
                 ruta, strerror(errno));
        return false;
    }

    /* 512 y no 256 (auditoria de memoria del 10-dic-2026): una linea larga se
     * partia en dos y la compra se perdia sin log, como ya pasaba en
     * repostajes. */
    char linea[512];
    bombona_csv_cabecera_t cab;
    bool hay_cab = false;
    int nlineas = 0;

    while (fgets(linea, sizeof linea, f) && nlineas++ < 400) {
        /* Cabecera al principio o en medio (csv_por_tipo la reescribe si la
         * cabina cambia los campos): se vuelve a leer y se sigue. */
        if (!strncmp(linea, "fecha_hora", 10)) {
            hay_cab = bombona_csv_cabecera(linea, &cab);
            continue;
        }
        if (!hay_cab) continue;
        bombona_compra_t c;
        if (!bombona_csv_fila(linea, &cab, &c)) continue;
        /* Borrado a mano: no vuelve aunque su fila siga en el bombonas.csv de un
         * viaje, que es lo que esta lectura recorre entera (ver
         * historicos_borrados.h). */
        if (historicos_borrados_esta(HIST_LAPIDA_BOMBONA_COMPRA, c.epoch)) continue;
        compra_poner(o, &c);
    }
    /* Una lectura cortada a mitad tampoco es "no habia compras": si la tarjeta
     * se cae, fgets devuelve NULL igual que en el fin de fichero. */
    bool ok = !ferror(f);
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        ESP_LOGW(TAG, "error leyendo %s: la importacion no se da por hecha", ruta);
    }
    return ok;
}

/* ── Compras en la NVS ───────────────────────────────────────────────────── */

static bool compra_igual(const bombona_compra_t *a, const bombona_compra_t *b)
{
    if (a->epoch != b->epoch || a->cuantas != b->cuantas) return false;
    if (strcmp(a->moneda, b->moneda) != 0) return false;
    float d = a->precio - b->precio;
    if (d < 0.0f) d = -d;
    return d < 0.005f;
}

/* Pone una compra en 'l' (con el cerrojo tomado). Devuelve false si ya estaba
 * (no duplica) o si no cabe por ser mas vieja que la ultima guardada. */
static bool compra_nvs_poner(compras_nvs_t *l, const bombona_compra_t *c)
{
    for (int i = 0; i < l->n; i++) {
        if (compra_igual(&l->v[i], c)) return false;
    }
    int pos;
    if (l->n < BOMBONAS_COMPRAS_MAX)        pos = l->n++;
    else if (c->epoch > l->v[BOMBONAS_COMPRAS_MAX - 1].epoch)
        pos = BOMBONAS_COMPRAS_MAX - 1;
    else return false;

    l->v[pos] = *c;
    while (pos > 0 && l->v[pos].epoch > l->v[pos - 1].epoch) {
        bombona_compra_t t = l->v[pos];
        l->v[pos]     = l->v[pos - 1];
        l->v[pos - 1] = t;
        pos--;
    }
    return true;
}

/* Quita del CSV del vehiculo la fila de esa compra (fecha al principio). Se
 * reescribe en .tmp y se renombra, como en repostajes. */
/* Quita del CSV [ruta] la fila que empieza por la fecha de ese epoch. Se
 * reescribe a .tmp y se publica con fs_publicar_tmp (el rename de FatFs NO pisa
 * el destino; ver fs_publicar.h). Lo usan las COMPRAS (bombonas.csv) y los
 * CAMBIOS (bombonas_cambios.csv): antes el cambio no llamaba a esto y su fila
 * se quedaba en la tarjeta aunque desapareciera del historico (11-dic-2026). */
static void csv_quitar_fila_de(const char *ruta, uint32_t epoch)
{
    if (!ruta) return;
    char fecha[24];
    time_t t = (time_t)epoch;
    struct tm tm_l;
    if (!localtime_r(&t, &tm_l)) return;
    if (!strftime(fecha, sizeof fecha, "%Y-%m-%d %H:%M:%S", &tm_l)) return;

    char tmp[96];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", ruta) >= (int)sizeof tmp) return;

    if (!camera_sd_bus_lock(3000)) return;
    FILE *in = fopen(ruta, "r");
    if (!in) { camera_sd_bus_unlock(); return; }
    FILE *out = fopen(tmp, "w");
    if (!out) { fclose(in); camera_sd_bus_unlock(); return; }
    char linea[512];
    bool quitada = false;
    while (fgets(linea, sizeof linea, in)) {
        if (!quitada && strncmp(linea, fecha, strlen(fecha)) == 0) { quitada = true; continue; }
        fputs(linea, out);
    }
    /* No publicar el prefijo leido si la lectura se corto (auditoria SD del
     * 20-dic-2026, I2). */
    bool lectura_ok = !ferror(in);
    if (fclose(in) != 0) lectura_ok = false;
    bool ok = lectura_ok && (fflush(out) == 0);
    if (fclose(out) != 0) ok = false;
    if (!lectura_ok) ESP_LOGE(TAG, "error leyendo %s; no publico el borrado", ruta);
    bool publicada = false;
    if (ok && quitada) {
        const fs_pub_resultado_t pub = fs_publicar_tmp(tmp, ruta);
        publicada = (pub == FS_PUB_OK);
        if (!publicada)
            ESP_LOGE(TAG, "la fila NO se ha podido quitar de %s: %s", ruta,
                     fs_publicar_texto(pub));
    } else {
        remove(tmp);
    }
    camera_sd_bus_unlock();
    /* Solo se dice "quitada" si de verdad se publico (antes se decia aunque el
     * rename hubiera fallado: arbitraje del 11-dic-2026). */
    if (quitada && publicada) ESP_LOGW(TAG, "fila %s quitada de %s", fecha, ruta);
    else if (quitada) ESP_LOGE(TAG, "la fila %s SIGUE en %s", fecha, ruta);
}

static void compra_csv_quitar_fila(uint32_t epoch)
{
    csv_quitar_fila_de(CSV_RUTA, epoch);
}

static void cambio_csv_quitar_fila(uint32_t epoch)
{
    csv_quitar_fila_de(CSV_CAMBIOS, epoch);
}

static esp_err_t guardar_compras_locked(const compras_nvs_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, NVS_KEY_COMPRAS, c, sizeof(*c));
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGW(TAG, "compras no guardadas en NVS: %s", esp_err_to_name(err));
    nvs_close(h);
    return err;
}

void bombonas_compras_copia(bombonas_compras_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!s_mtx) bombonas_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    /* s_compras es el blob tal cual se guarda en la NVS (n es uint8_t); el tipo
     * publico lleva ademas total y sd_ok. Se copia campo a campo. */
    out->n = s_compras.n;
    out->total = s_compras.n;
    out->sd_ok = s_compras_importadas;
    memcpy(out->v, s_compras.v, sizeof out->v);
    xSemaphoreGive(s_mtx);
}

bool bombonas_compra_tiene(uint32_t epoch)
{
    if (!s_mtx) bombonas_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool esta = false;
    for (int i = 0; i < s_compras.n && !esta; i++) {
        if (s_compras.v[i].epoch == epoch) esta = true;
    }
    xSemaphoreGive(s_mtx);
    return esta;
}

bool bombonas_compra_apuntar(uint32_t epoch, unsigned cuantas, float precio,
                             const char *moneda)
{
    /* Sin fecha buena no se apunta: una compra sin dia estropearia el orden y
     * no se podria enseñar. El apunte de la tarjeta ya se guardo igualmente. */
    if (epoch < 1000000000u) return true;
    /* Lapida: mismo motivo que en repostajes_apuntar(). El portal entra por
     * esta puerta sin pasar por los CSV, y un reintento suyo no puede resucitar
     * una compra que se borro a mano. */
    if (historicos_borrados_esta(HIST_LAPIDA_BOMBONA_COMPRA, epoch)) return true;
    if (cuantas < 1 || cuantas > 99) cuantas = 1;
    if (!(precio >= 0.0f) || precio > 100000.0f) precio = 0.0f;
    if (!s_mtx) bombonas_init();

    bombona_compra_t c;
    memset(&c, 0, sizeof c);
    c.epoch   = epoch;
    c.cuantas = (uint16_t)cuantas;
    c.precio  = precio;
    if (moneda) {
        size_t k = 0;
        for (const char *p = moneda; *p && k < sizeof(c.moneda) - 1; p++) {
            char ch = *p;
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9')) c.moneda[k++] = ch;
        }
        c.moneda[k] = 0;
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    /* Copia y solo se adopta si la NVS acepta el blob (auditoria SD del
     * 20-dic-2026, I1). */
    compras_nvs_t nuevo = s_compras;
    const bool nueva = compra_nvs_poner(&nuevo, &c);
    bool guardado_ok = true;
    int en_nvs = s_compras.n;
    if (nueva) {
        guardado_ok = (guardar_compras_locked(&nuevo) == ESP_OK);
        if (guardado_ok) {
            s_compras = nuevo;
            en_nvs = s_compras.n;
        } else {
            ESP_LOGE(TAG, "no se ha podido guardar la compra nueva en NVS; "
                          "no se adopta en RAM");
        }
    }
    xSemaphoreGive(s_mtx);

    if (nueva && guardado_ok) {
        ESP_LOGI(TAG, "compra de bombona guardada en NVS: %u uds, %.2f %s (%d en total)",
                 cuantas, (double)precio, c.moneda, en_nvs);
        /* Copia en la tarjeta (bandera + tarea "hist_sd"): es lo que permite
         * llevarse el historico a otra placa cambiando la SD. */
        historicos_sd_pedir_exportar();
    }
    return guardado_ok;
}

/* Lee la tarjeta UNA vez, para pasar a la NVS las compras que solo estaban en
 * los CSV (viajes e historial del vehiculo). Devuelve true si TODA la lectura
 * salio bien; 'tmp' recibe lo encontrado (aunque sea a medias: lo leido se
 * volca igual, la marca de "importada" es lo que no se pone). */
static bool importar_compras_de_la_sd(bombonas_compras_t *tmp)
{
    const datalogger_sd_estado_t est = datalogger_sd_estado();
    if (est == DL_SD_NO_MONTADA || est == DL_SD_SOLTADA ||
        est == DL_SD_FALLOS) return false;   /* A2-01: tarjeta que falla, no se marca */
    if (!camera_sd_bus_lock(3000)) {
        ESP_LOGW(TAG, "SD ocupada: no importo las compras de la tarjeta");
        return false;
    }
    sd_reader_abrir();   /* que "Soltar tarjeta" no la desmonte a mitad */

    bool ok = compras_de_csv(CSV_RUTA, tmp);

    DIR *d = sd_opendir(VIAJES_DIR);
    if (!d) {
        /* "no hay viajes" (ENOENT) no es un error; que la tarjeta no deje ni
         * abrir el directorio, si: con la marca puesta no se reintentaria. */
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
            char ruta[320];
            snprintf(ruta, sizeof ruta, VIAJES_DIR "/%s/bombonas.csv", e->d_name);
            struct stat st;
            if (stat(ruta, &st) != 0) {
                /* que el fichero desaparezca entre readdir y stat es normal;
                 * un EIO de la tarjeta no, y antes se saltaba en silencio. */
                if (errno != ENOENT) {
                    ESP_LOGW(TAG, "no puedo mirar %s (%s): la importacion no se da por hecha",
                             ruta, strerror(errno));
                    ok = false;
                }
                continue;
            }
            if (S_ISREG(st.st_mode)) {
                if (!compras_de_csv(ruta, tmp)) ok = false;
            }
        }
        sd_closedir(d);
    }

    sd_reader_cerrar();
    camera_sd_bus_unlock();
    return ok;
}

void bombonas_compras_cargar(bombonas_compras_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!s_mtx) bombonas_init();

    /* SI LA NVS ESTA VACIA, SE MIRA LA TARJETA AUNQUE LA IMPORTACION YA ESTE
     * MARCADA (10-dic-2026). El dueño vio que la compra del 30-10 no salia: la
     * importacion se hace UNA vez y aquella vez el viaje todavia no estaba en la
     * tarjeta, asi que su apunte no entro nunca. Mientras no haya nada que
     * borrar, volver a leer es inofensivo (los duplicados los filtra
     * compra_nvs_poner); en cuanto haya compras, no se toca. */
    bool sd_ok = true;
    bool guardado_ok = true;
    if (s_compras.n == 0) {
        int nuevas = 0;
        if (!bombonas_compras_reimportar(&nuevas)) sd_ok = false;
    }

    if (!s_compras_importadas) {
        /* Primera vez tras actualizar (o la NVS se quedo a medias): volcar a la
         * NVS lo que ya hubiera en los CSV. A partir de ahi la fuente es la NVS
         * y la pantalla funciona aunque la tarjeta falle o se cambie. */
        bombonas_compras_t tmp;
        memset(&tmp, 0, sizeof tmp);
        if (!importar_compras_de_la_sd(&tmp)) sd_ok = false;

        xSemaphoreTake(s_mtx, portMAX_DELAY);
        /* Copia y solo se adopta si la NVS la acepta (auditoria SD del
         * 20-dic-2026, I1). */
        compras_nvs_t nuevo = s_compras;
        bool nuevas = false;
        for (int i = 0; i < tmp.n; i++) {
            if (compra_nvs_poner(&nuevo, &tmp.v[i])) nuevas = true;
        }
        if (nuevas) {
            guardado_ok = (guardar_compras_locked(&nuevo) == ESP_OK);
            if (guardado_ok) s_compras = nuevo;
            else ESP_LOGW(TAG, "no se ha podido guardar la importacion de compras "
                               "en NVS; no se adopta y se reintentara");
        }
        int en_nvs = s_compras.n;
        if (sd_ok && guardado_ok) {
            nvs_handle_t h;
            if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
                if (nvs_set_u8(h, NVS_KEY_IMPORT, 1) == ESP_OK) nvs_commit(h);
                nvs_close(h);
            }
            s_compras_importadas = true;
        }
        xSemaphoreGive(s_mtx);

        if (sd_ok && guardado_ok) {
            ESP_LOGI(TAG, "compras importadas de la tarjeta a la NVS: %d leidas, "
                     "%d en la NVS", tmp.n, en_nvs);
        } else if (!guardado_ok) {
            ESP_LOGW(TAG, "importacion de compras NO marcada: la NVS no la pudo "
                     "guardar (%d leidas, %d en la NVS); se reintenta al abrir "
                     "el historico", tmp.n, en_nvs);
        } else {
            /* Lo leido ya esta en la NVS, pero la marca NO se pone: la proxima
             * apertura del historico vuelve a intentarlo (los duplicados los
             * filtra compra_nvs_poner). */
            ESP_LOGW(TAG, "importacion de compras NO marcada: la tarjeta no se ha "
                     "podido leer entera (%d leidas, %d en la NVS); se reintenta al "
                     "abrir el historico", tmp.n, en_nvs);
        }
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    out->n     = s_compras.n;
    out->total = s_compras.n;
    if (out->n > 0) {
        memcpy(out->v, s_compras.v, sizeof(bombona_compra_t) * (size_t)out->n);
    }
    xSemaphoreGive(s_mtx);
    /* false: no se pudo leer la tarjeta o guardar la importacion en NVS. */
    out->sd_ok = sd_ok && guardado_ok;
}

bool bombonas_compra_borrar(uint32_t epoch)
{
    if (!s_mtx) bombonas_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool quitado = false;
    /* Igual que el borrado de cambios (14-dic-2026): copia, guarda en NVS y
     * solo entonces se adopta; antes se mutaba s_compras y se ignoraba el
     * resultado del guardado, asi que un fallo de NVS dejaba RAM y NVS
     * distintas hasta reiniciar. */
    compras_nvs_t nuevo = s_compras;
    for (int i = 0; i < nuevo.n; i++) {
        if (nuevo.v[i].epoch != epoch) continue;
        for (int k = i; k + 1 < nuevo.n; k++) nuevo.v[k] = nuevo.v[k + 1];
        nuevo.n--;
        memset(&nuevo.v[nuevo.n], 0, sizeof nuevo.v[0]);
        if (guardar_compras_locked(&nuevo) == ESP_OK) {
            s_compras = nuevo;
            quitado = true;
        }
        break;
    }
    xSemaphoreGive(s_mtx);
    if (quitado) {
        /* La LAPIDA va la primera: si la compra sigue en el bombonas.csv de un
         * viaje (que no se toca aqui), sin esto volveria en cuanto la NVS se
         * quede vacia o la tarjeta cambie de placa. */
        historicos_borrados_anotar(HIST_LAPIDA_BOMBONA_COMPRA, epoch);
        compra_csv_quitar_fila(epoch);
        ESP_LOGW(TAG, "compra de bombona borrada: epoch %lu (quedan %u)",
                 (unsigned long)epoch, (unsigned)s_compras.n);
        /* Y que desaparezca del JSON de la tarjeta (si no, al cambiar de placa
         * resucitaria). */
        historicos_sd_pedir_exportar();
    }
    return quitado;
}

bool bombonas_compras_reimportar(int *nuevas)
{
    if (nuevas) *nuevas = 0;
    if (!s_mtx) bombonas_init();

    bombonas_compras_t tmp;
    memset(&tmp, 0, sizeof tmp);
    const bool sd_ok = importar_compras_de_la_sd(&tmp);
    if (!sd_ok) {
        ESP_LOGW(TAG, "reimportar: la tarjeta no se ha podido leer entera");
        return false;
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    compras_nvs_t nuevo = s_compras;
    int anadidas = 0;
    for (int i = 0; i < tmp.n; i++) {
        if (compra_nvs_poner(&nuevo, &tmp.v[i])) anadidas++;
    }
    bool guardado_ok = true;
    if (anadidas) {
        guardado_ok = (guardar_compras_locked(&nuevo) == ESP_OK);
        if (guardado_ok) s_compras = nuevo;
        else ESP_LOGW(TAG, "reimportar: la NVS no ha podido guardar las compras nuevas");
    }
    xSemaphoreGive(s_mtx);

    if (nuevas) *nuevas = anadidas;
    if (!guardado_ok) return false;
    ESP_LOGI(TAG, "reimportar compras: %d leidas de la tarjeta, %d nuevas en la NVS",
             tmp.n, anadidas);
    return true;
}
