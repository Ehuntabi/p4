#include "log_capture.h"
#include "camera.h"   /* camera_sd_bus_lock/unlock: evitar contencion SD<->camara */

#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_log.h"
#include "portal/config_server_viaje.h"   /* viaje_abierto_nombre() */
#include "esp_core_dump.h"
#include "esp_partition.h"   /* copia del volcado completo desde la particion */

static log_capture_entry_t *s_buf = NULL;
static size_t   s_head  = 0;        /* siguiente posicion a escribir */
static size_t   s_count = 0;        /* entradas validas (max LOG_CAPTURE_MAX_LINES) */
static uint32_t s_seq   = 0;
static SemaphoreHandle_t s_mtx = NULL;
static vprintf_like_t    s_prev_vprintf = NULL;
static bool s_inited = false;

/* Parse el formato IDF estandar "X (12345) tag: msg\n" en una entrada.
 * Si no encaja con el formato, deja level=ESP_LOG_INFO, tag vacio y todo
 * el texto como msg. */
static void parse_idf_line(const char *line, log_capture_entry_t *e)
{
    e->level = ESP_LOG_INFO;
    e->ts_ms = 0;
    e->tag[0] = 0;
    e->msg[0] = 0;

    if (!line || !line[0]) return;

    const char *p = line;

    /* X */
    char first = p[0];
    if ((first == 'E' || first == 'W' || first == 'I' || first == 'D' || first == 'V')
        && p[1] == ' ' && p[2] == '(') {
        switch (first) {
            case 'E': e->level = ESP_LOG_ERROR;   break;
            case 'W': e->level = ESP_LOG_WARN;    break;
            case 'I': e->level = ESP_LOG_INFO;    break;
            case 'D': e->level = ESP_LOG_DEBUG;   break;
            case 'V': e->level = ESP_LOG_VERBOSE; break;
            default:  break;
        }
        p += 3;  /* salta "X (" */

        /* timestamp numerico */
        uint32_t ts = 0;
        while (*p >= '0' && *p <= '9') {
            ts = ts * 10 + (uint32_t)(*p - '0');
            p++;
        }
        e->ts_ms = ts;

        if (*p == ')' && p[1] == ' ') {
            p += 2;
            /* tag = hasta ':' */
            size_t tlen = 0;
            while (*p && *p != ':' && tlen < LOG_CAPTURE_MAX_TAG - 1) {
                e->tag[tlen++] = *p++;
            }
            e->tag[tlen] = 0;
            if (*p == ':') {
                p++;
                if (*p == ' ') p++;
            }
        } else {
            /* formato raro, vuelta al texto entero */
            p = line;
            e->level = ESP_LOG_INFO;
            e->ts_ms = 0;
            e->tag[0] = 0;
        }
    }

    /* msg: copiar lo que queda, quitar \n / \r del final, truncar a buffer */
    strncpy(e->msg, p, LOG_CAPTURE_MAX_MSG - 1);
    e->msg[LOG_CAPTURE_MAX_MSG - 1] = 0;
    size_t mlen = strlen(e->msg);
    while (mlen > 0 && (e->msg[mlen - 1] == '\n' || e->msg[mlen - 1] == '\r')) {
        e->msg[--mlen] = 0;
    }
}

/* vprintf hook. Formatea el log en un buffer local, parsea para meterlo en
 * el ring, y forwardea al vprintf previo (UART). */
static int log_capture_vprintf(const char *fmt, va_list args)
{
    /* esp_log_set_vprintf() sustituye el vprintf GLOBAL de ESP_LOGx: cualquier
     * ISR que llegue a loguear (hoy ninguna lo hace, pero es un hook global,
     * no controlamos que futuro driver lo haga) pasaria por aqui. xSemaphoreTake
     * sobre un mutex normal desde ISR es un uso indebido de FreeRTOS (para eso
     * existen las variantes FromISR) -- y el vsnprintf de ~350B en pila tampoco
     * es gratis en una pila de ISR. Cortar aqui, ANTES de tocar nada de eso: en
     * ISR nos limitamos a reenviar al vprintf anterior (que ya se las
     * arreglaba sin este hook) y no capturamos esa linea en el anillo -- perder
     * una linea de diagnostico es mejor que un crash. Detectado por el usuario
     * el 09-sep-2026. */
    if (xPortInIsrContext()) {
        return s_prev_vprintf ? s_prev_vprintf(fmt, args) : 0;
    }

    /* Copiar args ANTES de usarlas, para poder reenviar al UART */
    va_list args_copy;
    va_copy(args_copy, args);

    char tmp[LOG_CAPTURE_MAX_MSG + LOG_CAPTURE_MAX_TAG + 64];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, args);
    /* args ya consumida; usamos args_copy para forward */

    if (n > 0 && s_buf && s_mtx) {
        if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(10)) == pdTRUE) {
            log_capture_entry_t *slot = &s_buf[s_head];
            parse_idf_line(tmp, slot);
            slot->seq = ++s_seq;
            s_head = (s_head + 1) % LOG_CAPTURE_MAX_LINES;
            if (s_count < LOG_CAPTURE_MAX_LINES) s_count++;
            xSemaphoreGive(s_mtx);
        }
    }

    /* Forward al vprintf previo (UART) usando la copia.
     *
     * SE FORMATEA DOS VECES A PROPOSITO, y no es un descuido que se pueda
     * "optimizar" (tanda 2 de la auditoria del 18-oct-2026): se intento pasar
     * "%s" + tmp, o sea el texto ya formateado, y la P4 se quedo en bucle de
     * panic al arrancar (Load access fault en _vfprintf_r, en la primera linea
     * de log de app_main). El motivo es el ABI: en RV32 va_list es "void *" que
     * apunta al area de argumentos del que llama, NO una lista de valores; al
     * pasarle tmp como segundo argumento, el vprintf anterior lee los 4 primeros
     * bytes de la CADENA ("W (1") como si fueran el puntero del %s.
     * Un va_list solo se puede construir con va_start/va_copy en el mismo sitio.
     * El coste de formatear dos veces (~350 B por linea) es el precio de que la
     * firma sea vprintf_like_t, y se paga en la tarea que ya estaba logueando. */
    int r = n;
    if (s_prev_vprintf) {
        r = s_prev_vprintf(fmt, args_copy);
    }
    va_end(args_copy);
    return r;
}

