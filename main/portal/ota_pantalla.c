/* ota_pantalla.c — servidor de actualizacion OTA para las DOS pantallas
 * (cabina5 = 5") desde la P4. La de 3,5" salio del producto el 4-nov-2026.
 *
 * POR QUE ESTA AQUI Y NO EN CADA CABINA: la P4 es la que tiene la tarjeta SD y
 * el portal Wi-Fi del que ya se sirven los .tar y la OTA de la propia P4. Las
 * cabinas solo tienen que pedir el .bin y escribirlo en su particion de OTA;
 * guardar los dos firmwares en la P4 permite actualizar las dos pantallas desde
 * el movil sin sacar ninguna del sitio.
 *
 * REPARTO DE SERVIDORES (ver config_server.c):
 *   - /api/pantalla/info va en el httpd LIGERO (80), como /api/state: es lo que
 *     se pide al entrar en la pantalla de actualizacion.
 *   - /pantallas (la pagina para el movil), /api/pantalla/bin y
 *     /api/pantalla/subir van en el PESADO (8081), como /ota y los .tar: mover
 *     2-4 MB por Wi-Fi no puede dejar mudo el portal.
 *
 * NADA de ESP_ERROR_CHECK en los caminos de datos: un abort en la tarea del
 * httpd se lleva por delante el portal entero (y con la cabina a medias).
 */
#include "ota_pantalla.h"
#include "config_server_internal.h"   /* REQUIRE_AUTH y html_escape */
#include "camera.h"                   /* camera_sd_bus_lock y sd_reader_* */
#include "victron_ble.h"               /* victron_ble_escanear() durante el envio */
#include "datalogger.h"               /* datalogger_sd_montada */
#include "sd_safe.h"                  /* sd_mkdir con el cerrojo de la SD dentro */
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"              /* esp_vfs_fat_info: hueco libre real */
#include "mbedtls/sha256.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <unistd.h>                   /* fsync */
#include <sys/stat.h>

static const char *TAG = "ota_pantalla";

/* Los dos modelos del contrato. El nombre es el `project_name` del binario y
 * tambien el nombre del fichero: asi no hay una tabla de traduccion que se
 * pueda quedar desfasada (si el .bin se llama cabina5.bin, su project_name
 * TIENE que ser "cabina5", y la validacion de la subida lo exige). */
typedef struct {
    const char *nombre;   /* project_name y nombre del fichero, sin adornos */
    const char *ruta;
    const char *titulo;   /* lo que se lee en la pagina /pantallas */
} pantalla_modelo_t;

#define PANTALLA_DIR "/sdcard/firmware"

/* SOLO LA DE 5" (4-nov-2026). La pantalla de 3,5" salio del manual y del
 * producto, asi que su bloque desaparece de esta pagina: ofrecer una
 * actualizacion para una pantalla que ya no se monta solo confunde (y el video
 * del manual la enseñaba). Si algun dia vuelve, se anade otra linea aqui. */
static const pantalla_modelo_t s_modelos[] = {
    { "cabina5",  PANTALLA_DIR "/cabina5.bin",  "Pantalla de 5\""   },
};
#define PANTALLA_NUM_MODELOS (sizeof(s_modelos) / sizeof(s_modelos[0]))

/* Tope del contrato: 0x3F0000 = 4.128.768 bytes. Es el tamano que cabe de
 * sobra en una particion de app de las cabinas y el que el cliente espera.
 * Un .bin mayor se rechaza ANTES de escribir nada en la tarjeta. */
#define PANTALLA_MAX_BYTES 0x3F0000u

/* Primeros 112 bytes del .bin: cabecera de imagen (24 B) + cabecera del primer
 * segmento (8 B) + esp_app_desc_t hasta el final de project_name. En 0x20 esta
 * el magic 0xABCD5432, en 0x30 el campo version y en 0x50 project_name. */
#define PANTALLA_CABECERA 0x70u

/* Version devuelta al cliente: el contrato pide 16 bytes del campo (el campo
 * real de esp_app_desc_t son 32, pero 16 sobran para "vX.Y"). */
#define PANTALLA_VER_N 17

/* 64 KB y no 4 (17-oct-2026): sirviendo de 4 en 4 KB, CADA trozo cogia el
 * cerrojo de la SD y hacia un httpd_send, y la descarga de una pantalla se iba a
 * ~20 KB/s (medido: 2,2 MB en mas de 100 s, y el cliente acababa cortando por
 * timeout). Con 64 KB son 34 trozos y el cerrojo se coge una vez por trozo. */
#define PANTALLA_CHUNK  (64 * 1024)
#define PANTALLA_ESPERAS 4
/* Subir 4 MB por el AP puede tardar; 10 min cubren una subida lenta legitima
 * sin dejar la tarea del httpd colgada para siempre con un cliente que gotea. */
#define PANTALLA_PLAZO_US (10LL * 60LL * 1000000LL)

/* A4-04, auditoria del 29-nov-2026: plazo TOTAL del serve del .bin. La espera
 * por trozo son 90 s de send_wait_timeout por 4 reintentos; sin un tope total,
 * un cliente que no lee dejaba el BLE parado, el mutex de RAM tomado y el 8081
 * mudo durante minutos. 5 min desde el primer byte cubren la descarga mas
 * lenta que se ha medido y cortan al que no lee ("cliente no lee" en el log). */
#define PANTALLA_SERVE_PLAZO_US (5LL * 60LL * 1000000LL)

/* ── Regla PURA de validacion del .bin ──────────────────────────────────────
 *
 * Esta funcion no toca HTTP, ni la SD, ni la NVS: solo mira bytes. El test de
 * host (test/test_pantalla_fw.sh) EXTRAE este texto del fuente y lo compila con
 * gcc, igual que test_viaje_dueno.sh hace con las reglas del viaje. Asi lo que
 * se prueba es el codigo que corre en la placa, no una copia que se queda
 * vieja.
 *
 * Devuelve true y deja la version en ver[] solo si:
 *   - hay al menos PANTALLA_CABECERA bytes de cabecera,
 *   - el tamano total es razonable (entre la cabecera y bytes_max),
 *   - el magic de esp_app_desc_t (0xABCD5432) esta en el offset 0x20,
 *   - project_name es EXACTAMENTE el modelo pedido (NUL dentro del campo),
 *   - version empieza por 'v' y es ASCII imprimible.
 */
static bool pantalla_fw_valido(const uint8_t *cab, size_t cab_n, size_t bytes,
                               size_t bytes_max, const char *modelo,
                               char *ver, size_t ver_n)
{
    /* Offsets ABSOLUTOS dentro del .bin, no dentro del struct: un firmware de
     * ESP-IDF empieza por esp_image_header_t (24 B) y el primer
     * esp_image_segment_header_t (8 B), asi que el esp_app_desc_t cae en 0x20
     * y su campo version en 0x30. Comprobado con los .bin publicados
     * (xxd -s 0x20: alli estan cd ab 54 32 y "v1.30"). */
    const size_t OFF_MAGIC = 0x20;
    const size_t OFF_VER   = 0x30;
    const size_t OFF_PROY  = 0x50;
    const size_t PROY_MAX  = 32;   /* project_name: 32 bytes en esp_app_desc_t */
    const size_t VER_MAX   = 16;   /* lo que pide el contrato */

    if (!cab || !modelo || !ver || ver_n < 2) return false;
    if (cab_n < PANTALLA_CABECERA || bytes < PANTALLA_CABECERA ||
        bytes > bytes_max) return false;

    /* Little-endian a mano: el .bin viaja byte a byte y no se puede hacer un
     * cast del buffer (alineacion y endianness del compilador). */
    const uint32_t magic = (uint32_t)cab[OFF_MAGIC] |
                           ((uint32_t)cab[OFF_MAGIC + 1] << 8) |
                           ((uint32_t)cab[OFF_MAGIC + 2] << 16) |
                           ((uint32_t)cab[OFF_MAGIC + 3] << 24);
    if (magic != 0xABCD5432u) return false;

    /* project_name: el campo son 32 bytes y TIENE que acabar en NUL dentro de
     * ellos. Sin esta comprobacion, un fichero con 32 letras se compararia
     * contra el modelo leyendo mas alla del campo. */
    const char *proy = (const char *)(cab + OFF_PROY);
    size_t proy_len = 0;
    while (proy_len < PROY_MAX && proy[proy_len] != '\0') proy_len++;
    if (proy_len == PROY_MAX) return false;
    const size_t modelo_len = strlen(modelo);
    if (modelo_len != proy_len || memcmp(proy, modelo, modelo_len) != 0)
        return false;

    /* version: se copia lo que quepa y se valida que sea texto imprimible.
     * Lo de imprimible evita que un fichero corrupto meta bytes de control en
     * el JSON de respuesta. */
    size_t ver_len = 0;
    while (ver_len < VER_MAX && cab[OFF_VER + ver_len] != '\0') {
        const unsigned char c = cab[OFF_VER + ver_len];
        if (c < 0x20 || c > 0x7E) return false;
        ver_len++;
    }
    if (ver_len == 0 || cab[OFF_VER] != 'v') return false;
    if (ver_len >= ver_n) ver_len = ver_n - 1;
    memcpy(ver, cab + OFF_VER, ver_len);
    ver[ver_len] = '\0';

    /* A4-06, auditoria del 29-nov-2026: la version tiene que ser una que la
     * cabina ACEPTE. Su parser (version_partir en cabina5/main/net/ota_rx.c)
     * lee la version a tramos y tira los absurdos; aqui se aplica EL MISMO
     * criterio, para no publicar un "v1.1234567" que esta mitad lee 1.123456.7
     * y la cabina rechaza como rara (con la pagina prometiendo instalarlo).
     * Como en version_partir: antes de anadir cada digito, el tramo no puede
     * pasar de 100000, maximo tres tramos y sin puntos colgando. */
    {
        const char *p = ver + 1;   /* la 'v' ya esta comprobada arriba */
        unsigned tramo[3] = {0, 0, 0};
        int campo = 0;
        bool hay_digito = false;
        for (; *p; p++) {
            if (*p >= '0' && *p <= '9') {
                if (tramo[campo] > 100000u) return false;
                tramo[campo] = tramo[campo] * 10u + (unsigned)(*p - '0');
                hay_digito = true;
            } else if (*p == '.' && campo < 2 && hay_digito) {
                campo++;
                hay_digito = false;
            } else {
                return false;
            }
        }
        if (!hay_digito) return false;
    }
    return true;
}

