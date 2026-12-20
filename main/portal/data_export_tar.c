/* data_export_tar.c — streaming .tar de las carpetas de /sdcard (frigo,
 * bateria, solar, capturas, vigilancia, config, logs, viaje) para el portal
 * web. Extraido de config_server.c (2026-08-08). */

static const char *TAG = "cfg_srv";

#include "config_server_internal.h"
#include "data_export_tar.h"
#include "config_server_viaje.h"   /* viaje_es_el_abierto(): no servir el viaje en curso */
#include "camera.h"
#include "datalogger.h"   /* datalogger_sd_montada(): sin SD no hay .tar que dar */
#include "config_backup.h"   /* CONFIG_BACKUP_PATH: el respaldo de configuracion */
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include <errno.h>
#include <sys/stat.h>
#include <dirent.h>

/* === TAR streaming === */
/* Header TAR USTAR de 512 bytes */
#define TAR_BLOCK 512

static unsigned tar_checksum(const uint8_t *header)
{
    unsigned sum = 0;
    /* Cuando se calcula el checksum, los 8 bytes del campo checksum cuentan como espacios */
    for (int i = 0; i < TAR_BLOCK; ++i) {
        if (i >= 148 && i < 156) sum += ' ';
        else sum += header[i];
    }
    return sum;
}

static void tar_write_octal(char *dst, size_t len, uint64_t val)
{
    /* Octal ASCII alineado a la derecha, terminado en 0 */
    memset(dst, '0', len - 1);
    dst[len - 1] = 0;
    int i = (int)len - 2;
    while (val > 0 && i >= 0) {
        dst[i--] = '0' + (val & 7);
        val >>= 3;
    }
}

/* Construye un header TAR USTAR para un fichero. mtime epoch. */
static void tar_build_header(uint8_t *hdr, const char *name, size_t size, time_t mtime)
{
    memset(hdr, 0, TAR_BLOCK);
    /* name: campo de 100 bytes. El llamante ya descarta los nombres que no caben
     * (antes se copiaban cortados a 99 y el .tar salia con un nombre falso, o con
     * dos entradas iguales si dos ficheros compartian los primeros 99). memcpy
     * sobre el hdr ya puesto a cero: no hace falta terminador. 2026-07-26. */
    memcpy(&hdr[0], name, strlen(name));
    /* mode 0644 */
    tar_write_octal((char*)&hdr[100], 8, 0644);
    /* uid/gid 0 */
    tar_write_octal((char*)&hdr[108], 8, 0);
    tar_write_octal((char*)&hdr[116], 8, 0);
    /* size */
    tar_write_octal((char*)&hdr[124], 12, (uint64_t)size);
    /* mtime */
    tar_write_octal((char*)&hdr[136], 12, (uint64_t)mtime);
    /* checksum placeholder spaces */
    memset(&hdr[148], ' ', 8);
    /* typeflag '0' regular file */
    hdr[156] = '0';
    /* magic ustar */
    memcpy(&hdr[257], "ustar", 5);
    memcpy(&hdr[263], "00", 2);
    /* checksum */
    unsigned sum = tar_checksum(hdr);
    char chk[8];
    snprintf(chk, sizeof chk, "%06o", sum);
    memcpy(&hdr[148], chk, 7);
    hdr[155] = ' ';
}

/* Vuelca el contenido de src_dir dentro de un .tar ya empezado. Si prefix no es
 * NULL, las entradas salen como "<prefix>/<fichero>": eso es lo que hace que el
 * paquete de viaje traiga ya las carpetas dentro.
 *
 * Devuelve false si hubo que CORTAR el paquete a medias (envio fallido, lectura
 * corta, tarjeta ocupada, SD sin montar, un error de verdad al abrir la carpeta,
 * o un fichero que EXISTE y no se puede abrir). El llamante no debe mandar
 * entonces el bloque final: un .tar al que le falta contenido SIGUE pareciendo
 * valido si lleva su cierre, y el analizador del PC se traga un viaje incompleto
 * creyendo que esta entero.
 * Una carpeta ausente NO es un corte: aporta cero entradas y se sigue. */