void log_capture_init(void)
{
    if (s_inited) return;

    s_buf = heap_caps_malloc(sizeof(log_capture_entry_t) * LOG_CAPTURE_MAX_LINES,
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_buf) {
        /* fallback DRAM (consume ~120 KB de DRAM, evitar si es posible) */
        s_buf = malloc(sizeof(log_capture_entry_t) * LOG_CAPTURE_MAX_LINES);
    }
    if (!s_buf) return;  /* sin memoria, no instalamos el hook */

    memset(s_buf, 0, sizeof(log_capture_entry_t) * LOG_CAPTURE_MAX_LINES);

    s_mtx = xSemaphoreCreateMutex();
    if (!s_mtx) {
        free(s_buf);
        s_buf = NULL;
        return;
    }

    s_prev_vprintf = esp_log_set_vprintf(log_capture_vprintf);
    s_inited = true;
}

/* Flag para evitar dos saves concurrentes. */
static volatile bool s_save_busy = false;
static portMUX_TYPE  s_busy_mux  = portMUX_INITIALIZER_UNLOCKED;

/* Task asincrona dedicada al SD save. El callback LVGL solo encola la
 * peticion (no bloquea), y esta task hace el fprintf real (lento, ~1-3s)
 * en background. Evita Task Watchdog del LVGL task. */
typedef struct {
    /* 192, no 80: el nombre lleva motivo + viaje + fecha + hora y con el buffer
     * viejo se RECORTABA a 79 caracteres, o sea que perdia el ".txt" -- y
     * rotate_files() exige ese sufijo, asi que esos ficheros no entraban nunca
     * en la rotacion FIFO y se acumulaban. Lo cazo la revision del
     * 13-oct-2026, dos commits despues de meter el viaje en el nombre. */
    char path[192];
    log_capture_entry_t *snap;
    size_t snap_count;
    size_t snap_head;
} save_request_t;

static QueueHandle_t s_save_queue = NULL;
static TaskHandle_t s_save_task = NULL;
static const char *SAVE_TAG = "log_save";

static void ensure_log_daydir(const char *daydir);

