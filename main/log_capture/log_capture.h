#pragma once

/* Captura en RAM de todos los ESP_LOGx via esp_log_set_vprintf.
 * Buffer circular en PSRAM (~120 KB).
 * Los logs siguen saliendo por UART normalmente (chain al vprintf previo).
 * Thread-safe (mutex). */

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LOG_CAPTURE_MAX_LINES 500
#define LOG_CAPTURE_MAX_TAG   24
#define LOG_CAPTURE_MAX_MSG   200

typedef struct {
    uint32_t seq;                       /* numero secuencial estrictamente creciente */
    uint32_t ts_ms;                     /* timestamp del prefijo IDF "(12345)" */
    esp_log_level_t level;              /* E/W/I/D/V parseado del prefijo */
    char tag[LOG_CAPTURE_MAX_TAG];      /* tag del log (null-terminated, puede estar vacio) */
    char msg[LOG_CAPTURE_MAX_MSG];      /* mensaje sin prefijo IDF (null-terminated, sin \n) */
} log_capture_entry_t;

/* Instalar hook vprintf. Llamar lo antes posible en app_main para capturar
 * desde el boot. Idempotente: llamadas posteriores se ignoran. */
void log_capture_init(void);

/* Handle de la tarea "log_save" (para stack_watch; NULL si aun no se creo). */
TaskHandle_t log_capture_save_task_handle(void);

/* Vuelca el buffer completo (no filtrado) a un archivo de texto.
 * Formato: "12345 [I] tag: msg\n" por linea.
 * path: ruta absoluta (ej. "/sdcard/logs/20260520/log_power_20260520_103045.txt"). */
esp_err_t log_capture_save_to_file(const char *path);

/* Copia al buffer `out` las ultimas `max_lineas` lineas W/E del ring, en orden
 * cronologico, con formato "12345 [W] tag: mensaje\n" (lineas recortadas a 95
 * bytes). Devuelve los bytes escritos (0 si no hay lineas o no se pudo tomar
 * el mutex) y deja `out` siempre terminada en NUL si `out_len > 0`.
 * Lo usa sd_diag para guardar en NVS el contexto de un fallo de SD, cuando ya
 * no se puede escribir el log en la tarjeta. */
size_t log_capture_ultimos_errores(char *out, size_t out_len, int max_lineas);

/* Auto-save: genera el path
 * "/sdcard/logs/<YYYYMMDD>/log_<reason>_<YYYYMMDD_HHMMSS>.txt", donde
 * <reason> proviene de esp_reset_reason() del boot actual (power/wdt/
 * panic/sw/brownout/...), y aplica rotacion FIFO dejando como max `keep`
 * archivos "log_*.txt" en total (contando todas las carpetas de dia). SD debe
 * estar montada antes de llamar. */
esp_err_t log_capture_autosave_now(int keep);

/* Espera a que termine el guardado asincrono en curso (el autosave solo encola).
 * Devuelve true si no queda ningun guardado pendiente; false si pasados
 * timeout_ms sigue habiendo uno. La usa el reinicio de la OTA para no cortar la
 * escritura del log a medias (auditoria SD del 20-dic-2026). */
bool log_capture_esperar_guardado(uint32_t timeout_ms);

/* Si ESP-IDF dejo un coredump en la particion "coredump" (panic/TWDT/INT_WDT
 * de un boot anterior — ver partitions.csv), lo exporta a
 * "/sdcard/logs/<YYYYMMDD>/crash_<reason>_<YYYYMMDD_HHMMSS>.txt" (tarea, PC de
 * la excepcion, registros RISC-V, stackdump en hex), guarda el volcado
 * COMPLETO en "/sdcard/coredump/crash_full.bin" y BORRA la particion. Aplica
 * rotacion FIFO dejando como max `keep` archivos "crash_*.txt" en total. Si no
 * se puede guardar el volcado completo, NO borra la particion (se reintenta en
 * el siguiente arranque). SD debe estar montada antes de llamar. El directorio
 * coredump/ no lo sirve ningun .tar del portal porque el ELF contiene toda la
 * RAM capturada (puede incluir credenciales); se saca de la SD a mano. Devuelve
 * ESP_ERR_NOT_FOUND si no habia coredump pendiente (caso normal, la inmensa
 * mayoria de los arranques). */
esp_err_t log_capture_export_coredump(int keep);

/* Migra a /sdcard/logs/<YYYYMMDD>/ los log_*.txt y crash_*.txt sueltos que
 * hubiera en la raiz de la SD de antes de organizar por dia (la fecha se
 * extrae del propio nombre de fichero). Idempotente (no hace nada si ya no
 * queda ninguno suelto). Llamar una vez al arrancar, con la SD montada,
 * antes de log_capture_autosave_now/log_capture_export_coredump. */
void log_capture_migrate_legacy_flat_files(void);

#ifdef __cplusplus
}
#endif