/* ── Texto que ve el movil en /pantallas ───────────────────────────────────
 *
 * Estas dos funciones son PURAS (no tocan SD ni HTTP) a proposito: el test
 * test/test_pantalla_fw.sh las EXTRAE del fuente y las compila en el host, asi
 * que el "v1.31 (2,2 MB)" de la pagina se prueba con el mismo codigo que corre
 * en la P4. Si alguien cambia el formato, el test se entera.
 *
 * Se usan unidades DECIMALES (1 MB = 1.000.000 B), que es lo que ensena
 * cualquier movil: 2.237.216 B son "2,2 MB", no "2,1 MiB". Se hace con enteros
 * (nada de %f) para no depender del sprintf de coma flotante de newlib.
 */
static void pantalla_bytes_legible(uint64_t bytes, char *out, size_t n)
{
    if (!out || n == 0) return;
    if (bytes >= 999500ULL) {
        /* Decimas de MB, redondeadas: 2.237.216 -> 22 -> "2,2 MB". El umbral
         * es 999.500 (no 1.000.000) para que 999.999 no salga "1000 KB". */
        const uint64_t decimas = (bytes + 50000ULL) / 100000ULL;
        snprintf(out, n, "%llu,%llu MB",
                 (unsigned long long)(decimas / 10),
                 (unsigned long long)(decimas % 10));
    } else if (bytes >= 1000ULL) {
        snprintf(out, n, "%llu KB",
                 (unsigned long long)((bytes + 500ULL) / 1000ULL));
    } else {
        snprintf(out, n, "%llu B", (unsigned long long)bytes);
    }
}

/* Estado actual de un modelo tal y como se pinta en su bloque: la version y el
 * tamano si pantalla_leer_info() encontro un .bin valido, o "no hay fichero".
 * La version la valida antes pantalla_fw_valido(), pero aun asi el llamador la
 * pasa por html_escape(): es texto que viene de un fichero. */
static void pantalla_estado_texto(const char *ver, uint64_t bytes,
                                  char *out, size_t n)
{
    if (!out || n == 0) return;
    if (!ver || !ver[0]) {
        snprintf(out, n, "no hay fichero");
        return;
    }
    char tam[24];
    pantalla_bytes_legible(bytes, tam, sizeof(tam));
    snprintf(out, n, "%s (%s)", ver, tam);
}

/* ── Utilidades de SD ───────────────────────────────────────────────────────
 * TODO lo que toca la tarjeta va con camera_sd_bus_lock(): el bus es el mismo
 * que usa el GDMA de la camara y pisarlo acaba en "DMA timeout" y tarjeta
 * pillada (ver camera.h). El lock se suelta entre trozos para que la camara
 * tenga su ventana, pero nunca se toca el FILE* fuera de el. */

/* Borra un fichero de la tarjeta. Si el lock no llega en 5 s se borra igual y
 * se avisa: dejarlo seria una fuga de espacio peor que la contencion. */
static void pantalla_borrar(const char *ruta)
{
    const bool got_lock = camera_sd_bus_lock_wait(5000);
    if (!got_lock) ESP_LOGW(TAG, "borro %s sin cerrojo SD tras 5 s", ruta);
    if (remove(ruta) != 0 && errno != ENOENT)
        ESP_LOGW(TAG, "no he podido borrar %s (errno=%d)", ruta, errno);
    if (got_lock) camera_sd_bus_unlock();
}

/* Cierra y borra el .tmp en los caminos de error (incluido el de quedarse sin
 * memoria, cuando el fichero ya esta abierto). Siempre deja el FILE* cerrado. */
static void pantalla_cerrar_y_borrar(FILE *f, const char *ruta)
{
    if (f) {
        const bool got_lock = camera_sd_bus_lock_wait(5000);
        if (!got_lock) ESP_LOGW(TAG, "fclose sin cerrojo SD tras 5 s");
        if (fclose(f) != 0) ESP_LOGW(TAG, "fclose fallo en %s", ruta);
        if (got_lock) camera_sd_bus_unlock();
    }
    pantalla_borrar(ruta);
}

/* Hueco libre de la tarjeta, medido como en /api/viaje (esp_vfs_fat_info lee
 * la FAT y por eso va con el cerrojo). Devuelve false si no se puede medir; en
 * ese caso la subida sigue y sera el fwrite el que diga si hay sitio. */
static bool pantalla_hueco_libre(uint64_t *libre_out)
{
    if (!camera_sd_bus_lock(1500)) return false;
    uint64_t total = 0, libre = 0;
    const esp_err_t e = esp_vfs_fat_info("/sdcard", &total, &libre);
    camera_sd_bus_unlock();
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "no he podido medir el hueco de la tarjeta (%s)",
                 esp_err_to_name(e));
        return false;
    }
    if (libre_out) *libre_out = libre;
    return true;
}

/* Modelo del query string. Se compara contra la tabla en lugar de construir
 * una ruta con lo que llega: asi el cliente no puede salirse de
 * /sdcard/firmware ni pedir un fichero que no sea uno de los dos. */
static const pantalla_modelo_t *pantalla_modelo(const char *nombre)
{
    if (!nombre) return NULL;
    for (size_t i = 0; i < PANTALLA_NUM_MODELOS; i++)
        if (strcmp(s_modelos[i].nombre, nombre) == 0) return &s_modelos[i];
    return NULL;
}

static const pantalla_modelo_t *pantalla_modelo_de_query(httpd_req_t *req)
{
    char query[64] = {0};
    char modelo[16] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK)
        return NULL;
    if (httpd_query_key_value(query, "modelo", modelo, sizeof(modelo)) != ESP_OK)
        return NULL;
    return pantalla_modelo(modelo);
}

/* LA VERSION QUE DICE LLEVAR LA PANTALLA (?ver=vX.Y), 08-nov-2026.
 *
 * La cabina la manda al preguntar por /api/pantalla/info, y con eso la P4 sabe
 * si el .bin que guarda es mas VIEJO que lo que la pantalla tiene puesto. Si no
 * viene (una cabina con firmware anterior), no se comprueba nada y todo sigue
 * como siempre. */
static bool pantalla_query_ver(httpd_req_t *req, char *out, size_t n)
{
    char query[96] = {0};
    if (!out || n < 2) return false;
    out[0] = '\0';
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK)
        return false;
    if (httpd_query_key_value(query, "ver", out, n) != ESP_OK)
        return false;
    /* FORMATO ESTRICTO (08-nov-2026, arbitro): "v" seguida de digitos y puntos.
     * Sin esto, un cliente con la clave del portal podia mandar "?ver=2" (o
     * cualquier numero mayor) y hacer que la P4 BORRARA su .bin bueno: la
     * comparacion numerica lo da por "mas viejo" y la invariante de abajo lo
     * tira. Una version que no empieza por 'v' no es una version del contrato y
     * se ignora (se responde como si no hubiera venido). */
    if (out[0] != 'v' && out[0] != 'V') { out[0] = '\0'; return false; }
    for (const char *q = out + 1; *q; q++)
        if (!((*q >= '0' && *q <= '9') || *q == '.')) { out[0] = '\0'; return false; }
    return out[1] != '\0';
}

/* Compara dos versiones "vX.Y[.Z]" NUMERO a numero (08-nov-2026).
 *
 * Como CADENA no vale: "v1.81" < "v1.9" letra a letra, y eso dejaria pasar una
 * version vieja por nueva (y al reves). Los tramos que falten valen 0, asi que
 * "v1.8" == "v1.8.0". No es la comparacion del resto del sistema (esa esta en
 * ota_rx.c, del lado de la cabina): es la unica que hace falta aqui, para
 * decidir si un .bin es anterior a otro.
 *
 * Funcion PURA (solo mira caracteres), para que el test de host la pueda
 * extraer y compilar con gcc igual que pantalla_fw_valido.
 * Devuelve <0 si 'a' es MAS VIEJA, 0 si son la misma, >0 si 'a' es mas nueva. */
static int pantalla_ver_cmp(const char *a, const char *b)
{
    if (!a || !b) return 0;
    for (int tramo = 0; tramo < 3; tramo++) {
        while (*a && (*a < '0' || *a > '9')) a++;   /* salta 'v', puntos, etc. */
        while (*b && (*b < '0' || *b > '9')) b++;
        unsigned long va = 0, vb = 0;
        for (int d = 0; d < 6 && *a >= '0' && *a <= '9'; d++)
            va = va * 10 + (unsigned long)(*a++ - '0');
        for (int d = 0; d < 6 && *b >= '0' && *b <= '9'; d++)
            vb = vb * 10 + (unsigned long)(*b++ - '0');
        if (va != vb) return (va < vb) ? -1 : 1;
    }
    return 0;
}

/* Respuesta de error corta. 'cerrar' se pone cuando queda cuerpo de la peticion
 * sin leer: sin cerrar la sesion, el httpd intentaria interpretar esos megabytes
 * como la siguiente peticion y el cliente veria un 400 sin sentido (o el
 * servidor se quedaria parseando basura). */
static esp_err_t pantalla_error(httpd_req_t *req, const char *estado,
                                const char *texto, bool cerrar)
{
    httpd_resp_set_status(req, estado);
    if (cerrar) httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    const esp_err_t e = httpd_resp_sendstr(req, texto);
    if (cerrar) {
        const int fd = httpd_req_to_sockfd(req);
        if (fd >= 0) httpd_sess_trigger_close(req->handle, fd);
    }
    return e;
}

static bool pantalla_enviar(httpd_req_t *req, const char *buf, size_t n)
{
    int esperas = 0;
    while (n > 0) {
        const int enviado = httpd_send(req, buf, n);
        /* httpd_send puede enviar MENOS de lo pedido (send() parcial). No vale
         * con llamarlo una vez y dar el trozo por bueno. */
        if (enviado == HTTPD_SOCK_ERR_TIMEOUT && ++esperas <= PANTALLA_ESPERAS)
            continue;
        if (enviado <= 0) return false;
        esperas = 0;
        buf += enviado;
        n -= (size_t)enviado;
    }
    return true;
}

static void pantalla_sha256_hex(const uint8_t hash[32], char out[65])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2]     = hex[hash[i] >> 4];
        out[i * 2 + 1] = hex[hash[i] & 0x0F];
    }
    out[64] = '\0';
}

typedef struct {
    bool     hay;
    char     ver[PANTALLA_VER_N];
    uint64_t bytes;
    char     sha256[65];
} pantalla_fw_info_t;