static bool tar_stream_dir(httpd_req_t *req, const char *src_dir,
                           const char *prefix, char *buf,
                           size_t *bytes_since_yield)
{
    /* Sin cerrojo NO se toca la tarjeta. Antes se hacia la operacion igual
     * cuando caducaba, y eso pisa el GDMA de la camara: es la receta del
     * "DMA timeout 0x107" y la SD pillada. 2026-07-26. */
    if (!camera_sd_bus_lock(3000)) return false;
    DIR *dp = sd_opendir(src_dir);
    /* errno SE GUARDA AQUI MISMO (tanda 2 de la auditoria del 18-oct-2026):
     * soltar el cerrojo puede llamar a funciones que lo pisen, y entonces el
     * "no existe" de abajo seria el error de otra cosa. */
    int e_abrir = errno;
    camera_sd_bus_unlock();
    /* "NO EXISTE" NO ES "NO SE PUDO ABRIR": si la tarjeta falla entre el stat y
     * el opendir, antes se devolvia true y el .tar salia VALIDO Y VACIO, con el
     * cliente dandolo por bueno. ENOENT es la carpeta que no esta (cero
     * entradas, correcto); otro error corta el envio sin bloque final.
     * Y SIN MONTAR TAMPOCO: tras "Soltar tarjeta" el punto de montaje desaparece
     * del VFS, asi que el opendir da ENOENT y el .tar saldria vacio con pinta de
     * bueno (tanda 2 de la auditoria del 18-oct-2026). */
    if (!dp) return (e_abrir == ENOENT && datalogger_sd_montada());

    uint8_t hdr[TAR_BLOCK];
    bool ok = true;
    struct dirent *de;
    while (1) {
        /* readdir lee sectores de dir: serializar con el GDMA de la camara */
        if (!camera_sd_bus_lock(3000)) { ok = false; break; }
        errno = 0;
        de = readdir(dp);
        int e_rd = errno;
        camera_sd_bus_unlock();
        if (de == NULL) {
            /* FIN DE DIRECTORIO no es ERROR (la tarjeta que se cae devuelve
             * NULL con EIO). Antes se remataba el .tar como si estuviera
             * entero y faltaban ficheros: el analizador se lo tragaba. */
            if (e_rd != 0) {
                ESP_LOGW(TAG, "error leyendo el directorio %s (%s): corto el .tar",
                         src_dir, strerror(e_rd));
                ok = false;
            }
            break;
        }
        if (de->d_type == DT_DIR) continue;

        /* LOS .tmp Y .bak NO VIAJAN (arbitraje del 11-dic-2026): son restos de
         * una escritura atomica (fs_publicar_tmp) o de un corte a mitad. En un
         * .tar solo confunden -- el .tmp puede ser un parcial mas nuevo que el
         * bueno -- y el que los lee en el PC no sabe cual es el fichero de
         * verdad. */
        const size_t nlen = strlen(de->d_name);
        if ((nlen > 4 && strcmp(de->d_name + nlen - 4, ".tmp") == 0) ||
            (nlen > 4 && strcmp(de->d_name + nlen - 4, ".bak") == 0)) {
            continue;
        }

        /* El campo "name" del ustar son 100 bytes, y con prefijo la entrada es
         * "<prefix>/<fichero>". Lo que no quepa se OMITE en vez de servirlo con
         * el nombre cortado (dos ficheros que compartan el principio saldrian
         * con el mismo nombre). Los ficheros de la pantalla son
         * "AAAA-MM-DD.csv": esto no salta nunca en la practica. 2026-07-26. */
        char entry[100];
        int elen = prefix ? snprintf(entry, sizeof entry, "%s/%s", prefix, de->d_name)
                          : snprintf(entry, sizeof entry, "%s", de->d_name);
        if (elen < 0 || elen >= (int)sizeof entry) {
            ESP_LOGW(TAG, "nombre demasiado largo para el tar, se omite: %s", de->d_name);
            continue;
        }

        char full_path[400];
        snprintf(full_path, sizeof full_path, "%s/%s", src_dir, de->d_name);

        /* Abrir ANTES de anunciar la cabecera: si se anunciaban N bytes y luego
         * fallaba el fopen, esos N bytes no llegaban nunca y todo lo que venia
         * detras quedaba desalineado -> paquete corrupto con aspecto de bueno. */
        struct stat st;
        if (!camera_sd_bus_lock(3000)) { ok = false; break; }
        /* A13-N1 (auditoria del 29-nov-2026): el lector se registraba DESPUES
         * de soltar el cerrojo, con el FILE* ya abierto: "Soltar tarjeta" en
         * ese hueco desmontaba con el fichero abierto y el .tar salia truncado.
         * Se registra DENTRO del cerrojo, antes del fopen (patron que fijo
         * camera.c: vig_write_jpeg_sd), y se cierra el contador si el fopen
         * falla. */
        sd_reader_abrir();
        int sr = stat(full_path, &st);
        int e_stat = errno;   /* antes de soltar el cerrojo, que puede pisarlo */
        FILE *f = (sr == 0 && st.st_size > 0) ? fopen(full_path, "rb") : NULL;
        int e_open = errno;
        camera_sd_bus_unlock();
        if (!f) {
            sd_reader_cerrar();
            /* A2-02 (auditoria del 07-dic-2026): esto se saltaba en SILENCIO y
             * el handler mandaba luego el cierre del .tar, asi que el cliente se
             * bajaba un paquete valido al que le faltaban ficheros. Un fichero
             * que EXISTE y no se puede abrir es un corte, como una lectura
             * corta: se corta sin bloque final y se dice el nombre. Las
             * excepciones son las que NO son fallo de lectura: el fichero que se
             * fue entre readdir y stat/fopen (rotacion del datalogger) y el de 0
             * bytes, que no tiene contenido que mandar (ese se avisa). */
            if (sr != 0) {
                if (e_stat == ENOENT) continue;   /* ya no esta: no hay nada que mandar */
                ESP_LOGE(TAG, "%s: no puedo mirar el fichero (%s): corto el .tar",
                         full_path, strerror(e_stat));
                ok = false;
                break;
            }
            if (st.st_size > 0) {
                if (e_open == ENOENT) continue;   /* se fue entre el stat y el fopen */
                ESP_LOGE(TAG, "%s: no puedo abrirlo (%s): corto el .tar",
                         full_path, strerror(e_open));
                ok = false;
                break;
            }
            ESP_LOGW(TAG, "el fichero %s esta vacio: no entra en el .tar", full_path);
            continue;
        }

        tar_build_header(hdr, entry, st.st_size, st.st_mtime);
        if (httpd_resp_send_chunk(req, (const char*)hdr, TAR_BLOCK) != ESP_OK) ok = false;

        /* Contenido en chunks de 8KB (14-dic-2026, antes 2KB: 4x menos tomas
         * del cerrojo del bus). Cada op de SD bajo el cerrojo; se SUELTA
         * en el envio de red para que la camara interleave. */
        size_t remaining = ok ? (size_t)st.st_size : 0;
        while (remaining > 0) {
            size_t to_read = remaining > 8192 ? 8192 : remaining;
            if (!camera_sd_bus_lock(3000)) { ok = false; break; }
            size_t n = fread(buf, 1, to_read, f);
            camera_sd_bus_unlock();
            /* Lectura corta: la cabecera ya anuncio st.st_size y no hay forma de
             * cuadrarlo. Cortar es lo unico honesto. */
            if (n == 0) { ok = false; break; }
            if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) { ok = false; break; }
            remaining -= n;
            *bytes_since_yield += n;
            if (*bytes_since_yield >= 32768) {
                *bytes_since_yield = 0;
                vTaskDelay(1);   /* ceder CPU a LVGL/WDT/WiFi (evita el reset por asfixia) */
            }
        }
        /* El fclose SI tiene que ocurrir (dejarlo abierto seria una fuga), asi
         * que aqui se espera al cerrojo en vez de saltarselo -- pero acotado:
         * esto corre en un worker httpd (pocos disponibles), y un bus SD
         * atascado de verdad no puede colgarlo para siempre. */
        bool got_lock = camera_sd_bus_lock_wait(5000);
        if (!got_lock) ESP_LOGW(TAG, "fclose sin cerrojo SD tras 5s de espera");
        fclose(f);
        if (got_lock) camera_sd_bus_unlock();
        sd_reader_cerrar();
        if (!ok) break;

        /* Padding hasta multiplo de 512 */
        size_t pad = (TAR_BLOCK - (st.st_size % TAR_BLOCK)) % TAR_BLOCK;
        if (pad > 0) {
            uint8_t zero[TAR_BLOCK] = {0};
            if (httpd_resp_send_chunk(req, (const char*)zero, pad) != ESP_OK) {
                ok = false;
                break;
            }
        }
    }
    /* Mismo criterio que el fclose de arriba: cerrar SI tiene que ocurrir, asi
     * que se espera al cerrojo en vez de saltarselo, pero acotado (ver
     * camera_sd_bus_lock_wait). Unico closedir del fichero que se habia
     * quedado sin proteger -- auditado el 08-sep-2026. */
    bool got_lock = camera_sd_bus_lock_wait(5000);
    if (!got_lock) ESP_LOGW(TAG, "closedir sin cerrojo SD tras 5s de espera");
    sd_closedir(dp);
    if (got_lock) camera_sd_bus_unlock();
    return ok;
}