static void log_save_task(void *arg)
{
    (void)arg;
    save_request_t req;
    while (1) {
        if (xQueueReceive(s_save_queue, &req, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        ESP_LOGI(SAVE_TAG, "iniciando save -> %s (%u lineas)",
                 req.path, (unsigned)req.snap_count);

        /* Cerrojo de bus camara<->SD (evita INT WDT por contencion SDMMC). Si no
         * se consigue, omitir este save (best-effort; reintenta en el proximo). */
        if (!camera_sd_bus_lock(2500)) {
            ESP_LOGW(SAVE_TAG, "bus SD ocupado, omito save -> %s", req.path);
            free(req.snap);
            s_save_busy = false;
            continue;
        }
        /* La carpeta del dia se crea ANTES de encolar, pero rotate_files()
         * corre justo despues y borra las carpetas de dia que estan vacias
         * (rmdir). Si esta tarea no gana el cerrojo a tiempo, la carpeta
         * recien creada desaparece y el fopen falla con ENOENT: se pierde el
         * log del primer arranque del dia. Recrearla aqui, ya con el cerrojo,
         * cubre ese orden y cualquier rotacion concurrente. */
        {
            char dir[sizeof(req.path)];
            snprintf(dir, sizeof(dir), "%s", req.path);
            char *slash = strrchr(dir, '/');
            if (slash) {
                *slash = '\0';
                ensure_log_daydir(dir);
            }
        }
        FILE *f = fopen(req.path, "w");
        if (!f) {
            ESP_LOGE(SAVE_TAG, "fopen %s fallo", req.path);
            camera_sd_bus_unlock();
            free(req.snap);
            s_save_busy = false;
            continue;
        }
        bool escritura_ok = true;   /* ver el cierre: si algo falla, se borra */

        /* Cabecera con el viaje y el dia. El nombre del fichero ya lo dice,
         * pero esto va DENTRO: si el viaje se renombra al cerrarlo (ver
         * op_fin en la P4), el fichero sigue diciendo como se llamaba cuando se
         * escribio, que es justo lo que hace falta para entenderlo despues. */
        {
            char vj[64];   /* CARPETA_MAX: con 40 no cabia la ruta de NVS */
            if (!viaje_abierto_nombre(vj, sizeof(vj))) snprintf(vj, sizeof(vj), "(sin viaje)");
            time_t ahora = time(NULL);
            struct tm tmc; localtime_r(&ahora, &tmc);
            if (fprintf(f, "# viaje: %s\n# dia: %04d-%02d-%02d  guardado: %02d:%02d:%02d\n",
                    vj, tmc.tm_year + 1900, tmc.tm_mon + 1, tmc.tm_mday,
                    tmc.tm_hour, tmc.tm_min, tmc.tm_sec) < 0) {
                escritura_ok = false;
            }
        }
        for (size_t i = 0; i < req.snap_count; ++i) {
            size_t idx = (req.snap_head + LOG_CAPTURE_MAX_LINES - req.snap_count + i)
                         % LOG_CAPTURE_MAX_LINES;
            const log_capture_entry_t *e = &req.snap[idx];
            const char lvl_ch = (e->level == ESP_LOG_ERROR)   ? 'E' :
                                (e->level == ESP_LOG_WARN)    ? 'W' :
                                (e->level == ESP_LOG_INFO)    ? 'I' :
                                (e->level == ESP_LOG_DEBUG)   ? 'D' :
                                (e->level == ESP_LOG_VERBOSE) ? 'V' : '?';
            if (fprintf(f, "%lu [%c] %s: %s\n",
                        (unsigned long)e->ts_ms, lvl_ch, e->tag, e->msg) < 0) {
                escritura_ok = false;
            }
        }

        /* fclose hace el volcado real; si falla, el fichero NO vale (arbitraje
         * 13-nov: antes se anunciaba "save completo" sin mirar nada, y quedaba un
         * log truncado que parecia bueno). */
        if (fclose(f) != 0) escritura_ok = false;
        camera_sd_bus_unlock();
        if (!escritura_ok) {
            /* Borrar el fichero a medias, bajo el bus como todo lo que toca
             * metadatos. A8-03 (auditoria del 29-nov-2026): el log decia
             * "%s borrado" aunque el cerrojo fallara y el unlink no corriera.
             * El "borrado" se dice SOLO si de verdad corrio. */
            bool borrado = false;
            if (camera_sd_bus_lock(2000)) {
                borrado = (unlink(req.path) == 0);
                camera_sd_bus_unlock();
            }
            if (borrado) {
                ESP_LOGE(SAVE_TAG, "save INCOMPLETO: %s borrado (tarjeta o I/O)", req.path);
            } else {
                ESP_LOGE(SAVE_TAG, "save INCOMPLETO: %s queda a medias (no se pudo borrar)",
                         req.path);
            }
        } else {
            ESP_LOGI(SAVE_TAG, "save completo -> %s", req.path);
        }
        free(req.snap);
        s_save_busy = false;
    }
}

size_t log_capture_ultimos_errores(char *out, size_t out_len, int max_lineas)
{
    if (!out || out_len == 0) return 0;
    out[0] = 0;
    if (!s_buf || !s_mtx || max_lineas <= 0) return 0;
    if (max_lineas > 8) max_lineas = 8;

    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(20)) != pdTRUE) return 0;

    int idx[8];
    int n = 0;
    for (size_t off = 0; off < s_count && n < max_lineas; ++off) {
        size_t pos = (s_head + LOG_CAPTURE_MAX_LINES - 1 - off)
                     % LOG_CAPTURE_MAX_LINES;
        const log_capture_entry_t *e = &s_buf[pos];
        if (e->level == ESP_LOG_ERROR || e->level == ESP_LOG_WARN) {
            /* No colar en el detalle las lineas del propio sd_diag (el volcado
             * del fallo anterior que se imprime al arrancar): no son el fallo
             * actual y desplazarian a las que si lo son. */
            if (strcmp(e->tag, "sd_diag") == 0) continue;
            idx[n++] = (int)pos;
        }
    }

    size_t used = 0;
    for (int i = n - 1; i >= 0 && used + 1 < out_len; --i) {
        const log_capture_entry_t *e = &s_buf[idx[i]];
        char linea[96];
        int m = snprintf(linea, sizeof(linea), "%lu [%c] %.20s: %.60s",
                         (unsigned long)e->ts_ms,
                         e->level == ESP_LOG_ERROR ? 'E' : 'W',
                         e->tag, e->msg);
        if (m <= 0) continue;
        size_t len = strlen(linea);
        if (used + len + 2 > out_len) break;
        memcpy(out + used, linea, len);
        used += len;
        out[used++] = '\n';
        out[used] = 0;
    }
    xSemaphoreGive(s_mtx);
    return used;
}