/* CACHE del sha256 por modelo (17-oct-2026).
 *
 * Hashar los dos .bin en CADA llamada son ~2-3 s del servidor LIGERO, y ese
 * endpoint lo pide una pantalla al arrancar y cada vez que el usuario pulsa
 * "Actualizar pantalla": mientras tanto el portal (80) no contesta otra cosa.
 * El sha256 solo depende del CONTENIDO, asi que se guarda junto con la fecha y
 * el tamano del fichero -- que es lo que cambia cuando se sube otro -- y solo se
 * recalcula cuando esos cambian. La subida no necesita invalidar nada: al
 * publicar el .bin nuevo cambian fecha y tamano.
 *
 * Si un modelo no esta en la cache o no cuadra, se calcula y se apunta. */
typedef struct {
    bool     hay;
    time_t   mtime;
    off_t    size;
    pantalla_fw_info_t info;
} pantalla_cache_t;

static pantalla_cache_t s_cache[PANTALLA_NUM_MODELOS];

/* A4-01, auditoria del 29-nov-2026: la ultima version que la cabina dijo
 * llevar, apuntada al preguntar /api/pantalla/info (?ver=). El navegador de
 * /pantallas NO la manda al subir, asi que es la unica noticia de lo que hay
 * instalado: con ella el 409 del empate puede comparar contra lo instalado y
 * la pagina sabe si puede prometer la instalacion. Va con s_cache_mux, que ya
 * serializa lo que leen y escriben las dos tareas httpd. */
typedef struct {
    bool hay;
    char ver[PANTALLA_VER_N];
} pantalla_cabina_ver_t;

static pantalla_cabina_ver_t s_cabina_ver[PANTALLA_NUM_MODELOS];

/* CERROJO DE LA CACHE (auditoria del 27-oct-2026, B4): la leen y la escriben las
 * DOS tareas httpd (el 80 atiende /api/pantalla/info y el 8081 sirve el .bin) y
 * no habia nada que las serializara: publicar la entrada y leerla se hacen ahora
 * con el cerrojo tomado, y se COPIA la entrada para no devolver un puntero a algo
 * que otra tarea esta reescribiendo. Un portMUX basta: son cuatro asignaciones. */
static portMUX_TYPE s_cache_mux = portMUX_INITIALIZER_UNLOCKED;

/* ── EL .bin SE SIRVE DESDE RAM, NO DESDE LA TARJETA (24-nov-2026) ──────────
 *
 * POR QUE. El dueño: "se cortó la descarga" en la pantalla. Medido desde el PC
 * contra esta P4, dos peticiones seguidas del mismo fichero:
 *
 *     descarga 1: 200, 0 B en 120 s   (colgada)
 *     descarga 2: 200, 2.299.488 B en 7,4 s (311 KB/s)
 *
 * O sea: el que se atasca es el que SIRVE, no el que instala. La cabina corta a
 * los 60 s y lo cuenta como "se cortó la descarga". Sirviendo desde la tarjeta,
 * el envio depende del cerrojo del bus SD (que comparte con camara y
 * datalogger) y de que el fichero no cambie a mitad. Con la copia en PSRAM el
 * envio no toca la tarjeta, no tiene esperas de cerrojo y ademas es
 * INMUNE a que se suba otro .bin mientras se sirve (el que se sirve es una
 * copia, no el fichero vivo).
 *
 * COSTE: 2,3 MB de PSRAM por modelo (hay 32 MB). Si no hay memoria, se sigue
 * sirviendo desde la tarjeta como antes: esto no puede empeorar nada.
 *
 * CERROJO: se toma mientras dura el ENVIO (no solo la carga) para que nadie
 * libere el buffer que se esta mandando. Solo hay un cliente .bin a la vez. */
typedef struct {
    uint8_t *bytes;
    size_t   n;
    time_t   mtime;
    off_t    size;
} pantalla_ram_t;

static pantalla_ram_t s_ram[PANTALLA_NUM_MODELOS];
static SemaphoreHandle_t s_ram_mux = NULL;

static SemaphoreHandle_t ram_mux(void)
{
    if (s_ram_mux) return s_ram_mux;
    /* Carrera benigna: solo puede pasar en la primera peticion y como mucho
     * sobra un mutex (no se pierde nada). */
    SemaphoreHandle_t m = xSemaphoreCreateMutex();
    if (m) s_ram_mux = m;
    return s_ram_mux;
}

/* Devuelve el .bin en RAM con el cerrojo TOMADO (llamar a pantalla_ram_soltar
 * al acabar de enviar). NULL si no hay memoria; entonces el cerrojo ya esta
 * suelto y el que llama sigue por el camino de la tarjeta. */
static const uint8_t *pantalla_ram_tomar(const pantalla_modelo_t *m, FILE *f,
                                         const struct stat *st, size_t *n_out)
{
    const size_t idx = (size_t)(m - s_modelos);
    if (idx >= PANTALLA_NUM_MODELOS || !st || st->st_size <= 0) return NULL;

    SemaphoreHandle_t mux = ram_mux();
    if (!mux) return NULL;
    if (xSemaphoreTake(mux, pdMS_TO_TICKS(5000)) != pdTRUE) return NULL;

    if (s_ram[idx].bytes && s_ram[idx].mtime == st->st_mtime &&
        s_ram[idx].size == st->st_size && s_ram[idx].n > 0) {
        *n_out = s_ram[idx].n;
        return s_ram[idx].bytes;      /* cerrojo tomado */
    }

    /* No esta o ha cambiado: se carga entera. */
    uint8_t *p = heap_caps_malloc((size_t)st->st_size, MALLOC_CAP_SPIRAM);
    if (!p) p = malloc((size_t)st->st_size);
    if (!p) {
        ESP_LOGW(TAG, "bin %s: sin memoria para tenerlo en RAM (%lld B); "
                      "lo sirvo desde la tarjeta", m->nombre, (long long)st->st_size);
        xSemaphoreGive(mux);
        return NULL;
    }

    /* El lector externo ya esta registrado antes de abrir el fichero (ver
     * ota_pantalla_bin), asi que el contador de lectores ya impide soltar la
     * tarjeta durante toda esta funcion. El fseek tambien va con el cerrojo:
     * antes corria fuera y podia cruzarse con otro I/O de SD. */
    bool ok = false;
    if (camera_sd_bus_lock(3000)) {
        ok = (fseek(f, 0, SEEK_SET) == 0);
        camera_sd_bus_unlock();
    }
    size_t total = 0;
    if (ok) {
        /* TROCEADO DE VERDAD (auditoria del 25-nov-2026, H-3): la fread pedia
         * st_size-total, o sea los 2,3 MB de una vez, con el cerrojo del bus SD
         * tomado: segundos de tarjeta bloqueada en la primera descarga de cada
         * fichero (la camara perdia su ventana y quien pedia 200-2000 ms se
         * saltaba su E/S). Ahora se pide PANTALLA_CHUNK por vuelta y se suelta el
         * cerrojo entre trozos. */
        while (total < (size_t)st->st_size) {
            bool error = false;
            size_t n = 0;
            size_t pedir = (size_t)st->st_size - total;
            if (pedir > PANTALLA_CHUNK) pedir = PANTALLA_CHUNK;
            if (!camera_sd_bus_lock(3000)) { ok = false; break; }
            n = fread(p + total, 1, pedir, f);
            error = (ferror(f) != 0);
            camera_sd_bus_unlock();
            if (error) { ok = false; break; }
            if (n == 0) break;
            total += n;
            vTaskDelay(1);   /* ceder CPU (y el bus) entre trozos */
        }
    }
    if (!ok || total != (size_t)st->st_size) {
        ESP_LOGW(TAG, "bin %s: leí %u de %lld B para la RAM; lo sirvo desde la tarjeta",
                 m->nombre, (unsigned)total, (long long)st->st_size);
        free(p);
        xSemaphoreGive(mux);
        return NULL;
    }

    free(s_ram[idx].bytes);           /* el anterior ya no lo usa nadie (cerrojo) */
    s_ram[idx].bytes = p;
    s_ram[idx].n     = total;
    s_ram[idx].mtime = st->st_mtime;
    s_ram[idx].size  = st->st_size;
    *n_out = total;
    ESP_LOGI(TAG, "bin %s: %u B en PSRAM (a partir de ahora se sirve de RAM)",
             m->nombre, (unsigned)total);
    return p;                         /* cerrojo tomado */
}

/* Tira la copia en PSRAM de ese modelo. Se llama al PUBLICAR un .bin nuevo
 * (auditoria del 25-nov-2026, H-15): sin esto se seguia sirviendo la copia vieja
 * mientras pantalla_leer_info() hasheaba la nueva, y la cabina abortaba por
 * "sha256 no cuadra" (mismo tamano y mismo mtime de FAT). */
static void pantalla_ram_invalidar(const pantalla_modelo_t *m)
{
    const size_t idx = (size_t)(m - s_modelos);
    if (idx >= PANTALLA_NUM_MODELOS || !s_ram_mux) return;
    if (xSemaphoreTake(s_ram_mux, pdMS_TO_TICKS(5000)) != pdTRUE) return;
    free(s_ram[idx].bytes);
    s_ram[idx].bytes = NULL;
    s_ram[idx].n = 0;
    s_ram[idx].mtime = 0;
    s_ram[idx].size = 0;
    xSemaphoreGive(s_ram_mux);
}

static void pantalla_ram_soltar(void)
{
    if (s_ram_mux) xSemaphoreGive(s_ram_mux);
}

/* Lee version, tamano y sha256 de un .bin. Devuelve false si no hay fichero, si
 * no es valido para ese modelo o si la tarjeta no deja leerlo.
 *
 * El sha256 es REAL (se recalcula del fichero en cada llamada, como pide el
 * contrato): el cliente se lo pasa a su verificador antes de instalar. Por eso
 * este endpoint es el unico coste del servidor LIGERO: hashear 2 MB de la SD
 * tarda un par de segundos. Se cede la CPU cada 64 KB para no ahogar a LVGL y
 * se suelta el cerrojo entre trozos para que la camara respire. */