/* Preflight de TODAS las carpetas que van al .tar, ANTES de anunciar nada.
 *
 * POR QUE (fallo real de la app, 06-dic-2026): "Connection closed before full
 * header was received" al bajar /data/historico.tar. El handler se iba por un
 * fallo de la tarjeta (opendir/readdir con EIO, o SD sin montar) ANTES del
 * primer chunk: URL y tipo de respuesta se habian puesto, pero las cabeceras
 * HTTP solo salen con el primer chunk, y al devolver ESP_FAIL httpd cerraba la
 * conexion sin contestar. El movil no puede distinguir eso de un servidor
 * caido. Ahora se abre (y se lee un directorio) antes: si la SD no responde,
 * se contesta un 503 con el motivo, que la app SI puede enseñar.
 *
 * Devuelve ESP_OK para seguir, o ESP_FAIL habiendo contestado ya. */
static esp_err_t tar_preflight_dirs(httpd_req_t *req,
                                    const char *const *dirs, int n)
{
    if (!camera_sd_bus_lock(3000)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, "La tarjeta esta ocupada. Prueba otra vez en unos segundos.");
        return ESP_FAIL;
    }

    const char *mal = NULL;
    int mal_errno = 0;
    bool sin_montar = !datalogger_sd_montada();
    for (int i = 0; i < n && !mal; i++) {
        errno = 0;
        DIR *dp = sd_opendir(dirs[i]);
        int e = errno;
        if (!dp) {
            /* Carpeta ausente con la tarjeta montada NO es un fallo: aporta
             * cero entradas y el .tar sigue siendo bueno. */
            if (e == ENOENT && !sin_montar) continue;
            mal = dirs[i];
            mal_errno = e;
            break;
        }
        /* Una lectura de verdad: una tarjeta que abre pero no lista (el caso
         * de la tarjeta que se esta cayendo) se caza aqui. */
        errno = 0;
        struct dirent *de = readdir(dp);
        int e2 = errno;
        sd_closedir(dp);
        if (!de && e2 != 0) {
            mal = dirs[i];
            mal_errno = e2;
        }
    }
    if (!mal && sin_montar) {
        /* Sin tarjeta no hay paquete, ni con cero carpetas. */
        mal = (n > 0) ? dirs[0] : "el paquete";
        mal_errno = ENOENT;
    }
    camera_sd_bus_unlock();

    if (!mal) return ESP_OK;

    char msg[224];
    if (sin_montar) {
        snprintf(msg, sizeof msg, "No hay tarjeta montada: no se puede preparar el .tar.");
    } else if (mal_errno == EIO) {
        snprintf(msg, sizeof msg,
                 "La tarjeta no responde al leer %s (error de E/S).\n"
                 "Puede estar fallando: prueba otra vez o cambiala.", mal);
    } else {
        snprintf(msg, sizeof msg, "No se pudo leer %s de la tarjeta (%s).",
                 mal, mal_errno ? strerror(mal_errno) : "error desconocido");
    }
    ESP_LOGE(TAG, "%s", msg);
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, msg);
    return ESP_FAIL;
}

/* Empaqueta N carpetas en un solo .tar. prefixes puede ser NULL: entonces las
 * entradas van sin carpeta, que es como se han servido siempre los paquetes por
 * tema. */
static esp_err_t tar_send_dirs(httpd_req_t *req, const char *attach_name,
                               const char *const *dirs, const char *const *prefixes,
                               int n)
{
    /* Preflight ANTES de anunciar nada, para poder contestar un 503 legible.
     * Una vez empezado el .tar ya no hay forma de decirlo: lo unico que queda
     * es cortar la conexion. 2026-07-26. */
    if (tar_preflight_dirs(req, dirs, n) != ESP_OK) return ESP_FAIL;

    httpd_resp_set_type(req, "application/x-tar");
    char disp[160];
    /* Construir manualmente para evitar warning de format-truncation */
    strcpy(disp, "attachment; filename=");
    strncat(disp, attach_name, sizeof(disp) - strlen(disp) - 1);
    httpd_resp_set_hdr(req, "Content-Disposition", disp);

    char *buf = malloc(8192);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    /* Ceder CPU cada ~32 KB enviados: httpd y LVGL van a la MISMA prioridad
     * (task_priority=3 en config_server.c), asi que sin esto un .tar grande
     * ahoga la UI y el watchdog SW la da por colgada (3/3) -> esp_restart.
     * Ademas deja respirar a la pila WiFi
     * (evita el drop de conexion en descargas medianas). El contador es comun a
     * todas las carpetas: lo que asfixia es el total enviado, no cada carpeta. */
    size_t bytes_since_yield = 0;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        ok = tar_stream_dir(req, dirs[i], prefixes ? prefixes[i] : NULL,
                            buf, &bytes_since_yield);
    }
    free(buf);

    /* Si se corto NO se manda el bloque final: sin el, el cliente ve la descarga
     * cortada y no la da por buena. Devolver ESP_FAIL cierra la conexion. */
    if (!ok) return ESP_FAIL;

    /* Final TAR: dos bloques de zeros */
    uint8_t zeros[TAR_BLOCK * 2] = {0};
    httpd_resp_send_chunk(req, (const char*)zeros, sizeof zeros);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Para carpetas RAIZ cuyo contenido son subcarpetas (p.ej. /sdcard/vigilancia
 * con una subcarpeta por sesion, o /sdcard/logs con una por dia): tar_stream_dir
 * SALTA subcarpetas (DT_DIR), asi que sin esto el .tar saldria vacio en cuanto
 * el contenido este organizado en subcarpetas. Escanea root_dir, arma las
 * listas dirs[]/prefixes[] dinamicamente (una entrada por subcarpeta, con
 * prefijo "<root_name>/<subcarpeta>") y reutiliza tar_send_dirs tal cual. */