esp_err_t log_capture_save_to_file(const char *path)
{
    if (!path || !s_buf) return ESP_ERR_INVALID_ARG;
    if (!s_mtx) return ESP_ERR_INVALID_STATE;

    /* Lazy init de la task asincrona (1 vez) */
    if (!s_save_queue) {
        s_save_queue = xQueueCreate(2, sizeof(save_request_t));
        if (!s_save_queue) return ESP_ERR_NO_MEM;
        /* 6144 como dl_flush_task/ne185_vlog_flush: aqui hay stat/mkdir, NVS,
         * fopen, hasta 500 fprintf y fclose. Con 4096 el patron ya se quedo
         * corto en las otras tareas de SD (auditoria del 20-dic-2026). */
        BaseType_t r = xTaskCreatePinnedToCore(log_save_task, "log_save",
                                               6144, NULL, 3, &s_save_task,
                                               tskNO_AFFINITY);
        if (r != pdPASS) {
            s_save_task = NULL;
            vQueueDelete(s_save_queue);
            s_save_queue = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    /* Rechazar save concurrente (segunda pulsacion mientras el primero
     * aun procesa). Test-and-set atomico para evitar que dos tareas pasen
     * el chequeo a la vez. */
    portENTER_CRITICAL(&s_busy_mux);
    if (s_save_busy) {
        portEXIT_CRITICAL(&s_busy_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_save_busy = true;
    portEXIT_CRITICAL(&s_busy_mux);

    /* Snapshot rapido del buffer (~118 KB PSRAM) bajo mutex.
     * Esto es lo unico que bloquea al caller (LVGL), ~1-5ms, no causa WDT. */
    save_request_t req;
    strncpy(req.path, path, sizeof(req.path) - 1);
    req.path[sizeof(req.path) - 1] = 0;
    req.snap = heap_caps_malloc(
        sizeof(log_capture_entry_t) * LOG_CAPTURE_MAX_LINES,
        MALLOC_CAP_SPIRAM);
    if (!req.snap) {
        s_save_busy = false;
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) != pdTRUE) {
        free(req.snap);
        s_save_busy = false;
        return ESP_ERR_TIMEOUT;
    }
    req.snap_count = s_count;
    req.snap_head  = s_head;
    memcpy(req.snap, s_buf, sizeof(log_capture_entry_t) * LOG_CAPTURE_MAX_LINES);
    xSemaphoreGive(s_mtx);

    /* Encolar a la task. La task hara fopen+fprintf+fclose+free(snap)
     * en background sin bloquear el LVGL task. */
    if (xQueueSend(s_save_queue, &req, 0) != pdTRUE) {
        free(req.snap);
        s_save_busy = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* ── Auto-save con reset reason + rotacion FIFO ────────────────────── */

static const char *reset_reason_name(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:   return "power";
        case ESP_RST_EXT:       return "ext";
        case ESP_RST_SW:        return "sw";
        case ESP_RST_PANIC:     return "panic";
        case ESP_RST_INT_WDT:   return "intwdt";
        case ESP_RST_TASK_WDT:  return "taskwdt";
        case ESP_RST_WDT:       return "wdt";
        case ESP_RST_DEEPSLEEP: return "sleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_SDIO:      return "sdio";
        case ESP_RST_USB:       return "usb";
        default:                return "unknown";
    }
}

#define LOG_SD_DIR "/sdcard/logs"

/* Crea LOG_SD_DIR y su subcarpeta de dia si no existen. Llamar bajo
 * camera_sd_bus_lock (mismo patron que el resto de I/O de metadatos). */
static void ensure_log_daydir(const char *daydir)
{
    struct stat stx;
    if (stat(LOG_SD_DIR, &stx) != 0) mkdir(LOG_SD_DIR, 0777);
    if (stat(daydir, &stx) != 0) mkdir(daydir, 0777);
}

/* Lista LOG_SD_DIR/<dia>/<prefix>*.txt en todas las subcarpetas de dia,
 * ordena por mtime, borra los mas viejos hasta dejar `keep` EN TOTAL (misma
 * semantica que antes: conserva los N ficheros mas recientes, no N por dia).
 * Las carpetas de dia que quedan vacias tras borrar se eliminan. Usa malloc
 * temporal (~10 KB), libera al salir. */
static void rotate_files(const char *prefix, int keep)
{
    /* Sin cerrojo no se toca la SD: la rotacion puede esperar a la proxima vuelta,
     * pisar el GDMA de la camara no. 2026-07-26. */
    if (!camera_sd_bus_lock(3000)) return;
    DIR *dtop = sd_opendir(LOG_SD_DIR);
    if (!dtop) { camera_sd_bus_unlock(); return; }

    typedef struct { char rel[80]; time_t mtime; } entry_t;
    const int MAX_ENTRIES = 128;
    entry_t *entries = malloc(sizeof(entry_t) * MAX_ENTRIES);
    if (!entries) { sd_closedir(dtop); camera_sd_bus_unlock(); return; }

    size_t prefix_len = strlen(prefix);
    int n = 0;
    struct dirent *dday;
    bool scan_ok = true;
    for (;;) {
        if (n >= MAX_ENTRIES) break;
        errno = 0;
        dday = readdir(dtop);
        if (!dday) {
            if (errno != 0) {
                ESP_LOGW(SAVE_TAG, "rotacion: readdir de %s fallo: %s",
                         LOG_SD_DIR, strerror(errno));
                scan_ok = false;
            }
            break;
        }
        if (dday->d_name[0] == '.') continue;
        char daydir[64];
        snprintf(daydir, sizeof(daydir), "%s/%s", LOG_SD_DIR, dday->d_name);
        DIR *dsub = sd_opendir(daydir);
        if (!dsub) {
            /* Un fichero suelto en logs (ENOTDIR) o algo que desaparecio entre
             * readdir y opendir (ENOENT) se ignora; un EIO/otro fallo de SD deja
             * el listado incompleto y NO se rota con el (I10). */
            if (errno != ENOENT && errno != ENOTDIR) {
                ESP_LOGW(SAVE_TAG, "rotacion: opendir de %s fallo: %s",
                         daydir, strerror(errno));
                scan_ok = false;
            }
            continue;
        }
        struct dirent *de;
        for (;;) {
            if (n >= MAX_ENTRIES) break;
            errno = 0;
            de = readdir(dsub);
            if (!de) {
                if (errno != 0) {
                    ESP_LOGW(SAVE_TAG, "rotacion: readdir de %s fallo: %s",
                             daydir, strerror(errno));
                    scan_ok = false;
                }
                break;
            }
            if (strncmp(de->d_name, prefix, prefix_len) != 0) continue;
            size_t l = strlen(de->d_name);
            if (l < 5 || strcmp(de->d_name + l - 4, ".txt") != 0) continue;
            char path[160];
            snprintf(path, sizeof(path), "%s/%s", daydir, de->d_name);
            struct stat st;
            if (stat(path, &st) != 0) continue;
            snprintf(entries[n].rel, sizeof(entries[n].rel), "%s/%s", dday->d_name, de->d_name);
            entries[n].mtime = st.st_mtime;
            n++;
        }
        sd_closedir(dsub);
    }
    sd_closedir(dtop);
    camera_sd_bus_unlock();

    /* Con un listado incompleto NO se rota: se podrian borrar logs que no se
     * llegaron a contar (I10). Se reintenta en la proxima vuelta. */
    if (!scan_ok) {
        free(entries);
        return;
    }
    if (n > keep) {
        /* Bubble sort por mtime ascendente (mas viejo primero) */
        for (int i = 0; i < n - 1; i++) {
            for (int j = i + 1; j < n; j++) {
                if (entries[i].mtime > entries[j].mtime) {
                    entry_t tmp = entries[i];
                    entries[i] = entries[j];
                    entries[j] = tmp;
                }
            }
        }
        /* Sin cerrojo no se borra: los logs viejos se quedan una vuelta mas.
         * 2026-07-26. */
        if (camera_sd_bus_lock(3000)) {
            for (int i = 0; i < n - keep; i++) {
                char path[160];
                snprintf(path, sizeof(path), "%s/%s", LOG_SD_DIR, entries[i].rel);
                unlink(path);
            }
            camera_sd_bus_unlock();
        }
        /* Carpetas de dia que se hayan quedado vacias: fuera (rmdir falla
         * en silencio si aun les queda algo dentro). */
        if (camera_sd_bus_lock(3000)) {
            DIR *dtop2 = sd_opendir(LOG_SD_DIR);
            if (dtop2) {
                struct dirent *dday2;
                for (;;) {
                    errno = 0;
                    dday2 = readdir(dtop2);
                    if (!dday2) {
                        if (errno != 0)
                            ESP_LOGW(SAVE_TAG, "rotacion: readdir de %s fallo: %s",
                                     LOG_SD_DIR, strerror(errno));
                        break;
                    }
                    if (dday2->d_name[0] == '.') continue;
                    char daydir[64];
                    snprintf(daydir, sizeof(daydir), "%s/%s", LOG_SD_DIR, dday2->d_name);
                    rmdir(daydir);
                }
                sd_closedir(dtop2);
            }
            camera_sd_bus_unlock();
        }
    }
    free(entries);
}

/* Migra a LOG_SD_DIR/<YYYYMMDD>/ los log_*.txt y crash_*.txt sueltos que
 * quedaron en la raiz de la SD de antes de este cambio. La fecha se extrae
 * del propio nombre de fichero (sufijo fijo "_YYYYMMDD_HHMMSS.txt", 20
 * caracteres antes de la extension), no del reloj actual. */
void log_capture_migrate_legacy_flat_files(void)
{
    static const char *MTAG = "logmigrate";
    if (!camera_sd_bus_lock(3000)) return;
    DIR *d = sd_opendir("/sdcard");
    camera_sd_bus_unlock();
    if (!d) return;

    /* Un fichero a la vez, SOLTANDO el bus entre cada uno: igual que el resto
     * de I/O de metadatos de este fichero, para no asfixiar la ventana GDMA de
     * la camara si hay muchos ficheros sueltos que migrar. */
    int moved = 0;
    for (;;) {
        if (!camera_sd_bus_lock(1000)) break;
        errno = 0;
        struct dirent *de = readdir(d);
        const int re = errno;
        camera_sd_bus_unlock();
        if (!de) {
            if (re != 0)
                ESP_LOGW(MTAG, "readdir de /sdcard fallo: %s", strerror(re));
            break;
        }

        const char *n = de->d_name;
        if (strncmp(n, "log_", 4) != 0 && strncmp(n, "crash_", 6) != 0) continue;

        size_t l = strlen(n);
        if (l < 20 || strcmp(n + l - 4, ".txt") != 0) continue;
        const char *day = n + l - 20 + 1;   /* saltar el '_' del sufijo "_YYYYMMDD_HHMMSS.txt" */
        bool digits_ok = true;
        for (int i = 0; i < 8 && digits_ok; i++) {
            if (!isdigit((unsigned char)day[i])) digits_ok = false;
        }
        if (!digits_ok) continue;

        char daystr[9];
        memcpy(daystr, day, 8);
        daystr[8] = '\0';

        char daydir[32], oldpath[96], newpath[128];
        snprintf(daydir, sizeof(daydir), "%s/%s", LOG_SD_DIR, daystr);
        snprintf(oldpath, sizeof(oldpath), "/sdcard/%s", n);
        snprintf(newpath, sizeof(newpath), "%s/%s", daydir, n);

        if (!camera_sd_bus_lock(1000)) continue;   /* se reintenta en el proximo arranque */
        ensure_log_daydir(daydir);
        if (rename(oldpath, newpath) == 0) moved++;
        else ESP_LOGW(MTAG, "no pude migrar %s", n);
        camera_sd_bus_unlock();
    }
    /* El closedir SI tiene que ocurrir (fuga de DIR si no), asi que se espera
     * al cerrojo en vez de saltarselo -- pero acotado (camera_sd_bus_lock_wait):
     * un bus SD atascado de verdad no puede colgar esto para siempre. Detectado
     * auditando el 09-sep-2026. */
    bool got_lock = camera_sd_bus_lock_wait(5000);
    if (!got_lock) ESP_LOGW(MTAG, "closedir sin cerrojo SD tras 5s de espera");
    sd_closedir(d);
    if (got_lock) camera_sd_bus_unlock();
    if (moved > 0) ESP_LOGI(MTAG, "migrados %d logs/crash sueltos a carpetas por dia", moved);
}

esp_err_t log_capture_autosave_now(int keep)
{
    if (!s_buf) return ESP_ERR_INVALID_STATE;

    const char *reason = reset_reason_name(esp_reset_reason());
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char daydir[32];
    snprintf(daydir, sizeof(daydir), LOG_SD_DIR "/%04d%02d%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    /* Si no se consigue el lock, no crear el directorio -> NO seguir: encolar
     * el guardado igualmente haria que log_save_task fallase el fopen (ENOENT)
     * en silencio, mientras aqui se devolveria OK. Mejor fallar ya, claro. */
    if (!camera_sd_bus_lock(2000)) return ESP_ERR_TIMEOUT;
    ensure_log_daydir(daydir);
    camera_sd_bus_unlock();

    /* EL NOMBRE LLEVA EL VIAJE (13-oct-2026). El usuario: "los archivos de logs
     * rtc deben incluir a que viaje hacen referencia, si no siempre tienen el
     * mismo nombre". Tenia razon: el nombre solo llevaba motivo + fecha + hora,
     * asi que dos viajes distintos -- o el mismo aparato con el reloj mal --
     * dejaban ficheros que parecian el mismo.
     *
     * El viaje va DELANTE de la fecha, no detras: el que migra los logs sueltos
     * a su carpeta de dia saca la fecha de los ULTIMOS 20 caracteres del nombre
     * (ver log_capture_migrate_legacy_flat_files), asi que metiendolo en medio no se rompe nada.
     *
     * Se sanea porque el nombre de la carpeta puede traer cualquier cosa de la
     * P4; solo letras, numeros, guion y guion bajo. */
    /* 64 = CARPETA_MAX (la ruta guardada en NVS es "/sdcard/viajes/<fecha>_<dest>",
     * hasta ~53 caracteres): con 40, nvs_get_str devolvia INVALID_LENGTH y la
     * cabecera salia diciendo "(sin viaje)" justo cuando SI habia viaje. */
    char viaje[64];
    if (!viaje_abierto_nombre(viaje, sizeof(viaje))) viaje[0] = 0;
    /* Se sanea SOLO el nombre de la carpeta, no la ruta entera: si no, los
     * separadores se tiraban y el nombre quedaba como "sdcardviajes2026-10-13". */
    const char *base = strrchr(viaje, '/');
    base = base ? base + 1 : viaje;
    char vs[32]; size_t vj = 0;
    for (size_t i = 0; base[i] && vj + 2 < sizeof(vs); i++) {
        const char c = base[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_') vs[vj++] = c;
        else if (c == ' ') vs[vj++] = '_';
    }
    vs[vj] = 0;

    char path[192];
    int pl = snprintf(path, sizeof(path),
             "%s/log_%s%s%s_%04d%02d%02d_%02d%02d%02d.txt", daydir,
             reason,
             vs[0] ? "_" : "", vs,
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    if (pl < 0 || pl >= (int)sizeof(path)) {
        /* Nunca recortar en silencio: un nombre sin ".txt" no lo rota nadie. */
        ESP_LOGE("log_capture", "nombre de log demasiado largo (%d): lo guardo "
                                "sin el viaje", pl);
        snprintf(path, sizeof(path),
                 "%s/log_%s_%04d%02d%02d_%02d%02d%02d.txt", daydir, reason,
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    }

    esp_err_t err = log_capture_save_to_file(path);
    if (err == ESP_OK && keep > 0) {
        rotate_files("log_", keep);
    }
    return err;
}

TaskHandle_t log_capture_save_task_handle(void)
{
    return s_save_task;
}

bool log_capture_esperar_guardado(uint32_t timeout_ms)
{
    if (!s_save_busy) return true;
    const TickType_t inicio = xTaskGetTickCount();
    const TickType_t espera = pdMS_TO_TICKS(timeout_ms);
    while (s_save_busy) {
        if (xTaskGetTickCount() - inicio >= espera) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

/* ── Coredump (panic/TWDT/INT_WDT) -> /sdcard/crash_*.txt ──────────────────
 *
 * El coredump de ESP-IDF (particion "coredump" en partitions.csv) se escribe
 * SOLO POR HARDWARE justo al panicar, antes del reset — nunca depende del
 * hilo de ejecucion que crasheo, así que sobrevive exactamente los cuelgues
 * que el ring buffer en RAM (arriba) NO puede: ese buffer se pierde en el
 * reset porque nadie llega a volcarlo a tiempo. Aqui solo LEEMOS lo que el
 * hardware ya dejo grabado, en el arranque siguiente. */
/* ¿El ultimo reset fue un crash de los que dejan coredump? Sirve para no
 * tratar igual "no habia volcado" que "habia un crash y el volcado no cupo":
 * una particion en la que no se escribio nada se lee igual de vacia, asi que
 * el motivo del reset es lo unico que los distingue (A1-N2, 07-dic-2026). */
static bool reset_fue_crash(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
        case ESP_RST_CPU_LOCKUP:
            return true;
        default:
            return false;
    }
}

/* Copia el volcado COMPLETO (ELF + checksum) desde la particion coredump a la
 * SD. No va bajo /sdcard/logs a proposito: el .tar de logs lo descargaria y el
 * volcado contiene toda la RAM capturada (puede llevar credenciales). Se saca
 * de la SD a mano. La carpeta no la exporta ningun .tar del portal. */
#define COREDUMP_FULL_DIR  "/sdcard/coredump"
#define COREDUMP_FULL_PATH COREDUMP_FULL_DIR "/crash_full.bin"

static esp_err_t log_capture_guardar_coredump_completo(void)
{
    size_t addr = 0, size = 0;
    esp_err_t err = esp_core_dump_image_get(&addr, &size);
    (void)addr;
    if (err != ESP_OK) return err;
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (!part) return ESP_ERR_NOT_FOUND;
    if (size == 0 || size > part->size) {
        ESP_LOGW("coredump", "tamano de coredump invalido: %u (particion %u)",
                 (unsigned)size, (unsigned)part->size);
        return ESP_ERR_INVALID_SIZE;
    }
    if (!camera_sd_bus_lock(3000)) return ESP_ERR_TIMEOUT;
    struct stat st;
    if (stat(COREDUMP_FULL_DIR, &st) != 0) {
        if (mkdir(COREDUMP_FULL_DIR, 0777) != 0 && errno != EEXIST) {
            err = ESP_FAIL;
            goto out;
        }
    }
    FILE *f = fopen(COREDUMP_FULL_PATH, "wb");
    if (!f) { err = ESP_FAIL; goto out; }
    uint8_t *buf = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) { fclose(f); err = ESP_ERR_NO_MEM; goto out; }
    for (size_t off = 0; off < size; off += 4096) {
        size_t n = size - off;
        if (n > 4096) n = 4096;
        err = esp_partition_read(part, off, buf, n);
        if (err != ESP_OK) break;
        if (fwrite(buf, 1, n, f) != n) { err = ESP_FAIL; break; }
    }
    free(buf);
    if (fclose(f) != 0 && err == ESP_OK) err = ESP_FAIL;
out:
    camera_sd_bus_unlock();
    if (err == ESP_OK) {
        ESP_LOGW("coredump", "volcado completo -> %s (%u bytes)",
                 COREDUMP_FULL_PATH, (unsigned)size);
    } else {
        ESP_LOGW("coredump", "no se pudo guardar el volcado completo (%s)",
                 esp_err_to_name(err));
    }
    return err;
}

esp_err_t log_capture_export_coredump(int keep)
{
    static const char *TAG = "coredump";
    esp_reset_reason_t rr = esp_reset_reason();
    const char *rr_name = reset_reason_name(rr);
    esp_err_t chk = esp_core_dump_image_check();
    if (chk != ESP_OK) {
        /* NO callar el motivo: "no habia volcado" y "el volcado no cupo" son
         * averias distintas y antes las dos se iban en silencio como
         * NOT_FOUND. La particion es de 256 KB (partitions.csv) desde la
         * auditoria del 07-dic-2026: si el reset fue un crash, aqui esta la
         * linea que lo dice. */
        if (chk == ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "no hay particion coredump: el volcado de un crash no se guardaria");
        } else if (reset_fue_crash(rr)) {
            ESP_LOGW(TAG, "HABIA un crash (%s) pero el volcado no esta (%s): "
                          "no cupo en la particion de 256 KB o no se pudo escribir; "
                          "revisa partitions.csv", rr_name, esp_err_to_name(chk));
        } else {
            ESP_LOGI(TAG, "no habia volcado pendiente (ultimo reset: %s)", rr_name);
        }
        return ESP_ERR_NOT_FOUND;
    }

    esp_core_dump_summary_t *sum = heap_caps_malloc(sizeof(*sum), MALLOC_CAP_SPIRAM);
    if (!sum) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_core_dump_get_summary(sum);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "coredump presente pero ilegible: %s", esp_err_to_name(err));
        free(sum);
        esp_core_dump_image_erase();   /* corrupto: no insistir en el siguiente boot */
        return err;
    }

    char reason[160] = "";
    esp_core_dump_get_panic_reason(reason, sizeof(reason));

    const char *rname = reset_reason_name(esp_reset_reason());
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char daydir[32];
    snprintf(daydir, sizeof(daydir), LOG_SD_DIR "/%04d%02d%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    char path[96];
    snprintf(path, sizeof(path),
             "%s/crash_%s_%04d%02d%02d_%02d%02d%02d.txt", daydir,
             rname, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);

    if (!camera_sd_bus_lock(3000)) { free(sum); return ESP_ERR_TIMEOUT; }
    ensure_log_daydir(daydir);
    FILE *f = fopen(path, "w");
    if (!f) {
        camera_sd_bus_unlock();
        free(sum);
        return ESP_FAIL;
    }
    fprintf(f, "%s\n\n", reason[0] ? reason : "(motivo no disponible)");
    fprintf(f, "tarea: %s (tcb=0x%08" PRIx32 ")\n", sum->exc_task, sum->exc_tcb);
    fprintf(f, "exc_pc=0x%08" PRIx32 "  <- riscv32-esp-elf-addr2line -e joint_spl_145_control.elf -fCp 0x%08" PRIx32 "\n",
            sum->exc_pc, sum->exc_pc);
    fprintf(f, "mcause=0x%08" PRIx32 "  mtval=0x%08" PRIx32 "  mstatus=0x%08" PRIx32 "  mtvec=0x%08" PRIx32 "\n",
            sum->ex_info.mcause, sum->ex_info.mtval, sum->ex_info.mstatus, sum->ex_info.mtvec);
    fprintf(f, "ra=0x%08" PRIx32 "  sp=0x%08" PRIx32 "\n", sum->ex_info.ra, sum->ex_info.sp);
    for (int i = 0; i < 8; i++) {
        fprintf(f, "a%d=0x%08" PRIx32 "%s", i, sum->ex_info.exc_a[i], (i % 4 == 3) ? "\n" : "  ");
    }
    fprintf(f, "elf_sha256=%s\n", sum->app_elf_sha256);
    fprintf(f, "\nstackdump (%" PRIu32 " bytes, hex):\n", sum->exc_bt_info.dump_size);
    for (uint32_t i = 0; i < sum->exc_bt_info.dump_size; i++) {
        fprintf(f, "%02x", sum->exc_bt_info.stackdump[i]);
        if ((i % 32) == 31) fprintf(f, "\n");
    }
    fprintf(f, "\n");
    /* fclose() es donde de verdad se entera si la escritura llego a la
     * tarjeta (stdio bufferea; un SD llena o un fallo de E/S a menudo solo
     * se ve aqui, no en cada fprintf suelto). Si falla, NO borrar el
     * coredump: sin esto se perdia el volcado entero (fichero a medias en
     * la SD Y original ya borrado de flash) en vez de reintentar en el
     * siguiente arranque. Detectado auditando el 08-sep-2026. */
    int close_err = fclose(f);
    camera_sd_bus_unlock();
    free(sum);
    if (close_err != 0) {
        ESP_LOGW(TAG, "coredump: fallo al cerrar %s, se reintentara en el proximo arranque", path);
        return ESP_FAIL;
    }

    /* Copia completa antes de borrar: el resumen no lleva la pila de main. Si
     * falla, se conserva la particion para reintentar en el siguiente boot. */
    esp_err_t full_err = log_capture_guardar_coredump_completo();
    if (full_err != ESP_OK) {
        ESP_LOGW(TAG, "coredump: se conserva en flash para reintentar el volcado completo");
        return full_err;
    }

    esp_core_dump_image_erase();   /* ya exportado (resumen y ELF completo): no releerlo */
    ESP_LOGW(TAG, "coredump exportado -> %s", path);

    if (keep > 0) rotate_files("crash_", keep);
    return ESP_OK;
}