static bool pantalla_leer_info(const pantalla_modelo_t *m, pantalla_fw_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!datalogger_sd_montada()) return false;

    const size_t idx = (size_t)(m - s_modelos);
    if (idx >= PANTALLA_NUM_MODELOS) return false;

    struct stat st;
    FILE *f = NULL;
    if (!camera_sd_bus_lock(3000)) {
        ESP_LOGW(TAG, "info %s: tarjeta ocupada", m->nombre);
        return false;
    }
    const bool existe = (stat(m->ruta, &st) == 0 && S_ISREG(st.st_mode) &&
                         st.st_size > 0);

    /* Atajo de la cache: mismo fichero (fecha y tamano) que la ultima vez. */
    if (existe) {
        bool acierto = false;
        pantalla_fw_info_t cacheado;
        portENTER_CRITICAL(&s_cache_mux);
        acierto = s_cache[idx].hay && s_cache[idx].mtime == st.st_mtime &&
                   s_cache[idx].size == st.st_size;
        if (acierto) cacheado = s_cache[idx].info;
        portEXIT_CRITICAL(&s_cache_mux);
        if (acierto) {
            camera_sd_bus_unlock();
            *out = cacheado;
            return true;
        }
    }
    if (existe && (uint64_t)st.st_size > (uint64_t)PANTALLA_MAX_BYTES) {
        camera_sd_bus_unlock();
        ESP_LOGW(TAG, "info %s: %lld bytes, mas que el tope; no lo anuncio",
                 m->nombre, (long long)st.st_size);
        return false;
    }
    /* El lector se registra DENTRO del cerrojo, antes del fopen (14-dic-2026,
     * #12 de la auditoria SD): entre soltar el cerrojo y registrarse habia una
     * ventana en la que "Soltar tarjeta" desmontaba con el fichero abierto y el
     * sha256 salia de un fichero truncado. */
    if (existe) {
        sd_reader_abrir();
        f = fopen(m->ruta, "rb");
        if (!f) sd_reader_cerrar();
    }
    camera_sd_bus_unlock();
    if (!f) return false;   /* no hay fichero: no es un error, sale null */

    uint8_t cab[PANTALLA_CABECERA] = {0};
    size_t cab_n = 0;
    bool cab_ok = false;
    if (camera_sd_bus_lock(3000)) {
        cab_n = fread(cab, 1, sizeof(cab), f);
        cab_ok = (cab_n == sizeof(cab)) && (ferror(f) == 0);
        camera_sd_bus_unlock();
    }

    char ver[PANTALLA_VER_N] = {0};
    const bool valido = cab_ok &&
        pantalla_fw_valido(cab, cab_n, (size_t)st.st_size, PANTALLA_MAX_BYTES,
                           m->nombre, ver, sizeof(ver));

    uint8_t hash[32] = {0};
    uint64_t total = 0;
    uint8_t *buf = NULL;
    bool hash_ok = false;

    if (valido) {
        mbedtls_sha256_context ctx;
        mbedtls_sha256_init(&ctx);
        if (mbedtls_sha256_starts(&ctx, 0) == 0) {
            bool seek_ok = false;
            if (camera_sd_bus_lock(3000)) {
                seek_ok = (fseek(f, 0, SEEK_SET) == 0);
                camera_sd_bus_unlock();
            }
            if (seek_ok) buf = malloc(PANTALLA_CHUNK);
            if (buf) {
                bool leer_ok = true;
                size_t desde_yield = 0;
                while (leer_ok) {
                    bool error = false;
                    size_t n = 0;
                    if (!camera_sd_bus_lock(3000)) { leer_ok = false; break; }
                    n = fread(buf, 1, PANTALLA_CHUNK, f);
                    error = (ferror(f) != 0);
                    camera_sd_bus_unlock();
                    if (error) { leer_ok = false; break; }
                    if (n == 0) break;   /* EOF */
                    if (mbedtls_sha256_update(&ctx, buf, n) != 0) {
                        leer_ok = false;
                        break;
                    }
                    total += n;
                    desde_yield += n;
                    if (desde_yield >= 64 * 1024) {
                        desde_yield = 0;
                        vTaskDelay(1);
                    }
                }
                if (leer_ok && total == (uint64_t)st.st_size &&
                    mbedtls_sha256_finish(&ctx, hash) == 0)
                    hash_ok = true;
            }
        }
        mbedtls_sha256_free(&ctx);
    }

    const bool got_lock = camera_sd_bus_lock_wait(5000);
    if (!got_lock) ESP_LOGW(TAG, "info %s: fclose sin cerrojo SD tras 5 s", m->nombre);
    if (fclose(f) != 0) hash_ok = false;
    if (got_lock) camera_sd_bus_unlock();
    sd_reader_cerrar();
    free(buf);

    if (!hash_ok) {
        ESP_LOGW(TAG, "info %s: no he podido leer/validar el .bin; sale null",
                 m->nombre);
        return false;
    }

    out->hay = true;
    out->bytes = total;
    memcpy(out->ver, ver, sizeof(out->ver));
    out->ver[sizeof(out->ver) - 1] = '\0';
    pantalla_sha256_hex(hash, out->sha256);

    /* A la cache, para no volver a hashearlo en la siguiente pregunta. */
    portENTER_CRITICAL(&s_cache_mux);
    s_cache[idx].hay   = true;
    s_cache[idx].mtime = st.st_mtime;
    s_cache[idx].size  = st.st_size;
    s_cache[idx].info  = *out;
    portEXIT_CRITICAL(&s_cache_mux);
    return true;
}

/* ── GET /api/pantalla/info ────────────────────────────────────────────────
 * Servidor LIGERO (80), nivel del PORTAL (REQUIRE_AUTH, como /api/viaje): la
 * cabina solo tiene las credenciales del portal y es quien pregunta.
 *
 * {"cabina5":{"ver":"v1.66","bytes":2214608,"sha256":"<64 hex>"}}
 * Un modelo sin fichero sale a null. SD sin montar: 200 con los dos a null y
 * aviso en el log (la cabina tiene que poder preguntar sin que el portal finja
 * que hay una actualizacion). */
esp_err_t ota_pantalla_info(httpd_req_t *req)
{
    REQUIRE_AUTH(req);

    cJSON *raiz = cJSON_CreateObject();
    if (!raiz)
        return pantalla_error(req, "500 Internal Server Error",
                              "sin memoria", false);

    if (!datalogger_sd_montada()) {
        ESP_LOGW(TAG, "/api/pantalla/info: SD sin montar; los dos modelos a null");
        for (size_t i = 0; i < PANTALLA_NUM_MODELOS; i++)
            cJSON_AddNullToObject(raiz, s_modelos[i].nombre);
    } else {
        /* Lo que dice llevar la pantalla que pregunta, si lo dice. */
        char ver_pantalla[PANTALLA_VER_N] = {0};
        const bool pide_ver = pantalla_query_ver(req, ver_pantalla, sizeof ver_pantalla);

        /* A4-01, auditoria del 29-nov-2026: se apunta lo que dice llevar, para
         * que la subida de /pantallas tenga una referencia de lo instalado (el
         * navegador no manda ?ver=). Con un solo modelo en la tabla, la version
         * que pregunta la cabina vale para todas las entradas. */
        if (pide_ver) {
            portENTER_CRITICAL(&s_cache_mux);
            for (size_t i = 0; i < PANTALLA_NUM_MODELOS; i++) {
                s_cabina_ver[i].hay = true;
                snprintf(s_cabina_ver[i].ver, sizeof s_cabina_ver[i].ver,
                         "%s", ver_pantalla);
            }
            portEXIT_CRITICAL(&s_cache_mux);
        }

        for (size_t i = 0; i < PANTALLA_NUM_MODELOS; i++) {
            pantalla_fw_info_t info;
            if (!pantalla_leer_info(&s_modelos[i], &info)) {
                cJSON_AddNullToObject(raiz, s_modelos[i].nombre);
                continue;
            }

            /* INVARIANTE (08-nov-2026): LA P4 NO PUEDE TENER UN FIRMWARE MAS
             * VIEJO QUE EL QUE LA PANTALLA LLEVA PUESTO. Paso de verdad: la
             * cabina se grabo por USB con la v1.81 y la P4 se quedo con su
             * cabina5.bin de hacia semanas (v1.67), anunciandolo como
             * actualizacion -- que en realidad era un retroceso. Aqui, si la
             * pantalla dice llevar algo mas nuevo, el fichero viejo se BORRA
             * (no solo se deja de anunciar: deja de existir) y se contesta
             * null. */
            if (pide_ver && pantalla_ver_cmp(info.ver, ver_pantalla) < 0) {
                /* REVALIDAR ANTES DE BORRAR (08-nov-2026, arbitro): leer el .bin
                 * y hashearlo tarda segundos; en ese rato puede haber entrado
                 * una subida nueva. Sin esto, la foto vieja borraba el fichero
                 * RECIEN subido. */
                pantalla_fw_info_t otra;
                const bool cambio = !pantalla_leer_info(&s_modelos[i], &otra) ||
                                    strcmp(otra.ver, info.ver) != 0 ||
                                    otra.bytes != info.bytes;
                if (cambio) {
                    ESP_LOGW(TAG, "%s: el .bin cambio mientras lo miraba; NO lo "
                                  "borro (otra subida entro por medio)",
                             s_modelos[i].nombre);
                    info = otra;
                    if (!info.ver[0]) {
                        cJSON_AddNullToObject(raiz, s_modelos[i].nombre);
                        continue;
                    }
                } else {
                    /* NO SE BORRA NADA (auditoria del 25-nov-2026, H-7). Antes,
                     * preguntar la version con un ?ver= mas nuevo hacia que la P4
                     * BORRARA su .bin: un GET de lectura con efecto destructivo, y
                     * con el nivel de clave mas bajo (la del portal) que el que
                     * hace falta para volver a subirlo (la de administracion). Se
                     * deja de anunciar y se dice en el log; el fichero sigue ahi
                     * para cuando la pantalla vuelva a una version anterior o para
                     * repararla. */
                    ESP_LOGW(TAG, "%s: el .bin de la P4 (%s) es MAS VIEJO que el "
                                  "instalado en la pantalla (%s): no lo anuncio "
                                  "(el fichero se queda: un GET no borra nada)",
                             s_modelos[i].nombre, info.ver, ver_pantalla);
                    cJSON_AddNullToObject(raiz, s_modelos[i].nombre);
                    continue;
                }
            }

            cJSON *obj = cJSON_CreateObject();
            if (!obj ||
                !cJSON_AddStringToObject(obj, "ver", info.ver) ||
                !cJSON_AddNumberToObject(obj, "bytes", (double)info.bytes) ||
                !cJSON_AddStringToObject(obj, "sha256", info.sha256)) {
                if (obj) cJSON_Delete(obj);
                cJSON_Delete(raiz);
                return pantalla_error(req, "500 Internal Server Error",
                                      "sin memoria", false);
            }
            cJSON_AddItemToObject(raiz, s_modelos[i].nombre, obj);
        }
    }

    char *txt = cJSON_PrintUnformatted(raiz);
    cJSON_Delete(raiz);
    if (!txt)
        return pantalla_error(req, "500 Internal Server Error",
                              "sin memoria", false);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t e = httpd_resp_sendstr(req, txt);
    free(txt);
    return e;
}