/* 256 de margen: no hay rotacion de sesiones de vigilancia (se acumulan sin
 * limite), asi que un cap bajo se alcanzaria con el uso normal del dispositivo
 * y truncaria el .tar SIN avisar. dirs[]/prefixes[] van al heap (no a la pila
 * del worker httpd) para poder permitirse este margen sin arriesgar su stack. */
#define TAR_MAX_SUBDIRS 256
typedef struct { char dir[192]; char prefix[128]; } tar_subdir_entry_t;

static esp_err_t handle_tar_dir_of_subdirs(httpd_req_t *req, const char *root_dir,
                                           const char *root_name, const char *attach_name)
{
    /* EN PSRAM, QUE SON 82 KB (tanda 2 de la auditoria del 18-oct-2026): esto
     * pedia el peor caso siempre y del heap INTERNO, que es el que comparten
     * LVGL y la camara. Malloc normal de reserva si no hubiera PSRAM. */
    tar_subdir_entry_t *entries = heap_caps_malloc(sizeof(tar_subdir_entry_t) * TAR_MAX_SUBDIRS,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!entries) entries = malloc(sizeof(tar_subdir_entry_t) * TAR_MAX_SUBDIRS);
    const char **dirs = heap_caps_malloc(sizeof(char *) * TAR_MAX_SUBDIRS,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!dirs) dirs = malloc(sizeof(char *) * TAR_MAX_SUBDIRS);
    const char **prefixes = heap_caps_malloc(sizeof(char *) * TAR_MAX_SUBDIRS,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!prefixes) prefixes = malloc(sizeof(char *) * TAR_MAX_SUBDIRS);
    if (!entries || !dirs || !prefixes) {
        free(entries); free(dirs); free(prefixes);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    int n = 0;
    bool truncated = false;
    /* Un fallo al LISTAR la carpeta raiz no puede acabar en un .tar valido al
     * que le falten subcarpetas enteras (arbitraje de la SD del 12-dic-2026):
     * antes, si no se conseguia el cerrojo o el readdir devolvia error, se
     * cortaba el bucle y se mandaba el .tar con lo que hubiera, con su cierre
     * de bloques y todo. El cliente se bajaba un paquete incompleto que parecia
     * bueno. Ahora se contesta un 503 ANTES de anunciar nada: aqui todavia no se
     * ha mandado ni una cabecera HTTP. */
    bool fallo_lista = false;
    if (!camera_sd_bus_lock(3000)) {
        free(entries); free(dirs); free(prefixes);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD ocupada");
        return ESP_FAIL;
    }
    DIR *dp = sd_opendir(root_dir);
    int e_abrir = errno;        /* antes de soltar el cerrojo, que puede pisarlo */
    camera_sd_bus_unlock();
    /* MISMA REGLA QUE EN tar_stream_dir(): "no esta" no es "no se pudo abrir".
     * Si la SD falla, antes salia un .tar VALIDO Y VACIO, y el cliente lo daba
     * por bueno. */
    if (!dp && (e_abrir != ENOENT || !datalogger_sd_montada())) {
        free(entries); free(dirs); free(prefixes);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD");
        return ESP_FAIL;
    }
    {
        if (dp) {
            struct dirent *de;
            for (;;) {
                if (!camera_sd_bus_lock(1000)) {
                    ESP_LOGW(TAG, "%s: SD ocupada al listar: NO mando el .tar", root_dir);
                    fallo_lista = true;
                    break;
                }
                errno = 0;
                de = readdir(dp);
                int e_rd = errno;
                camera_sd_bus_unlock();
                if (!de) {
                    /* FIN DE DIRECTORIO no es ERROR, pero NULL con errno si (la
                     * tarjeta que se esta cayendo). Mismo criterio que
                     * tar_stream_dir(). */
                    if (e_rd != 0) {
                        ESP_LOGW(TAG, "error leyendo %s (%s): NO mando el .tar",
                                 root_dir, strerror(e_rd));
                        fallo_lista = true;
                    }
                    break;
                }
                if (de->d_name[0] == '.') continue;
                if (n == TAR_MAX_SUBDIRS) { truncated = true; continue; }   /* seguir leyendo por si acaba pronto, solo para el log */
                snprintf(entries[n].dir, sizeof(entries[n].dir), "%s/%s", root_dir, de->d_name);
                snprintf(entries[n].prefix, sizeof(entries[n].prefix), "%s/%s", root_name, de->d_name);
                dirs[n] = entries[n].dir;
                prefixes[n] = entries[n].prefix;
                n++;
            }
            bool got_lock = camera_sd_bus_lock_wait(5000);
            if (!got_lock) ESP_LOGW(TAG, "closedir sin cerrojo SD tras 5s de espera");
            sd_closedir(dp);
            if (got_lock) camera_sd_bus_unlock();
        }
    }
    if (fallo_lista) {
        free(entries); free(dirs); free(prefixes);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req,
            "La tarjeta no responde al leer las carpetas: no se manda un .tar "
            "incompleto. Prueba otra vez en unos segundos.\n");
        return ESP_FAIL;
    }
    if (truncated) {
        /* UN .tar A MEDIAS CON PINTA DE BUENO NO SE MANDA (auditoria del
         * 27-oct-2026, B6). Antes se cortaba en silencio a TAR_MAX_SUBDIRS, se
         * mandaba igualmente el cierre del tar y el cliente se bajaba un fichero
         * valido al que le faltaban carpetas, sin forma de saberlo. Ahora se
         * dice claro. Hoy es practicamente inalcanzable (logs deja 20 ficheros y
         * vigilancia retiene 60 dias), pero un tar incompleto que parece
         * completo es de las cosas que solo se descubren cuando ya no hay copia. */
        ESP_LOGE(TAG, "%s: %s tiene mas de %d subcarpetas: NO lo mando a medias",
                 attach_name, root_dir, TAR_MAX_SUBDIRS);
        free(entries); free(dirs); free(prefixes);
        char txt[192];
        snprintf(txt, sizeof(txt),
                 "Hay mas de %d carpetas: el .tar saldria incompleto y no se "
                 "manda a medias. Borra u ordena las mas antiguas y reintentalo.\n",
                 TAR_MAX_SUBDIRS);
        httpd_resp_set_status(req, "507 Insufficient Storage");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, txt);
        return ESP_OK;
    }

    esp_err_t err = tar_send_dirs(req, attach_name, dirs, prefixes, n);
    free(entries); free(dirs); free(prefixes);
    return err;
}