/* ── GET /pantallas: la pagina para subir los .bin desde el MOVIL ──────────
 *
 * Servidor PESADO (8081) y nivel de ADMINISTRACION (estricto, igual que
 * /api/pantalla/subir desde el 17-oct-2026: desde aqui se publica firmware). Se hace desde el navegador del telefono, de la misma
 * forma que /ota: se elige el fichero y un XHR lo manda EN CRUDO (sin
 * multipart), asi el servidor solo escribe lo que recibe.
 *
 * La version que se pinta en cada bloque sale de pantalla_leer_info(), la MISMA
 * funcion que alimenta /api/pantalla/info: no hay una segunda forma de leer el
 * .bin que se pueda quedar desfasada. La primera visita puede tardar un par de
 * segundos si la cache del sha256 esta fria (esa funcion lo calcula), pero el
 * servidor pesado esta para eso: el portal del 80 no se queda mudo.
 */
static const char PANTALLA_PAGINA_CABECERA[] =
    "<!doctype html><html lang='es'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Actualizar la pantalla de cabina</title>"
    "<style>"
    "body{font-family:sans-serif;padding:24px;max-width:640px;margin:0 auto}"
    "h2{margin:0 0 12px}"
    ".bloque{border:2px solid #d9d9d9;border-radius:10px;padding:14px;margin:18px 0}"
    ".aviso{background:#fff3cd;border:2px solid #ffb300;padding:12px;border-radius:8px}"
    ".resultado{min-height:1.2em}"
    "progress{width:100%;height:18px}"
    "</style></head><body>"
    "<h2>Actualizar la pantalla de cabina</h2>"
    "<p class='aviso'><b>La pantalla se actualiza sola en el proximo minuto.</b> "
    "No hay que tocar nada en ella. Mientras se actualiza se reinicia (es "
    "normal). Si algo se corta, la pantalla sigue con la version que tenia.</p>"
    "<p>Elige el <code>.bin</code> de cada pantalla. Se sube tal cual, sin "
    "formularios. Abajo del todo se explica que fichero es de cada una.</p>";

static const char PANTALLA_PAGINA_PIE[] =
    "<p style='color:#666;font-size:14px'>El fichero se llama "
    "<code>cabina5-vX.Y.bin</code>. La clave que pide el navegador es la "
    "<b>de administracion</b>, la segunda de la P4 (la primera, la del punto de "
    "acceso, es la del Wi-Fi y no sirve aqui): se ve en la pantalla de la P4, "
    "Ajustes -&gt; Wi-Fi, y si no te acuerdas, alli mismo el boton "
    "<b>Cambiar la clave</b> genera una nueva.</p>"
    "<script>"
    "function tam(n){"
    " if(typeof n!=='number'||!isFinite(n))return '?';"
    " if(n>=999500)return (n/1000000).toFixed(1).replace('.',',')+' MB';"
    " if(n>=1000)return Math.round(n/1000)+' KB';"
    " return n+' B';}"
    "function mensaje(status,texto){"
    " var j=null;"
    " try{j=JSON.parse(texto);}catch(e){}"
    " if(j&&j.ok===true&&j.ver){"
    "  if(j.mas_nueva===true){"
    "   return 'Subido '+j.ver+' ('+tam(j.bytes)+'). La pantalla lo instalara "
    "en el proximo minuto.';"
    "  }"
    "  /* A4-01: sin noticia de lo instalado, no se promete la instalacion. */"
    "  return 'Subido '+j.ver+' ('+tam(j.bytes)+'). Comprueba que es mas nueva "
    "que la instalada.';"
    " }"
    " var motivo=(texto||'').trim();"
    " if(!motivo)motivo='el servidor no ha contestado';"
    " return 'No se ha subido'+(status?' (HTTP '+status+')':'')+': '+motivo;"
    "}"
    "function subir(modelo){"
    " var f=document.getElementById('f_'+modelo),"
    "     b=document.getElementById('b_'+modelo),"
    "     p=document.getElementById('p_'+modelo),"
    "     e=document.getElementById('e_'+modelo);"
    " if(!f||!b||!p||!e)return;"
    " if(!f.files.length){e.textContent='Elige primero el fichero .bin.';return;}"
    " b.disabled=true;p.style.display='block';p.value=0;"
    " e.textContent='Subiendo...';"
    " var x=new XMLHttpRequest();"
    " x.upload.onprogress=function(ev){"
    "  if(ev.lengthComputable){"
    "   var pc=Math.round(ev.loaded*100/ev.total);"
    "   p.value=pc;"
    "   e.textContent='Subiendo... '+pc+'% ('+tam(ev.loaded)+' de '+tam(ev.total)+')';}};"
    " x.onload=function(){b.disabled=false;p.value=100;"
    "  e.textContent=mensaje(x.status,x.responseText);};"
    " x.onerror=function(){b.disabled=false;p.style.display='none';"
    "  e.textContent='Se corto la conexion. La pantalla sigue con la version "
    "que tenia.';};"
    " x.open('POST','/api/pantalla/subir?modelo='+modelo);"
    " x.setRequestHeader('Content-Type','application/octet-stream');"
    " x.send(f.files[0]);"
    "}"
    "</script></body></html>";

/* Un bloque de la pagina (un modelo): estado actual, selector y progreso.
 * 'estado' viene ya escapado por el llamador. */
static esp_err_t pantalla_enviar_bloque(httpd_req_t *req,
                                        const pantalla_modelo_t *m,
                                        const char *estado)
{
    char bloque[1200];
    const int n = snprintf(bloque, sizeof(bloque),
        "<div class='bloque'>"
        "<h3>%s</h3>"
        "<p>Version en la tarjeta: <b>%s</b></p>"
        "<p><input type='file' id='f_%s' accept='.bin'></p>"
        "<p><button id='b_%s' onclick=\"subir('%s')\" "
        "style='padding:12px 20px;font-size:16px'>Subir e instalar</button></p>"
        "<progress id='p_%s' max='100' value='0' style='display:none'></progress>"
        "<p id='e_%s' class='resultado'></p>"
        "</div>",
        m->titulo, estado, m->nombre, m->nombre, m->nombre, m->nombre, m->nombre);
    if (n < 0 || (size_t)n >= sizeof(bloque)) {
        ESP_LOGE(TAG, "bloque de %s: no cabe en %u bytes", m->nombre,
                 (unsigned)sizeof(bloque));
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, bloque, n);
}

esp_err_t ota_pantalla_pagina(httpd_req_t *req)
{
    /* Estricta, igual que la subida: el realm es lo que hace que el navegador
     * reutilice la clave que acaba de pedir para el /ota y no la pida otra vez
     * al enviar el fichero. */
    if (check_basic_auth_strict_aviso(req,
            "la pagina de firmware pide la clave de administracion") != ESP_OK)
        return ESP_OK;

    pantalla_fw_info_t info[PANTALLA_NUM_MODELOS] = {0};
    bool hay[PANTALLA_NUM_MODELOS] = {false};
    if (datalogger_sd_montada()) {
        for (size_t i = 0; i < PANTALLA_NUM_MODELOS; i++)
            hay[i] = pantalla_leer_info(&s_modelos[i], &info[i]);
    }

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send_chunk(req, PANTALLA_PAGINA_CABECERA,
                                        HTTPD_RESP_USE_STRLEN);
    for (size_t i = 0; e == ESP_OK && i < PANTALLA_NUM_MODELOS; i++) {
        /* 160 y no 96: una version de 16 caracteres puede crecer a 96 al
         * escaparla (& -> &amp;), y aun queda el " (2,2 MB)" detras. */
        char estado[160];
        if (hay[i]) {
            char ver_html[PANTALLA_VER_N * 6];
            html_escape(info[i].ver, ver_html, sizeof(ver_html));
            pantalla_estado_texto(ver_html, info[i].bytes, estado, sizeof(estado));
        } else {
            pantalla_estado_texto(NULL, 0, estado, sizeof(estado));
        }
        e = pantalla_enviar_bloque(req, &s_modelos[i], estado);
    }
    if (e == ESP_OK)
        e = httpd_resp_send_chunk(req, PANTALLA_PAGINA_PIE,
                                  HTTPD_RESP_USE_STRLEN);
    if (e == ESP_OK)
        e = httpd_resp_send_chunk(req, NULL, 0);
    return e;
}

/* ── GET /api/pantalla/bin?modelo=<m> ──────────────────────────────────────
 * Servidor PESADO (8081), nivel del PORTAL (REQUIRE_AUTH): lo pide la propia
 * cabina, que solo tiene esa clave. (No confundir con /api/pantalla/subir y
 * /pantallas, que desde el 17-oct piden la de administracion.) Devuelve el
 * fichero ENTERO.
 *
 * POR QUE SE CONSTRUYE LA CABECERA HTTP A MANO: httpd_resp_send_chunk() impone
 * "Transfer-Encoding: chunked" pase lo que pase, y la cabina necesita un
 * Content-Length de verdad para pasarselo a esp_ota_begin. httpd_resp_send()
 * con el fichero entero exigiria meter hasta 4 MB en RAM. httpd_send() es la
 * API publica de respuesta cruda de esp_http_server: se manda la cabecera con
 * Content-Length exacto y despues el cuerpo por trozos. */
/* Cierra un FILE* de firmware con el cerrojo del bus y suelta el lector.
 * Si en 5 s no se consigue el cerrojo NO se cierra a ciegas: se deja el fichero
 * abierto y el contador de lectores impide soltar la tarjeta; un fclose sin el
 * bus puede cruzarse con la camara o el datalogger. */
static void pantalla_cerrar_lector(FILE *f, const char *donde)
{
    if (!f) return;
    if (!camera_sd_bus_lock_wait(5000)) {
        ESP_LOGE(TAG, "%s: no consigo el cerrojo SD; dejo el fichero abierto "
                      "(el contador de lectores impide soltar la tarjeta)", donde);
        return;
    }
    if (fclose(f) != 0) ESP_LOGW(TAG, "%s: fclose fallo", donde);
    camera_sd_bus_unlock();
    sd_reader_cerrar();
}