static esp_err_t handle_tar_dir(httpd_req_t *req, const char *src_dir, const char *attach_name)
{
    const char *const dirs[1] = { src_dir };
    return tar_send_dirs(req, attach_name, dirs, NULL, 1);
}

esp_err_t handle_data_frigo_tar(httpd_req_t *req)
{
    /* Descarga de datos: las dos claves valen (ver REQUIRE_AUTH_PORTAL_O_ADMIN). */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    return handle_tar_dir(req, "/sdcard/frigo", "frigo.tar");
}

esp_err_t handle_data_bateria_tar(httpd_req_t *req)
{
    /* Descarga de datos: las dos claves valen (ver REQUIRE_AUTH_PORTAL_O_ADMIN). */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    return handle_tar_dir(req, "/sdcard/bateria", "bateria.tar");
}

esp_err_t handle_data_solar_tar(httpd_req_t *req)
{
    /* Descarga de datos: las dos claves valen (ver REQUIRE_AUTH_PORTAL_O_ADMIN). */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    return handle_tar_dir(req, "/sdcard/solar", "solar.tar");
}

/* El HISTORICO entero: bateria + solar + frigo de todos los dias, con las
 * carpetas ya puestas dentro.
 *
 * Esto se llamaba "viaje.tar" y el nombre MENTIA desde que existe: no es un
 * viaje, es todo lo que hay. Ahora "viaje" significa un viaje de verdad (ver
 * config_server_viaje.c) y esto pasa a llamarse por lo que es. El analizador
 * del PC sigue teniendo lo suyo.
 *
 * Las fotos de vigilancia NO van aqui a proposito: pesan mucho y tienen su
 * propio paquete. */
esp_err_t handle_data_historico_tar(httpd_req_t *req)
{
    /* Descarga de datos: las dos claves valen (ver REQUIRE_AUTH_PORTAL_O_ADMIN). */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    static const char *const dirs[]     = { "/sdcard/bateria", "/sdcard/solar", "/sdcard/frigo" };
    static const char *const prefixes[] = { "bateria",         "solar",         "frigo"         };
    return tar_send_dirs(req, "historico.tar", dirs, prefixes, 3);
}

/* UN viaje: /data/viaje.tar?v=<carpeta>. Sin 'v' manda a la lista, en vez de
 * devolver el historico como antes -- un enlace viejo que ahora diera otra cosa
 * distinta sin avisar es peor que uno que no funcione.
 *
 * Solo se bajan los COMPLETOS. Los que perdieron algo se pueden bajar igual con
 * incompleto=si, pero salen con _INCOMPLETO en el nombre: nadie se lo va a
 * tragar por entero al verlo en su carpeta de descargas. */
esp_err_t handle_data_viaje_tar(httpd_req_t *req)
{
    /* El .tar de un viaje lo piden el enlace del portal y la app. Las dos
     * mandan la clave del portal desde el 09-nov-2026; se aceptan las dos por
     * si queda alguna app antigua mandando la de administracion. */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);

    char q[160] = {0};
    char v[96] = {0}, inc[8] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof q) != ESP_OK ||
        httpd_query_key_value(q, "v", v, sizeof v) != ESP_OK || !v[0]) {
        /* LOCATION ABSOLUTO (auditoria del 27-oct-2026, B8): /data/viajes
         * solo existe en el puerto 80, y este handler puede llegar desde el
         * 8081. Con la ruta relativa, el navegador la pedia al 8081, se comia un
         * 404 y el 404 manda al dashboard: el usuario acababa en el panel en vez
         * de en la lista de viajes. Con la URL completa va bien desde los dos. */
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/data/viajes");
        httpd_resp_sendstr(req, "Elige un viaje en /data/viajes");
        return ESP_OK;
    }
    /* v viene de la URL: se filtra antes de tocarlo, que acaba siendo una ruta. */
    for (char *p = v; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) { *p = '_'; }
    }
    bool con_fallos = (httpd_query_key_value(q, "incompleto", inc, sizeof inc) == ESP_OK);
    /* HISTORIAL DEL VEHICULO: /data/viaje.tar?v=vehiculo&hist=1
     *
     * No es un viaje (no tiene resumen.txt ni estado), asi que no puede pasar
     * por las comprobaciones de "cerrado"/"en curso". Son los apuntes que no son
     * de ningun viaje y, desde el 14-oct-2026, los de OTRA pantalla cuando el
     * viaje abierto no era suyo: hasta ahora eso no salia en ninguna lista. */
    bool hist = (httpd_query_key_value(q, "hist", inc, sizeof inc) == ESP_OK);

    char dir[160], nombre[128];
    if (hist) snprintf(dir, sizeof(dir), VEHICULO_DIR);
    else      snprintf(dir, sizeof(dir), "/sdcard/viajes/%s", v);

    /* Los tres stat de aqui tocan la tarjeta, asi que van BAJO EL CERROJO como
     * todo lo demas de este fichero. Estaban sueltos (24-ago-2026): si la camara
     * estaba con su GDMA justo en ese instante, es la receta del "DMA timeout
     * 0x107" y la SD pillada -- el mismo fallo de julio, en el unico sitio del
     * fichero donde se habia colado. Se hace un solo lock para los tres en vez
     * de tres seguidos: son operaciones de microsegundos y asi la camara no se
     * mete entre medias. */
    struct stat st;
    bool existe, incompleto, cerrado;
    char marca[200];
    if (!camera_sd_bus_lock(3000)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, "La tarjeta esta ocupada. Prueba otra vez en unos segundos.");
        return ESP_OK;
    }
    existe = (stat(dir, &st) == 0);
    snprintf(marca, sizeof(marca), "%s/INCOMPLETO.txt", dir);
    incompleto = existe && (stat(marca, &st) == 0);
    snprintf(marca, sizeof(marca), "%s/resumen.txt", dir);
    cerrado = existe && (stat(marca, &st) == 0);
    camera_sd_bus_unlock();

    if (!existe) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "ese viaje no existe");
        return ESP_FAIL;
    }


    /* UN VIAJE QUE LA P4 TIENE ABIERTO NO SE SIRVE, AUNQUE TENGA resumen.txt
     * (auditoria del 16-oct-2026). El "cerrado" de arriba es un stat() de
     * resumen.txt, y ese fichero puede existir con el viaje todavia abierto en
     * la NVS: el cierre escribe el resumen, y si el commit del estado falla
     * despues (507 de NVS) el fin se reintenta pero el fichero ya esta. Tambien
     * cabe entre el rename() del resumen y el estado_set() del cierre.
     *
     * Servirlo ahi es dar por bueno un viaje que la cabina sigue grabando: el
     * usuario se lo baja creyendo que esta cerrado y los apuntes que lleguen
     * despues ya no entran en el (el resumen esta escrito). Se pregunta a quien
     * lo sabe -- la NVS -- y se contesta lo mismo que para uno en curso. */
    if (!hist && viaje_es_el_abierto(v)) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "Ese viaje sigue ABIERTO en la P4 (su cierre no "
                                "llego a cuajar): finalizalo en la pantalla de la "
                                "cabina antes de bajarlo.");
        return ESP_OK;
    }

    /* Un viaje descartado (op_descartar en config_server_viaje.c, carpeta
     * renombrada a DESCARTADO_<nombre>) nunca tiene resumen.txt -- se
     * aparto antes de cerrarse, a proposito, y op_descartar conserva los
     * datos por si hace falta rescatar algo. Exigirle "cerrado" lo dejaba
     * sin poder bajarse nunca, con un 409 que ademas mentia ("sigue en
     * curso... finalizalo en la cabina") sobre algo que ya no se puede
     * finalizar. El propio nombre de carpeta ya lleva la marca. Detectado
     * por el usuario el 09-sep-2026. */
    bool descartado = !hist && !strncmp(v, "DESCARTADO_", 11);

    if (!hist && !cerrado && !descartado) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "Ese viaje sigue en curso. Finalizalo en la pantalla "
                                "de la cabina antes de bajarlo.");
        return ESP_OK;
    }
    if (!hist && incompleto && !con_fallos) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "A ese viaje le faltan apuntes. Bajalo desde "
                                "/data/viajes, que avisa de lo que falta.");
        return ESP_OK;
    }

    if (hist) snprintf(nombre, sizeof(nombre), "vehiculo.tar");
    else      snprintf(nombre, sizeof(nombre), "%s%s.tar", v, incompleto ? "_INCOMPLETO" : "");

    /* EL MAPA DEL VIAJE, AL SERVIRLO (02-nov-2026). Se genera aqui y no antes: a
     * este punto ya se sabe que el viaje se va a servir de verdad (esta cerrado,
     * no es el que la P4 tiene abierto ni le faltan apuntes). Hacerlo antes
     * dejaba un viaje.gpx a medias en la carpeta de un viaje que luego se
     * contestaba con 409/503, y como el .gpx ya existia, el cierre tampoco lo
     * reemplazaba (el rename de FatFs no pisa): mapa roto para siempre.
     * Sirve tambien para los viajes cerrados con versiones que aun no lo hacian. */
    if (!hist && camera_sd_bus_lock(3000)) {
        viaje_gpx_generar(dir);
        camera_sd_bus_unlock();
    }

    const char *dirs[1]     = { dir };
    const char *prefixes[1] = { hist ? "vehiculo" : v };
    return tar_send_dirs(req, nombre, dirs, prefixes, 1);
}

/* ── /data/capturas.tar: SOLO LAS ULTIMAS CAPTURAS (09-nov-2026) ────────────
 *
 * El paquete llego a pesar 32 MB: la carpeta /sdcard/screenshots acumula las
 * capturas de pantalla del carrusel de documentacion y por un movil con el
 * Wi-Fi flojo el .tar se cortaba a mitad ("Connection closed while receiving
 * data" en la app). Ahora se mandan SOLO las CAPTURAS_NUEVAS mas recientes por
 * fecha; las demas SIGUEN EN LA TARJETA (esto no borra nada), simplemente no
 * viajan en el .tar. Con una tanda de capturas -- que es lo que hace falta para
 * las figuras del manual -- va de sobra. */
#define CAPTURAS_NUEVAS       24
#define CAPTURAS_NOMBRE_MAX   64

typedef struct {
    char   nombre[CAPTURAS_NOMBRE_MAX];
    time_t mtime;
} captura_t;

/* Las 'max' capturas mas recientes de 'dir', de mas nueva a mas vieja.
 * readdir/stat tocan la tarjeta: el llamante tiene que llevar el cerrojo. */