esp_err_t ota_pantalla_bin(httpd_req_t *req)
{
    REQUIRE_AUTH(req);

    const pantalla_modelo_t *m = pantalla_modelo_de_query(req);
    if (!m)
        return pantalla_error(req, "404 Not Found",
                              "modelo? (cabina5)", false);

    if (!datalogger_sd_montada())
        return pantalla_error(req, "404 Not Found",
                              "no hay firmware: la tarjeta no esta montada", false);

    /* EL BLE SE PARA MIENTRAS SE SIRVE (27-nov-2026): el C6 lleva Wi-Fi y BLE a
     * la vez y el escaneo de Victron tumbaba el TCP de la OTA. A1-04/A4-02,
     * auditoria del 29-nov-2026: antes esto cubria SOLO el camino RAM; el
     * fallback desde la tarjeta servia con el escaneo activo y la OTA se
     * estrangulaba. Ahora se para ANTES de abrir el fichero y se reanuda en
     * TODAS las salidas de abajo (exito, errores y cliente que corta). */
    victron_ble_escanear(false);

    struct stat st;
    FILE *f = NULL;
    if (!camera_sd_bus_lock(3000)) {
        victron_ble_escanear(true);
        return pantalla_error(req, "503 Service Unavailable",
                              "tarjeta ocupada, reintenta", false);
    }
    const bool existe = (stat(m->ruta, &st) == 0 && S_ISREG(st.st_mode) &&
                         st.st_size > 0);
    if (existe) {
        /* #12 de la auditoria SD (20-dic-2026): el lector se registra DENTRO
         * del cerrojo, antes de soltarlo. Antes se abria el fichero, se soltaba
         * el bus y se registraba despues: en ese hueco "Soltar tarjeta" veia
         * 0 lectores y podia desmontar con el FILE* abierto. */
        sd_reader_abrir();
        f = fopen(m->ruta, "rb");
        if (!f) sd_reader_cerrar();
    }
    camera_sd_bus_unlock();
    if (!f) {
        victron_ble_escanear(true);
        return pantalla_error(req, "404 Not Found",
                              "no hay firmware para ese modelo", false);
    }

    /* A partir de aqui el lector esta registrado hasta el cierre, en todos los
     * caminos (RAM, sin memoria y tarjeta). */

    /* CAMINO RAPIDO: si el .bin esta (o se puede tener) en PSRAM, se manda de
     * ahi y no se toca la tarjeta. Ver pantalla_ram_tomar(). */
    {
        size_t ram_n = 0;
        const uint8_t *ram = pantalla_ram_tomar(m, f, &st, &ram_n);
        if (ram) {
            /* A4-05, auditoria del 29-nov-2026: este camino NO registra lector
             * de SD (el contador de "Soltar tarjeta" es solo del camino de la
             * tarjeta), asi que su FILE* se cierra ANTES de servir: a partir
             * de aqui solo se manda la copia de PSRAM y la tarjeta queda
             * libre para la camara. */
            pantalla_cerrar_lector(f, "bin ram");

            const int64_t t0 = esp_timer_get_time();
            char cab[160];
            const int hlen = snprintf(cab, sizeof cab,
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/octet-stream\r\n"
                "Content-Length: %u\r\n"
                "Cache-Control: no-store\r\n"
                "\r\n", (unsigned)ram_n);
            bool ok = (hlen > 0 && hlen < (int)sizeof cab) &&
                      pantalla_enviar(req, cab, (size_t)hlen);
            size_t enviado = 0, desde_yield = 0;
            while (ok && enviado < ram_n) {
                /* A4-04, auditoria del 29-nov-2026: PLAZO TOTAL del serve. Cada
                 * trozo reintenta solo 4 veces, pero con send_wait_timeout de
                 * 90 s un cliente que no lee aguantaba minutos POR TROZO con el
                 * BLE parado, el mutex de RAM tomado y el 8081 mudo. A los
                 * PANTALLA_SERVE_PLAZO_US se corta y se dice; el BLE se
                 * reanuda en la salida de abajo. */
                if (esp_timer_get_time() - t0 > PANTALLA_SERVE_PLAZO_US) {
                    ESP_LOGW(TAG, "bin %s: cliente no lee; corto el envio "
                                  "(plazo agotado)", m->nombre);
                    ok = false;
                    break;
                }
                size_t n = ram_n - enviado;
                if (n > PANTALLA_CHUNK) n = PANTALLA_CHUNK;
                if (!pantalla_enviar(req, (const char *)ram + enviado, n)) {
                    ok = false;
                    break;
                }
                enviado += n;
                desde_yield += n;
                if (desde_yield >= 256 * 1024) { desde_yield = 0; vTaskDelay(1); }
            }
            pantalla_ram_soltar();
            victron_ble_escanear(true);   /* y se vuelve a encender */

            const int64_t ms = (esp_timer_get_time() - t0) / 1000;
            const unsigned kbs = (unsigned)(ms > 0
                ? (((uint64_t)enviado * 1000) / 1024) / (uint64_t)ms : 0);
            ESP_LOGI(TAG, "bin %s: %u B desde RAM en %d ms = %u KB/s%s",
                     m->nombre, (unsigned)enviado, (int)ms, kbs,
                     ok ? "" : " (el cliente corto)");
            return ok ? ESP_OK : ESP_FAIL;
        }
    }

    uint8_t *buf = malloc(PANTALLA_CHUNK);
    if (!buf) {
        /* R-04: el lector YA esta registrado (alta al abrir el fichero). */
        victron_ble_escanear(true);
        pantalla_cerrar_lector(f, "bin sin memoria");
        return pantalla_error(req, "500 Internal Server Error",
                              "sin memoria para servir el firmware", false);
    }

    /* SI EL CAMINO DE RAM SE QUEDO A MEDIAS, f esta desplazado: rebobinar antes
     * de servir desde la tarjeta. Antes se empezaba en el offset parcial y la
     * descarga salia mal/truncada (auditoria 20-dic-2026, hallazgo 6). */
    {
        bool rewound = false;
        if (camera_sd_bus_lock(3000)) {
            rewound = (fseek(f, 0, SEEK_SET) == 0);
            camera_sd_bus_unlock();
        }
        if (!rewound) {
            free(buf);
            pantalla_cerrar_lector(f, "bin rebobinar");
            return pantalla_error(req, "500 Internal Server Error",
                                  "no he podido leer el firmware", false);
        }
    }

    /* EL LECTOR YA ESTA REGISTRADO DESDE ANTES DEL CAMINO DE LA RAM (R-04): si
     * se llega aqui es que la copia en PSRAM no se pudo tomar y se sirve desde
     * la tarjeta. El cierre es el sd_reader_cerrar() del final comun. */

    char cabecera[160];
    const int hlen = snprintf(cabecera, sizeof(cabecera),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: %lu\r\n"
        "Cache-Control: no-store\r\n"
        "\r\n",
        (unsigned long)st.st_size);
    bool ok = (hlen > 0 && hlen < (int)sizeof(cabecera)) &&
              pantalla_enviar(req, cabecera, (size_t)hlen);

    /* DE QUE SE VA EL TIEMPO AL SERVIR UN .bin (01-nov-2026). La cabina tardo
     * 292 s en bajar 2,24 MB (7 KB/s) y 78 s otro dia con el mismo fichero
     * (~29 KB/s). Con estos dos numeros se sabe si el que frena es la TARJETA
     * (fread + cerrojo del bus, que comparte con camara y datalogger) o la RED
     * (httpd_send bloquea hasta que el socket admite los 64 KB del trozo, o
     * sea que va al ritmo de la ventana TCP y de la ida y vuelta). Se apunta
     * solo cuando acaba, una linea por descarga: no ensucia el log. */
    const int64_t t_envio_us = esp_timer_get_time();
    int64_t us_tarjeta = 0;

    uint64_t enviado = 0;
    size_t desde_yield = 0;
    while (ok && enviado < (uint64_t)st.st_size) {
        /* A4-04, auditoria del 29-nov-2026: PLAZO TOTAL tambien en el camino de
         * la tarjeta (mismo chequeo que en el camino RAM): un cliente que no
         * lee no puede tener el BLE parado ni el 8081 ocupado minutos. */
        if (esp_timer_get_time() - t_envio_us > PANTALLA_SERVE_PLAZO_US) {
            ESP_LOGW(TAG, "bin %s: cliente no lee; corto el envio "
                          "(plazo agotado)", m->nombre);
            ok = false;
            break;
        }
        bool error = false;
        size_t n = 0;
        /* REINTENTAR, NO CORTAR A LA PRIMERA (auditoria del 25-nov-2026, H-2):
         * la cabecera con Content-Length YA se ha enviado, asi que abandonar tras
         * 3 s deja al cliente con menos bytes de los anunciados. Quien retiene el
         * bus (un guardado de log lo tiene 1-3 s) truncaria el .bin. Se espera
         * hasta 5 veces de 3 s antes de darse por vencido. */
        bool cerrojo = false;
        for (int intento = 0; intento < 5 && !cerrojo; intento++)
            cerrojo = camera_sd_bus_lock(3000);
        if (!cerrojo) {
            ESP_LOGW(TAG, "bin %s: tarjeta ocupada 15 s, corto el envio", m->nombre);
            ok = false;
            break;
        }
        const int64_t t_chunk_us = esp_timer_get_time();
        n = fread(buf, 1, PANTALLA_CHUNK, f);
        error = (ferror(f) != 0);
        camera_sd_bus_unlock();
        us_tarjeta += esp_timer_get_time() - t_chunk_us;
        if (error) { ok = false; break; }
        if (n == 0) break;   /* se acabo antes de lo que decia st_size */
        if (!pantalla_enviar(req, (const char *)buf, n)) { ok = false; break; }
        enviado += n;
        desde_yield += n;
        if (desde_yield >= 256 * 1024) {
            desde_yield = 0;
            vTaskDelay(1);   /* ceder a LVGL/WiFi: el httpd pesado comparte CPU */
        }
    }
    if (ok && enviado != (uint64_t)st.st_size) {
        ESP_LOGW(TAG, "bin %s: he leido %llu de %lld bytes",
                 m->nombre, (unsigned long long)enviado, (long long)st.st_size);
        ok = false;
    }

    {
        const int64_t ms_total = (esp_timer_get_time() - t_envio_us) / 1000;
        const int64_t ms_sd = us_tarjeta / 1000;
        ESP_LOGI(TAG, "bin %s: %llu B en %d ms (%d ms de tarjeta, %d de red) = %u KB/s",
                 m->nombre, (unsigned long long)enviado, (int)ms_total, (int)ms_sd,
                 (int)(ms_total - ms_sd),
                 (unsigned)(ms_total > 0 ? (((enviado * 1000) / 1024) / (uint64_t)ms_total) : 0));
    }

    pantalla_cerrar_lector(f, "bin tarjeta");
    free(buf);
    victron_ble_escanear(true);   /* A1-04/A4-02: reanudar en TODAS las salidas */

    /* Si se corto el envio no se puede arreglar: devolver ESP_FAIL cierra la
     * conexion, que es lo unico honesto cuando el cliente ya tiene una parte. */
    return ok ? ESP_OK : ESP_FAIL;
}