static int capturas_recientes(const char *dir, captura_t *out, int max, bool *error)
{
    DIR *d = sd_opendir(dir);
    if (!d) {
        /* ENOENT = todavia no hay capturas; otro error de SD SI es un fallo que
         * no debe acabar en un .tar valido sin ellas (D1). */
        if (errno != ENOENT && error) *error = true;
        return 0;
    }
    int n = 0;
    struct dirent *de;
    for (;;) {
        errno = 0;
        de = readdir(d);
        if (!de) {
            if (errno != 0 && error) *error = true;
            break;
        }
        if (de->d_name[0] == '.') continue;
        if (strlen(de->d_name) >= CAPTURAS_NOMBRE_MAX) continue;
        /* Los .tmp/.bak no viajan (I9/D1): un .tmp es una captura en curso y un
         * .bak un resto de publicar; no deben ocupar una de las 24 plazas ni
         * colarse como captura buena. */
        {
            const size_t nlen = strlen(de->d_name);
            if ((nlen > 4 && strcmp(de->d_name + nlen - 4, ".tmp") == 0) ||
                (nlen > 4 && strcmp(de->d_name + nlen - 4, ".bak") == 0))
                continue;
        }
        char ruta[400];
        snprintf(ruta, sizeof ruta, "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(ruta, &st) != 0) {
            if (errno != ENOENT && error) *error = true;
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_size <= 0) continue;
        /* insercion ordenada de mas nueva a mas vieja, con tope 'max' */
        int pos = 0;
        while (pos < n && out[pos].mtime >= st.st_mtime) pos++;
        if (pos >= max) continue;                 /* mas vieja que las guardadas */
        int last = (n < max) ? n : max - 1;
        for (int k = last; k > pos; k--) out[k] = out[k - 1];
        snprintf(out[pos].nombre, sizeof out[pos].nombre, "%s", de->d_name);
        out[pos].mtime = st.st_mtime;
        if (n < max) n++;
    }
    if (sd_closedir(d) != 0 && error) *error = true;
    return n;
}

static esp_err_t handle_tar_capturas(httpd_req_t *req)
{
    if (!datalogger_sd_montada()) {
        httpd_resp_set_status(req, "507 Insufficient Storage");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, "No hay tarjeta SD montada.");
        return ESP_OK;
    }
    captura_t *caps = heap_caps_malloc(sizeof(captura_t) * CAPTURAS_NUEVAS,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!caps) caps = malloc(sizeof(captura_t) * CAPTURAS_NUEVAS);
    char *buf = malloc(8192);
    if (!caps || !buf) {
        free(caps); free(buf);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    if (!camera_sd_bus_lock(3000)) {
        free(caps); free(buf);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, "La tarjeta esta ocupada. Prueba otra vez en unos segundos.");
        return ESP_OK;
    }
    bool list_err = false;
    const int n = capturas_recientes("/sdcard/screenshots", caps, CAPTURAS_NUEVAS,
                                     &list_err);
    camera_sd_bus_unlock();
    if (list_err) {
        free(buf);
        free(caps);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "no he podido leer la tarjeta completa");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "capturas.tar: %d capturas (las mas recientes, tope %d)", n, CAPTURAS_NUEVAS);

    httpd_resp_set_type(req, "application/x-tar");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=capturas.tar");

    uint8_t hdr[TAR_BLOCK];
    size_t bytes_since_yield = 0;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        char ruta[400];
        snprintf(ruta, sizeof ruta, "/sdcard/screenshots/%s", caps[i].nombre);
        /* Abrir ANTES de anunciar la cabecera (mismo motivo que en
         * tar_stream_dir: anunciar bytes que luego no llegan desalinea el .tar). */
        if (!camera_sd_bus_lock(3000)) { ok = false; break; }
        struct stat st;
        FILE *f = NULL;
        bool omitir = false, fallo = false;
        errno = 0;
        int sr = stat(ruta, &st);
        int se = errno;
        if (sr != 0) {
            /* D1: solo ENOENT (captura rotada entre el listado y aqui) se puede
             * omitir; un EIO u otro fallo aborta el .tar SIN bloque de cierre
             * en vez de entregar uno valido al que le falta la captura. */
            if (se == ENOENT) omitir = true;
            else fallo = true;
        } else if (!S_ISREG(st.st_mode) || st.st_size <= 0) {
            fallo = true;
        } else {
            errno = 0;
            f = fopen(ruta, "rb");
            if (!f) {
                if (errno == ENOENT) omitir = true;
                else fallo = true;
            } else {
                /* EL LECTOR SE REGISTRA DENTRO DEL CERROJO, ANTES DEL FOPEN
                 * (A13-N1, auditoria del 29-nov-2026; mismo patrón que
                 * tar_stream_dir, que este camino no habia aplicado). */
                sd_reader_abrir();
            }
        }
        camera_sd_bus_unlock();
        if (fallo) { ok = false; break; }
        if (omitir) continue;

        tar_build_header(hdr, caps[i].nombre, st.st_size, st.st_mtime);
        if (httpd_resp_send_chunk(req, (const char *)hdr, TAR_BLOCK) != ESP_OK) ok = false;

        size_t remaining = ok ? (size_t)st.st_size : 0;
        while (remaining > 0) {
            size_t to_read = remaining > 8192 ? 8192 : remaining;
            if (!camera_sd_bus_lock(3000)) { ok = false; break; }
            size_t m = fread(buf, 1, to_read, f);
            camera_sd_bus_unlock();
            if (m == 0) { ok = false; break; }
            if (httpd_resp_send_chunk(req, buf, m) != ESP_OK) { ok = false; break; }
            remaining -= m;
            bytes_since_yield += m;
            if (bytes_since_yield >= 32768) {
                bytes_since_yield = 0;
                vTaskDelay(1);   /* ceder CPU a LVGL/WDT/WiFi */
            }
        }
        bool got_lock = camera_sd_bus_lock_wait(5000);
        if (!got_lock) ESP_LOGW(TAG, "fclose sin cerrojo SD tras 5s de espera");
        fclose(f);
        if (got_lock) camera_sd_bus_unlock();
        sd_reader_cerrar();
        if (!ok) break;

        size_t pad = (TAR_BLOCK - (st.st_size % TAR_BLOCK)) % TAR_BLOCK;
        if (pad > 0) {
            uint8_t zero[TAR_BLOCK] = {0};
            if (httpd_resp_send_chunk(req, (const char *)zero, pad) != ESP_OK) {
                ok = false;
                break;
            }
        }
    }
    free(buf);
    free(caps);
    if (!ok) return ESP_FAIL;

    uint8_t zeros[TAR_BLOCK * 2] = {0};
    httpd_resp_send_chunk(req, (const char *)zeros, sizeof zeros);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

esp_err_t handle_data_capturas_tar(httpd_req_t *req)
{
    /* Descarga de datos: las dos claves valen (ver REQUIRE_AUTH_PORTAL_O_ADMIN). */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    return handle_tar_capturas(req);
}

esp_err_t handle_data_vigilancia_tar(httpd_req_t *req)
{
    /* Descarga de datos: las dos claves valen (ver REQUIRE_AUTH_PORTAL_O_ADMIN). */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    return handle_tar_dir_of_subdirs(req, "/sdcard/vigilancia", "vigilancia", "vigilancia.tar");
}

/* ── /data/config.tar: EL RESPALDO DE CONFIGURACION, DE VERDAD ──────────────
 *
 * Esto empaquetaba /sdcard/config_backup, una CARPETA QUE NO EXISTE: el respaldo
 * es el fichero suelto /sdcard/config_backup.json (ver config_backup.h). El
 * ENOENT se tomaba por "cero entradas, correcto", asi que el enlace de la pagina
 * de descargas devolvia 200 con un .tar de 1 KB y cero ficheros -- justo cuando
 * el usuario lo pulsaba para guardarse la configuracion antes de tocar algo
 * (auditoria del 27-oct-2026, M5).
 *
 * Ahora se manda ese fichero como una entrada de .tar (config_backup.json), y si
 * no existe se dice con un 404 en texto plano en vez de un .tar vacio con pinta
 * de bueno. */
esp_err_t handle_data_config_tar(httpd_req_t *req)
{
    /* STRICT, y con razon (revision del 09-nov-2026): el export NUEVO ya no
     * mete las claves AES (config_backup.c las excluye a proposito), pero el
     * fichero que hoy hay en la tarjeta puede ser de una version anterior y SI
     * llevarlas -- el de esta placa (config_backup.json del 2026-07-09) las
     * lleva. Abrir esto a la clave del portal las entregaria. Se descarga una
     * vez al ano y la app manda la de admin, asi que no cuesta nada. */
    REQUIRE_AUTH_STRICT(req);

    struct stat st;
    if (!camera_sd_bus_lock(3000)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, "La tarjeta esta ocupada. Prueba otra vez en unos segundos.");
        return ESP_OK;
    }
    /* A2-03 (auditoria del 07-dic-2026): el lector se registraba 16 lineas mas
     * abajo, DESPUES de soltar este cerrojo: en ese hueco "Soltar tarjeta" veia
     * sd_reader_cuantos()==0 y desmontaba con el FILE* ya abierto (el patron de
     * A13-N1 que el resto del fichero ya habia corregido). Se registra DENTRO
     * del cerrojo, ANTES del fopen, y se cierra si no hay fichero. */
    sd_reader_abrir();
    int sr = stat(CONFIG_BACKUP_PATH, &st);
    int e_stat = errno;
    FILE *f = (sr == 0 && st.st_size > 0) ? fopen(CONFIG_BACKUP_PATH, "rb") : NULL;
    int e_open = errno;
    if (!f) sd_reader_cerrar();   /* cada abrir() tiene su cerrar(), pase lo que pase */
    camera_sd_bus_unlock();
    if (!f) {
        /* "NO HAY RESPALDO" NO ES "NO SE PUDO LEER": se distinguen. */
        bool no_hay = (sr != 0 && e_stat == ENOENT) || (sr == 0 && e_open == ENOENT);
        ESP_LOGW(TAG, "config.tar: %s (%s)", no_hay ? "no hay respaldo" : "no puedo abrirlo",
                 esp_err_to_name(no_hay ? ESP_ERR_NOT_FOUND : ESP_FAIL));
        if (no_hay) {
            httpd_resp_set_status(req, "404 Not Found");
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_sendstr(req, "Todavia no hay ningun respaldo de configuracion en "
                                    "la tarjeta. Se crea desde Ajustes -> About.");
        } else {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD");
        }
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/x-tar");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=config.tar");

    uint8_t hdr[TAR_BLOCK];
    tar_build_header(hdr, "config_backup.json", (size_t)st.st_size, st.st_mtime);
    char *buf = malloc(8192);
    bool ok = (buf != NULL);
    if (ok && httpd_resp_send_chunk(req, (const char *)hdr, TAR_BLOCK) != ESP_OK) ok = false;

    size_t remaining = ok ? (size_t)st.st_size : 0;
    while (remaining > 0) {
        size_t to_read = remaining > 8192 ? 8192 : remaining;
        if (!camera_sd_bus_lock(3000)) { ok = false; break; }
        size_t n = fread(buf, 1, to_read, f);
        camera_sd_bus_unlock();
        if (n == 0) { ok = false; break; }   /* lectura corta: cortar es lo honesto */
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) { ok = false; break; }
        remaining -= n;
    }
    if (ok) {
        size_t pad = (TAR_BLOCK - ((size_t)st.st_size % TAR_BLOCK)) % TAR_BLOCK;
        if (pad > 0) {
            uint8_t zero[TAR_BLOCK] = {0};
            if (httpd_resp_send_chunk(req, (const char *)zero, pad) != ESP_OK) ok = false;
        }
    }
    free(buf);
    bool got_lock = camera_sd_bus_lock_wait(5000);
    if (!got_lock) ESP_LOGW(TAG, "fclose sin cerrojo SD tras 5s de espera");
    fclose(f);
    if (got_lock) camera_sd_bus_unlock();
    sd_reader_cerrar();

    if (!ok) {
        /* Ya hay bytes enviados: lo unico honesto es cortar sin bloque de cierre. */
        return ESP_FAIL;
    }
    uint8_t zeros[TAR_BLOCK * 2] = {0};
    httpd_resp_send_chunk(req, (const char *)zeros, sizeof zeros);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Logs de sistema: /sdcard/logs/<YYYYMMDD>/log_*.txt y crash_*.txt, una
 * subcarpeta por dia. */
esp_err_t handle_data_logs_tar(httpd_req_t *req)
{
    /* Descarga de datos: las dos claves valen (ver REQUIRE_AUTH_PORTAL_O_ADMIN). */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    return handle_tar_dir_of_subdirs(req, "/sdcard/logs", "logs", "logs.tar");
}