/* ── POST /api/pantalla/subir?modelo=<m> ───────────────────────────────────
 * Servidor PESADO (8081), nivel de ADMINISTRACION (estricto).
 *
 * ESTO SE PROBO ABIERTO Y NO SE DEJO ASI (17-oct-2026; el comentario se
 * corrigio el 27-oct-2026, auditoria X8, porque seguia diciendo lo contrario):
 * se quiso dejar en la clave del portal para no pedir una segunda clave en
 * mitad de la subida desde el movil, pero el /ota de la propia P4 es estricto y
 * dejar esta puerta por debajo permitia cambiar el firmware de una pantalla con
 * la clave que lleva la app. Quien sube desde el navegador mete la clave de
 * administracion una vez al entrar (mismo realm). Ademas de la clave, protege
 * la validacion de abajo: el fichero tiene que ser un firmware ESP32 con el
 * magic de esp_app_desc_t, el project_name EXACTO del modelo y una version con
 * 'v'; si no, se borra el .tmp y no se publica nada.
 *
 * El cuerpo se escribe tal cual a <modelo>.bin.tmp SIN cargarlo en RAM. Al
 * final se valida la cabecera capturada y SOLO entonces se publica: si algo
 * falla se borra el .tmp y la version anterior sigue intacta. */
esp_err_t ota_pantalla_subir(httpd_req_t *req)
{
    /* NIVEL DE ADMINISTRACION (17-oct-2026). Se probo a bajarlo al nivel del
     * portal para que el movil no pidiera una segunda clave a mitad de la
     * subida, pero el /ota de la PROPIA P4 (con el que se cambia el firmware de
     * la placa entera) es estricto: dejar la subida de las pantallas por debajo
     * permitiria que cualquiera con la clave del portal -- que la llevan la app
     * y las dos cabinas -- publicara un firmware para las pantallas. No es un
     * privilegio que haga falta para lo que pide el dueño: el movil abre /ota o
     * /pantallas, teclea la clave de administracion UNA vez y el navegador la
     * reutiliza para la pagina y para la subida (mismo realm). Y si en esa P4 no
     * hay clave de administracion puesta, el nivel estricto cae al del portal y
     * no pide nada. */
    if (check_basic_auth_strict_aviso(req,
            "subir el firmware de una pantalla pide la clave de administracion") != ESP_OK)
        return ESP_OK;

    const pantalla_modelo_t *m = pantalla_modelo_de_query(req);
    if (!m)
        return pantalla_error(req, "400 Bad Request",
                              "modelo? (cabina5)", true);

    /* Content-Length OBLIGATORIO: sin el no se puede ni comprobar el tope ni
     * anunciar el tamano, y esp_http_client de la cabina lo manda siempre. */
    char cl[24] = {0};
    if (httpd_req_get_hdr_value_str(req, "Content-Length", cl, sizeof(cl)) != ESP_OK)
        return pantalla_error(req, "411 Length Required",
                              "falta Content-Length: sin el no se puede comprobar el tamano",
                              true);

    const size_t len = req->content_len;
    if (len == 0)
        return pantalla_error(req, "400 Bad Request", "cuerpo vacio", true);
    if (len > PANTALLA_MAX_BYTES) {
        char msg[96];
        snprintf(msg, sizeof(msg), "no cabe: el tope es %u bytes (0x3F0000)",
                 (unsigned)PANTALLA_MAX_BYTES);
        return pantalla_error(req, "400 Bad Request", msg, true);
    }
    if (len < PANTALLA_CABECERA)
        return pantalla_error(req, "400 Bad Request",
                              "demasiado pequeno para ser un firmware", true);

    if (!datalogger_sd_montada())
        return pantalla_error(req, "507 Insufficient Storage",
                              "no hay tarjeta SD montada", true);

    /* El directorio puede no existir en una tarjeta nueva; se crea aqui en vez
     * de exigir que el usuario lo prepare por el PC. */
    if (sd_mkdir(PANTALLA_DIR, 0777, 3000) != 0 && errno != EEXIST) {
        ESP_LOGE(TAG, "no he podido crear %s (errno=%d)", PANTALLA_DIR, errno);
        return pantalla_error(req, "507 Insufficient Storage",
                              "no he podido crear /sdcard/firmware", true);
    }

    char ruta[96];
    char ruta_tmp[104];
    snprintf(ruta, sizeof(ruta), PANTALLA_DIR "/%s.bin", m->nombre);
    snprintf(ruta_tmp, sizeof(ruta_tmp), "%s.tmp", ruta);

    /* Un .tmp de una subida anterior (corte de luz a mitad) no puede contar
     * como espacio ocupado en la comprobacion de hueco ni quedarse ahi para
     * siempre: se borra antes de medir. Si no existe, remove da ENOENT y
     * pantalla_borrar() no dice nada. */
    pantalla_borrar(ruta_tmp);

    uint64_t libre = 0;
    if (pantalla_hueco_libre(&libre) &&
        libre < (uint64_t)len + (64ULL * 1024ULL)) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "no hay hueco: %u bytes y quedan %llu MB libres en la tarjeta",
                 (unsigned)len,
                 (unsigned long long)(libre / (1024ULL * 1024ULL)));
        return pantalla_error(req, "507 Insufficient Storage", msg, true);
    }

    ESP_LOGI(TAG, "subiendo %s: %u bytes (%u MB) -> %s",
             m->nombre, (unsigned)len, (unsigned)(len / (1024u * 1024u)), ruta_tmp);

    if (!camera_sd_bus_lock(3000))
        return pantalla_error(req, "507 Insufficient Storage",
                              "tarjeta ocupada, reintenta", true);
    /* Registrado DENTRO del cerrojo, antes del fopen (14-dic-2026, #12). */
    sd_reader_abrir();
    FILE *f = fopen(ruta_tmp, "wb");
    if (!f) sd_reader_cerrar();
    camera_sd_bus_unlock();
    if (!f) {
        ESP_LOGE(TAG, "no he podido crear %s", ruta_tmp);
        return pantalla_error(req, "507 Insufficient Storage",
                              "no he podido crear el fichero temporal en la tarjeta",
                              true);
    }

    uint8_t *buf = malloc(PANTALLA_CHUNK);
    if (!buf) {
        pantalla_cerrar_y_borrar(f, ruta_tmp);
        sd_reader_cerrar();
        return pantalla_error(req, "507 Insufficient Storage",
                              "sin memoria para recibir el firmware", true);
    }

    /* Estados de la recepcion: el codigo de respuesta depende de que fallo.
     * 1 = se corto el cliente; 2 = la tarjeta no pudo escribir. */
    enum { SUBIR_BIEN = 0, SUBIR_CORTADA = 1, SUBIR_TARJETA = 2 };
    int estado = SUBIR_BIEN;

    uint8_t cab[PANTALLA_CABECERA] = {0};
    size_t cab_n = 0;
    size_t restante = len;
    int esperas = 0;
    const int64_t t0 = esp_timer_get_time();

    /* EL BLE SE PARA TAMBIEN EN LA SUBIDA (A1-N3, auditoria del 07-dic-2026):
     * el .bin de la pantalla sube por el mismo C6 y el mismo servidor pesado
     * que la descarga, y con el escaneo de Victron encendido el TCP se
     * estrangula. Se para antes del primer httpd_req_recv y se reanuda al
     * salir del bucle; todas las salidas de despues pasan por ese punto. */
    victron_ble_escanear(false);
    while (restante > 0) {
        if (esp_timer_get_time() - t0 > PANTALLA_PLAZO_US) {
            ESP_LOGE(TAG, "subida %s: plazo agotado con %u bytes por recibir",
                     m->nombre, (unsigned)restante);
            estado = SUBIR_CORTADA;
            break;
        }
        const size_t pedir = restante < PANTALLA_CHUNK ? restante : PANTALLA_CHUNK;
        const int leido = httpd_req_recv(req, (char *)buf, pedir);
        if (leido == HTTPD_SOCK_ERR_TIMEOUT && ++esperas <= PANTALLA_ESPERAS)
            continue;
        if (leido <= 0) {
            ESP_LOGE(TAG, "subida %s: se corto con %u bytes por recibir",
                     m->nombre, (unsigned)restante);
            estado = SUBIR_CORTADA;
            break;
        }
        esperas = 0;

        /* Los primeros 112 bytes son la cabecera que se valida al final: se
         * guardan en RAM (112 B), no el cuerpo entero. */
        if (cab_n < sizeof(cab)) {
            size_t copiar = sizeof(cab) - cab_n;
            if (copiar > (size_t)leido) copiar = (size_t)leido;
            memcpy(cab + cab_n, buf, copiar);
            cab_n += copiar;
        }

        if (!camera_sd_bus_lock(3000)) {
            ESP_LOGE(TAG, "subida %s: tarjeta ocupada, corto", m->nombre);
            estado = SUBIR_TARJETA;
            break;
        }
        const size_t escrito = fwrite(buf, 1, (size_t)leido, f);
        camera_sd_bus_unlock();
        if (escrito != (size_t)leido) {
            ESP_LOGE(TAG, "subida %s: fwrite %u de %d bytes",
                     m->nombre, (unsigned)escrito, leido);
            estado = SUBIR_TARJETA;
            break;
        }

        restante -= (size_t)leido;
        /* Ceder la CPU tras cada trozo: el httpd pesado y LVGL van a la misma
         * prioridad y sin esto la UI se queda sin latido mientras sube un .bin. */
        vTaskDelay(1);
    }
    victron_ble_escanear(true);   /* A1-N3: la subida ha terminado */

    /* Cierre con volcado real. Si se corto la subida no se hace fsync: no hay
     * nada bueno que asegurar y el .tmp se borra igual. */
    const bool cerrar_lock = camera_sd_bus_lock_wait(5000);
    if (!cerrar_lock)
        ESP_LOGW(TAG, "subida %s: cierro el .tmp sin cerrojo SD tras 5 s", m->nombre);
    if (estado == SUBIR_BIEN) {
        if (fflush(f) != 0) {
            ESP_LOGE(TAG, "subida %s: fflush fallo (tarjeta llena?)", m->nombre);
            estado = SUBIR_TARJETA;
        }
        if (fsync(fileno(f)) != 0) {
            ESP_LOGE(TAG, "subida %s: fsync fallo (tarjeta llena?)", m->nombre);
            estado = SUBIR_TARJETA;
        }
    }
    if (fclose(f) != 0 && estado == SUBIR_BIEN) estado = SUBIR_TARJETA;
    if (cerrar_lock) camera_sd_bus_unlock();
    sd_reader_cerrar();
    free(buf);

    if (estado != SUBIR_BIEN) {
        pantalla_borrar(ruta_tmp);
        if (estado == SUBIR_CORTADA)
            return pantalla_error(req, "400 Bad Request",
                "la subida se ha cortado; no se ha cambiado nada", true);
        return pantalla_error(req, "507 Insufficient Storage",
            "no he podido escribir el firmware en la tarjeta (llena?)", true);
    }

    /* LA VALIDACION VA AL FINAL, con lo que de verdad se ha recibido. Si no
     * pasa, el .tmp se borra y <modelo>.bin sigue siendo la version anterior:
     * una cabina nunca ve un fichero a medias. */
    char ver[PANTALLA_VER_N] = {0};
    if (!pantalla_fw_valido(cab, cab_n, len, PANTALLA_MAX_BYTES, m->nombre,
                            ver, sizeof(ver))) {
        pantalla_borrar(ruta_tmp);
        ESP_LOGW(TAG, "subida %s: cabecera invalida (%u bytes)", m->nombre,
                 (unsigned)len);
        return pantalla_error(req, "400 Bad Request",
            "no es un firmware valido para ese modelo (magic, proyecto o version)",
            false);
    }

    /* NUNCA UNA VERSION MAS VIEJA QUE LA QUE YA HAY (08-nov-2026).
     *
     * Por aqui entra tambien el navegador de /pantallas: sin esta puerta, subir
     * un .bin viejo (el de una release anterior que quedaba en el movil) dejaba
     * a la P4 anunciando un retroceso. Se compara con lo que ya hay guardado y,
     * si el que sube dice la version que lleva puesta la pantalla (?ver=),
     * tambien con esa.
     *
     * EL EMPATE YA NO SE ACEPTA (auditoria del 25-nov-2026, H-33). Se aceptaba
     * "para reparar una subida a medias", pero la cabina exige ESTRICTAMENTE mas
     * nueva (ota_rx_version_aceptable), asi que esa reparacion no llegaba nunca a
     * la pantalla: la pagina decia "Subido vX. La pantalla lo instalara en el
     * proximo minuto" y la pantalla no hacia nada, mientras el .bin bueno se
     * sustituia por el nuevo. Las dos mitades tienen que contar lo mismo: para
     * publicar hay que SUBIR LA VERSION (que es lo que hace release.sh).
     *
     * A4-01, auditoria del 29-nov-2026: el navegador sube SIN ?ver= (la pagina
     * manda solo ?modelo=), asi que la referencia de lo instalado es la que la
     * cabina dejo al preguntar /api/pantalla/info (s_cabina_ver). Si no hay
     * NINGUNA referencia de lo instalado, no se puede prometer que la cabina lo
     * instale: la pagina dira "comprueba que es mas nueva". */
    bool mas_nueva = false;
    {
        pantalla_fw_info_t prev;
        char ver_instalada[PANTALLA_VER_N] = {0};
        const bool hay_prev = pantalla_leer_info(m, &prev) && prev.ver[0];
        const bool sabe_instalada =
            pantalla_query_ver(req, ver_instalada, sizeof ver_instalada);
        /* A4-01: la que la cabina dijo llevar al preguntar /api/pantalla/info. */
        char ver_cabina[PANTALLA_VER_N] = {0};
        bool sabe_cabina = false;
        {
            const size_t k = (size_t)(m - s_modelos);
            if (k < PANTALLA_NUM_MODELOS) {
                portENTER_CRITICAL(&s_cache_mux);
                sabe_cabina = s_cabina_ver[k].hay;
                snprintf(ver_cabina, sizeof ver_cabina, "%s", s_cabina_ver[k].ver);
                portEXIT_CRITICAL(&s_cache_mux);
            }
        }
        const char *ref_vieja = NULL;
        /* Empate con lo que ya hay = se rechaza (ver el comentario de arriba):
         * la cabina no lo instalaria y el mensaje de la pagina mentiria. */
        if (hay_prev && pantalla_ver_cmp(ver, prev.ver) <= 0)
            ref_vieja = prev.ver;
        else if (sabe_instalada && pantalla_ver_cmp(ver, ver_instalada) <= 0)
            ref_vieja = ver_instalada;
        else if (sabe_cabina && pantalla_ver_cmp(ver, ver_cabina) <= 0)
            ref_vieja = ver_cabina;
        if (ref_vieja) {
            pantalla_borrar(ruta_tmp);
            char msg[192];
            /* "NO ES MAS NUEVA" Y NO "MAS VIEJA": desde H-33 tambien se rechaza el
             * EMPATE, y el mensaje decia "mas vieja" para una version igual (la
             * cabina exige estrictamente mas nueva, asi que igual no se instala).
             * Se dice lo que hay que hacer: subir el numero. */
            snprintf(msg, sizeof(msg),
                     "esa version (%s) no es MAS NUEVA que la que ya hay (%s): no la "
                     "pongo; para publicar hay que subir la version",
                     ver, ref_vieja);
            ESP_LOGW(TAG, "subida %s rechazada: %s <= %s", m->nombre, ver, ref_vieja);
            return pantalla_error(req, "409 Conflict", msg, false);
        }
        /* A4-01: solo se puede PROMETER la instalacion si se SABE que la subida
         * es mas nueva que lo instalado (lo dijo el navegador con ?ver= o lo
         * dejo la cabina en /api/pantalla/info). El 409 de arriba ya garantiza
         * que, si hay referencia, ver le gana. */
        mas_nueva =
            (sabe_instalada && pantalla_ver_cmp(ver, ver_instalada) > 0) ||
            (sabe_cabina && pantalla_ver_cmp(ver, ver_cabina) > 0);
    }

    /* Respuesta preparada ANTES de publicar: si falta memoria, mejor enterarse
     * aqui (y dejar la version anterior intacta) que despues de haber quitado
     * el fichero bueno. */
    cJSON *resp = cJSON_CreateObject();
    char *txt = NULL;
    if (resp && cJSON_AddBoolToObject(resp, "ok", true) &&
        cJSON_AddStringToObject(resp, "ver", ver) &&
        cJSON_AddBoolToObject(resp, "mas_nueva", mas_nueva) &&
        cJSON_AddNumberToObject(resp, "bytes", (double)len))
        txt = cJSON_PrintUnformatted(resp);
    if (resp) cJSON_Delete(resp);
    if (!txt) {
        pantalla_borrar(ruta_tmp);
        return pantalla_error(req, "507 Insufficient Storage",
                              "sin memoria para preparar la respuesta", false);
    }

    /* PUBLICAR. OJO: el rename() de FATFS NO sobrescribe (f_rename devuelve
     * FR_EXIST si el destino ya existe), asi que primero se quita la version
     * anterior. El hueco entre remove y rename son milisegundos y el .tmp ya
     * esta validado: si se va la luz justo ahi queda el .tmp completo y ninguna
     * version publicada, que es un estado SEGURO (la cabina ve "no hay
     * actualizacion", nunca un binario a medias). */
    bool publicado = false;
    /* LA CACHE DEL SHA256 SE TIRA AL PUBLICAR (tanda 1 de la auditoria del
     * 18-oct-2026). La cache va por (fecha, tamano) y la FAT tiene resolucion de
     * 2 s: dos subidas del mismo tamano dentro de la misma ventana -- o copiar
     * el fichero del PC conservando la fecha -- dejaban un sha256 VIEJO
     * anunciado, y la cabina abortaba siempre en "sha256 no cuadra". Invalidar
     * aqui cuesta cero y cierra ese caso del todo. */
    {
        size_t k = (size_t)(m - s_modelos);
        if (k < PANTALLA_NUM_MODELOS) {
            portENTER_CRITICAL(&s_cache_mux);
            s_cache[k].hay = false;
            portEXIT_CRITICAL(&s_cache_mux);
        }
    }
    pantalla_ram_invalidar(m);   /* y la copia en PSRAM (H-15) */
    if (camera_sd_bus_lock(3000)) {
        struct stat st_viejo;
        const bool hay_viejo = (stat(ruta, &st_viejo) == 0);
        const bool borrado_ok = (!hay_viejo) || (remove(ruta) == 0);
        if (borrado_ok && rename(ruta_tmp, ruta) == 0) publicado = true;
        camera_sd_bus_unlock();
        if (publicado) {
            /* Y SE VUELVE A TIRAR DESPUES DEL RENAME (auditoria del 27-oct-2026,
             * B4): entre la invalidacion de arriba y el rename, el servidor de
             * info puede volver a leer el fichero VIEJO y apuntarlo en la cache
             * con su (fecha, tamano); si el nuevo tiene el mismo tamano y la FAT
             * no ha movido la fecha (resolucion de 2 s), esa entrada sigue
             * valiendo y se anuncia un sha256 viejo -- justo el caso que la
             * invalidacion vino a cerrar. Con esto, la cache queda vacia cuando
             * el fichero ya es el nuevo. */
            size_t k = (size_t)(m - s_modelos);
            if (k < PANTALLA_NUM_MODELOS) {
                portENTER_CRITICAL(&s_cache_mux);
                s_cache[k].hay = false;
                portEXIT_CRITICAL(&s_cache_mux);
            }
            pantalla_ram_invalidar(m);   /* H-15, tambien despues del rename */
        }
    } else {
        ESP_LOGW(TAG, "subida %s: tarjeta ocupada al publicar", m->nombre);
    }

    if (!publicado) {
        free(txt);
        pantalla_borrar(ruta_tmp);
        ESP_LOGE(TAG, "subida %s: no he podido publicar %s", m->nombre, ruta);
        return pantalla_error(req, "507 Insufficient Storage",
            "no he podido publicar el firmware; vuelve a intentarlo", false);
    }

    ESP_LOGI(TAG, "firmware %s publicado: %s (%u bytes)",
             m->nombre, ver, (unsigned)len);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t e = httpd_resp_sendstr(req, txt);
    free(txt);
    return e;
}
