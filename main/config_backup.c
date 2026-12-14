#include "config_backup.h"
#include "config_storage.h"
#include "alerts.h"
#include "frigo.h"
#include "cJSON.h"
#include "audio_es8311.h"            /* volumen y silencio: ajustes de Sonido */
#include "data/backup_secretos.h"    /* blob cifrado de secretos (14-dic-2026) */
#include "portal/config_server_auth.h"   /* credenciales de administracion */

#include <stdio.h>
#include <unistd.h>   /* unlink(), fsync(): publicar el respaldo sin dejarlo a medias */
#include <errno.h>
#include <string.h>
#include <sys/stat.h>   /* stat(): saber si ya hay un respaldo antes de publicar */
#include <strings.h>   /* strcasecmp: casar MACs al recuperar la clave AES de NVS */
#include <stdlib.h>
#include <stdint.h>
#include "esp_log.h"
#include "camera.h"   /* camera_sd_bus_lock: serializar SD con la camara */

static const char *TAG = "CFG_BAK";

/* Clave AES en 32 hex, para meterla en el blob de secretos. */
static void hex_encode(const uint8_t *in, size_t n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2]     = hx[in[i] >> 4];
        out[i * 2 + 1] = hx[in[i] & 0x0F];
    }
    out[n * 2] = '\0';
}

static int hex_decode(const char *hex, uint8_t *out, size_t n)
{
    if (strlen(hex) < n * 2) return -1;
    for (size_t i = 0; i < n; i++) {
        char a = hex[i * 2], b = hex[i * 2 + 1];
        int va = (a >= '0' && a <= '9') ? a - '0'
               : (a >= 'a' && a <= 'f') ? a - 'a' + 10
               : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
        int vb = (b >= '0' && b <= '9') ? b - '0'
               : (b >= 'a' && b <= 'f') ? b - 'a' + 10
               : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
        if (va < 0 || vb < 0) return -1;
        out[i] = (uint8_t)((va << 4) | vb);
    }
    return 0;
}

esp_err_t config_backup_export(const char *path)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", 1);

    /* Display */
    cJSON *disp = cJSON_AddObjectToObject(root, "display");
    uint8_t bri = 80;
    load_brightness(&bri);
    cJSON_AddNumberToObject(disp, "brightness", bri);

    uint8_t view_mode = 6;   /* Overview: mismo defecto que ui.c / config_storage.c */
    load_ui_view_mode(&view_mode);
    cJSON_AddNumberToObject(disp, "view_mode", view_mode);

    char tz[48] = {0};
    load_timezone(tz, sizeof(tz));
    cJSON_AddStringToObject(disp, "timezone", tz);

    /* Night mode */
    bool nm_en = false;
    uint8_t nm_s = 22, nm_e = 7;
    load_night_mode(&nm_en, &nm_s, &nm_e);
    cJSON *nm = cJSON_AddObjectToObject(disp, "night_mode");
    cJSON_AddBoolToObject(nm, "enabled", nm_en);
    cJSON_AddNumberToObject(nm, "start_h", nm_s);
    cJSON_AddNumberToObject(nm, "end_h", nm_e);

    /* Screensaver */
    bool ss_en = false;
    uint8_t ss_bri = 30;
    uint16_t ss_to = 60;
    load_screensaver_settings(&ss_en, &ss_bri, &ss_to);
    uint8_t ss_mode = 0, ss_period = 5;
    load_screensaver_mode(&ss_mode, &ss_period);
    cJSON *ss = cJSON_AddObjectToObject(disp, "screensaver");
    cJSON_AddBoolToObject(ss, "enabled", ss_en);
    cJSON_AddNumberToObject(ss, "brightness", ss_bri);
    cJSON_AddNumberToObject(ss, "timeout_s", ss_to);
    cJSON_AddNumberToObject(ss, "mode", ss_mode);
    cJSON_AddNumberToObject(ss, "rotate_period_min", ss_period);

    /* Splash (0 = sin logo, 1 = logo de la furgo) */
    uint8_t splash = 1;
    load_splash_mode(&splash);
    cJSON_AddNumberToObject(disp, "splash", splash);

    /* Sonido: volumen y silencio (Ajustes -> Sonido y alertas) */
    cJSON *aud = cJSON_AddObjectToObject(root, "audio");
    cJSON_AddNumberToObject(aud, "volume", audio_get_volume());
    cJSON_AddBoolToObject(aud, "mute", audio_is_muted());

    /* Auto-encendido (luz + bomba) al arranque */
    bool autostart = false;
    load_autostart_loads(&autostart);
    cJSON *ne = cJSON_AddObjectToObject(root, "ne185");
    cJSON_AddBoolToObject(ne, "autostart", autostart);

    /* Alerts */
    cJSON *al = cJSON_AddObjectToObject(root, "alerts");
    cJSON_AddNumberToObject(al, "freezer_minutes", alerts_get_freezer_minutes());
    cJSON_AddNumberToObject(al, "freezer_temp_c", alerts_get_freezer_temp_c());
    cJSON_AddNumberToObject(al, "soc_critical", alerts_get_soc_critical());
    cJSON_AddNumberToObject(al, "soc_warning", alerts_get_soc_warning());

    /* Wi-Fi: aqui solo lo que no es secreto (el SSID, si esta encendido y la
     * pagina inicial del portal); la CLAVE va en el blob cifrado "secrets". */
    char ssid[33] = {0}, pass[65] = {0};
    size_t ssid_len = sizeof(ssid), pass_len = sizeof(pass);
    uint8_t wifi_en = 0;
    load_wifi_config(ssid, &ssid_len, pass, &pass_len, &wifi_en);
    uint8_t portal_page = 2;
    {
        nvs_handle_t h;
        if (nvs_open("wifi", NVS_READONLY, &h) == ESP_OK) {
            nvs_get_u8(h, "portal_page", &portal_page);
            nvs_close(h);
        }
    }
    cJSON *wf = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddStringToObject(wf, "ssid", ssid);
    cJSON_AddBoolToObject(wf, "enabled", wifi_en != 0);
    cJSON_AddNumberToObject(wf, "portal_page", portal_page);

    /* Victron devices: MAC/nombre/encendido en claro (no son secretos); la
     * clave AES va en el blob cifrado "secrets" (ver data/backup_secretos.h). */
    cJSON *vict = cJSON_AddArrayToObject(root, "victron_devices");
    victron_device_config_t devs[VICTRON_MAX_DEVICES];
    uint8_t count = 0;
    load_victron_devices(devs, &count, VICTRON_MAX_DEVICES);
    for (uint8_t i = 0; i < count; i++) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "mac", devs[i].mac_address);
        cJSON_AddStringToObject(d, "name", devs[i].device_name);
        cJSON_AddBoolToObject(d, "enabled", devs[i].enabled);
        cJSON_AddItemToArray(vict, d);
    }

    /* ── Secretos, en un blob cifrado ──────────────────────────────────────
     * Desde el 14-dic-2026 la copia SI lleva las claves: la placa del banco
     * perdio la NVS entera y con ella las 3 AES de Victron (y la del Wi-Fi y
     * la de administracion), que hubo que volver a escribir a mano. Antes se
     * dejaban fuera porque el JSON se sirve en /data/config.tar; ahora
     * config.tar pide la clave de administracion (REQUIRE_AUTH_STRICT) y
     * ademas las claves van cifradas (AES-256-GCM, clave derivada de la MAC
     * de esta placa, sin nada que el dueno tenga que recordar; ver
     * data/backup_secretos.h). Formato viejo (aes_key_hex en claro) sigue
     * entrando al importar. */
    cJSON *sec = cJSON_CreateObject();
    if (sec) {
        cJSON_AddStringToObject(sec, "wifi_pass", pass);
        char adm_user[33] = {0}, adm_pass[33] = {0};
        config_server_get_admin_credentials(adm_user, sizeof adm_user,
                                            adm_pass, sizeof adm_pass);
        cJSON_AddStringToObject(sec, "admin_user", adm_user);
        cJSON_AddStringToObject(sec, "admin_pass", adm_pass);
        cJSON *sv = cJSON_AddArrayToObject(sec, "victron");
        for (uint8_t i = 0; i < count && sv; i++) {
            char khex[33];
            hex_encode(devs[i].aes_key, 16, khex);
            cJSON *d = cJSON_CreateObject();
            cJSON_AddStringToObject(d, "mac", devs[i].mac_address);
            cJSON_AddStringToObject(d, "key", khex);
            cJSON_AddItemToArray(sv, d);
        }
        char mac_placa[24] = "";
        cJSON *blob = NULL;
        if (backup_mac_placa(mac_placa, sizeof mac_placa))
            blob = backup_secretos_cifrar(mac_placa, sec);
        if (blob) {
            cJSON_AddItemToObject(root, "secrets", blob);
        } else {
            /* Se exporta el resto, pero que se sepa: sin secretos la copia NO
             * devuelve las claves. */
            ESP_LOGE(TAG, "NO he podido cifrar los secretos: la copia sale SIN claves AES/Wi-Fi/admin");
        }
        cJSON_Delete(sec);
    }

    /* Frigo: SOLO los ajustes de mando (umbrales del ventilador, suelo y SoC
     * del modo solar). NO se exportan la asignacion de sondas ni sus
     * direcciones: van atadas al cableado fisico de esta furgo y restaurarlas
     * en otra pantalla seria peor que no restaurar nada (19-nov-2026).
     * Asi "restaurar la configuracion" de verdad deja el frigo como estaba y no
     * de fabrica. */
    frigo_state_t fr;
    frigo_get_state_copy(&fr);
    cJSON *frigo = cJSON_AddObjectToObject(root, "frigo");
    cJSON_AddNumberToObject(frigo, "t_min", fr.T_min);
    cJSON_AddNumberToObject(frigo, "t_max", fr.T_max);
    cJSON_AddNumberToObject(frigo, "fan_min_pct", fr.fan_min_pct);
    cJSON_AddBoolToObject(frigo, "sol_enabled", frigo_solar_get_enabled());
    cJSON_AddNumberToObject(frigo, "sol_soc_on", frigo_solar_get_soc_on());
    cJSON_AddNumberToObject(frigo, "sol_soc_off", frigo_solar_get_soc_off());
    /* Nivel del termostato apuntado a mano (-1 si todavia sin apuntar) */
    {
        const uint8_t termo = frigo_termo_get();
        cJSON_AddNumberToObject(frigo, "termo",
                                termo <= FRIGO_TERMO_MAX ? (int)termo : -1);
    }

    /* Victron debug */
    bool vdbg = false;
    load_victron_debug(&vdbg);
    cJSON_AddBoolToObject(root, "victron_debug", vdbg);

    char *json = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json) return ESP_FAIL;

    /* Sin cerrojo no se toca la SD: escribir pisando el GDMA de la camara es lo
     * que acaba en "DMA timeout" y tarjeta pillada. 2026-07-26. */
    if (!camera_sd_bus_lock(3000)) {
        free(json);
        ESP_LOGW(TAG, "tarjeta ocupada por la camara: no se exporta");
        return ESP_ERR_TIMEOUT;
    }

    /* ARB-A2-N1 (auditoria del 07-dic-2026): antes se abria el destino con "w"
     * y, si el fwrite/fclose no cuadraba, se hacia unlink(path). O sea: un
     * export fallido (tarjeta llena, SD que se cae) se llevaba por delante el
     * UNICO respaldo bueno que habia y dejaba cero respaldos. Ahora se escribe
     * en "<path>.tmp" y solo se publica cuando esta entero (fflush + fsync +
     * fclose, como config_server_viaje.c con el resumen del viaje). El respaldo
     * anterior no se toca hasta ese momento; si algo falla, se borra el .tmp y
     * el bueno sigue ahi. Vale tambien para /data/config.tar, que sirve
     * CONFIG_BACKUP_PATH: por el nombre bueno nunca aparece un fichero a medias
     * (el .tmp no se sirve). */
    char tmp[160], bak[160];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp ||
        snprintf(bak, sizeof bak, "%s.bak", path) >= (int)sizeof bak) {
        camera_sd_bus_unlock();
        free(json);
        ESP_LOGE(TAG, "ruta de respaldo demasiado larga: %s", path);
        return ESP_FAIL;
    }
    FILE *fp = fopen(tmp, "w");
    if (!fp) {
        camera_sd_bus_unlock();
        free(json);
        ESP_LOGE(TAG, "fopen %s", tmp);
        return ESP_FAIL;
    }
    size_t len = strlen(json);
    size_t wrote = fwrite(json, 1, len, fp);
    /* EL fclose SE MIRA (auditoria del 25-nov-2026, H-25): con stdio el error real
     * (tarjeta llena, extraida, E/S que no responde) sale al cerrar, no en el
     * fwrite. Y el fsync va ANTES del fclose (fflush primero: el fsync es sobre
     * el descriptor y lo que siga en el buffer de stdio no llegaria). */
    bool sinc = (fflush(fp) == 0);
    if (sinc && fsync(fileno(fp)) != 0) sinc = false;
    const int cierre = fclose(fp);
    if (!sinc || cierre != 0 || wrote != len) {
        ESP_LOGE(TAG, "NO se ha exportado: %s (%u de %u bytes, fflush/fsync=%d, fclose=%d)",
                 tmp, (unsigned)wrote, (unsigned)len, sinc ? 1 : 0, cierre);
        unlink(tmp);   /* solo el temporal: el respaldo ANTERIOR no se toca */
        camera_sd_bus_unlock();
        free(json);
        return ESP_FAIL;
    }

    /* Publicar el .tmp con el nombre bueno. En FatFs rename() NO pisa el
     * destino (FR_EXIST), asi que si ya hay respaldo se aparta a .bak, se pone
     * el nuevo y solo entonces se borra el .bak; si el segundo rename falla se
     * devuelve el viejo a su sitio. En ningun momento se queda sin respaldo. */
    struct stat st;
    const int hay = (stat(path, &st) == 0);
    if (!hay && errno != ENOENT) {
        ESP_LOGE(TAG, "no puedo mirar el respaldo anterior %s (%s): no publico el nuevo",
                 path, strerror(errno));
        unlink(tmp);
        camera_sd_bus_unlock();
        free(json);
        return ESP_FAIL;
    }
    if (!hay) {
        if (rename(tmp, path) != 0) {
            ESP_LOGE(TAG, "no he podido renombrar %s a %s", tmp, path);
            unlink(tmp);
            camera_sd_bus_unlock();
            free(json);
            return ESP_FAIL;
        }
    } else {
        unlink(bak);                          /* resto de un intento anterior */
        if (rename(path, bak) != 0) {         /* 1) apartar el bueno */
            ESP_LOGE(TAG, "no he podido apartar %s: el respaldo anterior se queda como estaba", path);
            unlink(tmp);
            camera_sd_bus_unlock();
            free(json);
            return ESP_FAIL;
        }
        if (rename(tmp, path) != 0) {         /* 2) poner el nuevo */
            ESP_LOGE(TAG, "no he podido poner el respaldo nuevo en %s", path);
            if (rename(bak, path) != 0)
                ESP_LOGE(TAG, "OJO: el respaldo anterior se ha quedado en %s", bak);
            unlink(tmp);
            camera_sd_bus_unlock();
            free(json);
            return ESP_FAIL;
        }
        if (unlink(bak) != 0) ESP_LOGW(TAG, "no he podido borrar %s (sobra)", bak);
    }
    camera_sd_bus_unlock();
    free(json);
    ESP_LOGI(TAG, "Exportado: %s (%u bytes)", path, (unsigned)wrote);
    return ESP_OK;
}

/* Valor entero de un campo, COMPROBANDO EL RANGO (auditoria del 25-nov-2026,
 * H-16). Antes se hacia (uint8_t)v->valueint sin mirar: un 286 se convierte en 30
 * y se aplica en silencio -- el mismo fallo que este fichero ya corrigio para el
 * frigo. Si el valor no esta entre min y max, se deja el defecto. */
static int campo_rango(const cJSON *obj, const char *clave, int min, int max, int def)
{
    const cJSON *v = obj ? cJSON_GetObjectItem(obj, clave) : NULL;
    if (!v || !cJSON_IsNumber(v)) return def;
    int n = v->valueint;
    if (n < min) n = min;
    if (n > max) n = max;
    return n;
}

esp_err_t config_backup_import(const char *path)
{
    /* Sin cerrojo no se toca la SD (ver config_backup_export). 2026-07-26. */
    if (!camera_sd_bus_lock(3000)) {
        ESP_LOGW(TAG, "tarjeta ocupada por la camara: no se importa");
        return ESP_ERR_TIMEOUT;
    }
    FILE *fp = fopen(path, "r");
    if (!fp) { camera_sd_bus_unlock(); ESP_LOGE(TAG, "No se puede abrir %s", path); return ESP_FAIL; }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 32 * 1024) { fclose(fp); camera_sd_bus_unlock(); return ESP_FAIL; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); camera_sd_bus_unlock(); return ESP_ERR_NO_MEM; }
    /* EL fread SE COMPRUEBA (auditoria del 25-nov-2026, H-16): si la lectura es
     * corta, lo que queda hasta buf[sz] es heap sin inicializar y cJSON lo
     * interpretaba como JSON. Se exige la lectura entera. */
    const size_t leido = fread(buf, 1, (size_t)sz, fp);
    const bool corto = (leido != (size_t)sz) || (ferror(fp) != 0);
    fclose(fp);
    if (corto) {
        camera_sd_bus_unlock();
        free(buf);
        ESP_LOGE(TAG, "no he podido leer %s entero (%u de %ld): no importo nada",
                 path, (unsigned)leido, sz);
        return ESP_FAIL;
    }
    buf[sz] = 0;
    camera_sd_bus_unlock();

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) { ESP_LOGE(TAG, "JSON invalido"); return ESP_FAIL; }

    /* Secretos cifrados (14-dic-2026): si vienen, se descifran aqui y se usan
     * mas abajo (clave Wi-Fi, administracion, claves AES de Victron). Si el
     * bloque no viene (backup viejo) o no descifra, se importa el resto y las
     * claves se quedan como estan. */
    cJSON *sec = NULL;
    cJSON *sec_blob = cJSON_GetObjectItem(root, "secrets");
    if (sec_blob) {
        sec = backup_secretos_descifrar(sec_blob);
        if (!sec)
            ESP_LOGW(TAG, "secretos de la copia: no se pueden descifrar; se importa el resto y las claves se quedan como estan");
    }
    const char *sec_wifi_pass = NULL, *sec_adm_user = NULL, *sec_adm_pass = NULL;
    if (sec) {
        const cJSON *sv;
        sv = cJSON_GetObjectItem(sec, "wifi_pass");  if (cJSON_IsString(sv)) sec_wifi_pass = sv->valuestring;
        sv = cJSON_GetObjectItem(sec, "admin_user"); if (cJSON_IsString(sv)) sec_adm_user = sv->valuestring;
        sv = cJSON_GetObjectItem(sec, "admin_pass"); if (cJSON_IsString(sv)) sec_adm_pass = sv->valuestring;
    }

    /* Display */
    cJSON *disp = cJSON_GetObjectItem(root, "display");
    if (disp) {
        cJSON *v;
        if ((v = cJSON_GetObjectItem(disp, "brightness")) && cJSON_IsNumber(v))
            save_brightness((uint8_t)campo_rango(disp, "brightness", 5, 100, 80));
        if ((v = cJSON_GetObjectItem(disp, "view_mode")) && cJSON_IsNumber(v))
            /* 0..6 = UI_VIEW_MODE_COUNT-1 (ver ui/widgets/ui_state.h), no 0..1:
             * el tope estaba en 1 (DEFAULT_BATTERY) y al importar una copia con
             * Overview (6) la vista por defecto pasaba a ser la de bateria.
             * Visto por el dueño el 14-dic-2026: antes de Exportar estaba en
             * Overview y tras Importar salio la bateria. Si se anade un modo
             * nuevo al enum, subir este 6. */
            save_ui_view_mode((uint8_t)campo_rango(disp, "view_mode", 0, 6, 6));
        if ((v = cJSON_GetObjectItem(disp, "timezone")) && cJSON_IsString(v)) {
            /* A8-05 (auditoria del 29-nov-2026): sin limite de longitud, un TZ
             * de >=48 chars se guardaba "bien" y a partir de ahi
             * load_timezone() ya no lo podia releer (nvs_get_str de 48 se
             * queda corto -> fallback "Madrid" para siempre, con el aviso en
             * cada arranque), y uno de >4000 fallaba en nvs_set_str con el
             * retorno ignorado mientras el panel decia "Importado". Se valida
             * AQUI la longitud (<=47, que es lo que cabe en el buffer de
             * lectura; save_timezone de config_storage.c no valida: queda
             * anotado como retoque pendiente alli) y se mira el retorno antes
             * de dar la importacion por buena. */
            if (strlen(v->valuestring) > 47) {
                ESP_LOGW(TAG, "timezone del backup demasiado largo (%u chars): no se importa",
                         (unsigned)strlen(v->valuestring));
            } else {
                esp_err_t te = save_timezone(v->valuestring);
                if (te != ESP_OK) {
                    ESP_LOGW(TAG, "no se pudo guardar el timezone importado: %s",
                             esp_err_to_name(te));
                }
            }
        }

        cJSON *nm = cJSON_GetObjectItem(disp, "night_mode");
        if (nm) {
            bool en = cJSON_IsTrue(cJSON_GetObjectItem(nm, "enabled"));
            int s = campo_rango(nm, "start_h", 0, 23, 22);
            int e = campo_rango(nm, "end_h",   0, 23, 7);
            save_night_mode(en, (uint8_t)s, (uint8_t)e);
        }
        cJSON *ss = cJSON_GetObjectItem(disp, "screensaver");
        if (ss) {
            bool en = cJSON_IsTrue(cJSON_GetObjectItem(ss, "enabled"));
            int b  = campo_rango(ss, "brightness", 0, 100, 30);
            int to = campo_rango(ss, "timeout_s", 5, 3600, 60);
            int md = campo_rango(ss, "mode", 0, 5, 0);
            int pe = campo_rango(ss, "rotate_period_min", 1, 240, 5);
            save_screensaver_settings(en, (uint8_t)b, (uint16_t)to);
            save_screensaver_mode((uint8_t)md, (uint8_t)pe);
        }
        cJSON *jsp = cJSON_GetObjectItem(disp, "splash");
        if (jsp && cJSON_IsNumber(jsp) && (jsp->valueint == 0 || jsp->valueint == 1))
            save_splash_mode((uint8_t)jsp->valueint);
    }

    /* Sonido: volumen (0..100) y silencio */
    cJSON *aud = cJSON_GetObjectItem(root, "audio");
    if (cJSON_IsObject(aud)) {
        const cJSON *v = cJSON_GetObjectItem(aud, "volume");
        if (cJSON_IsNumber(v) && v->valueint >= 0 && v->valueint <= 100 &&
            (double)v->valueint == v->valuedouble)
            audio_set_volume(v->valueint);
        v = cJSON_GetObjectItem(aud, "mute");
        if (cJSON_IsBool(v)) audio_set_mute(cJSON_IsTrue(v));
    }

    /* Auto-encendido (luz + bomba) al arranque */
    cJSON *ne = cJSON_GetObjectItem(root, "ne185");
    if (cJSON_IsObject(ne)) {
        const cJSON *v = cJSON_GetObjectItem(ne, "autostart");
        if (cJSON_IsBool(v)) save_autostart_loads(cJSON_IsTrue(v));
    }

    cJSON *al = cJSON_GetObjectItem(root, "alerts");
    if (al) {
        cJSON *v;
        /* clamp: backup corrupto no debe dejar umbrales absurdos/negativos */
        if ((v = cJSON_GetObjectItem(al, "freezer_minutes")) && cJSON_IsNumber(v)) {
            int m = v->valueint;
            if (m < 0) m = 0;
            if (m > 1440) m = 1440;
            alerts_set_freezer_minutes(m);
        }
        if ((v = cJSON_GetObjectItem(al, "freezer_temp_c")) && cJSON_IsNumber(v)) {
            float t = (float)v->valuedouble;
            if (t < -30.0f) t = -30.0f;
            if (t > 10.0f) t = 10.0f;
            alerts_set_freezer_temp_c(t);
        }
        if ((v = cJSON_GetObjectItem(al, "soc_critical")) && cJSON_IsNumber(v)) {
            int p = v->valueint;
            if (p < 0) p = 0;
            if (p > 100) p = 100;
            alerts_set_soc_critical(p);
        }
        if ((v = cJSON_GetObjectItem(al, "soc_warning")) && cJSON_IsNumber(v)) {
            int p = v->valueint;
            if (p < 0) p = 0;
            if (p > 100) p = 100;
            alerts_set_soc_warning(p);
        }
    }

    /* Wi-Fi: SSID/enabled/portal_page en claro y la CLAVE en el blob de
     * secretos (14-dic-2026). Igual que al guardar el SSID desde Ajustes, el AP
     * no se reaplica en caliente: el nombre y la clave nuevos entran al
     * reiniciar (el import ya reinicia). El boot iguala la clave del portal
     * (http_pass) a la del AP (config_server_ensure_ap_password). */
    cJSON *wf = cJSON_GetObjectItem(root, "wifi");
    if (cJSON_IsObject(wf)) {
        const cJSON *jssid = cJSON_GetObjectItem(wf, "ssid");
        const cJSON *jen   = cJSON_GetObjectItem(wf, "enabled");
        const cJSON *jpp   = cJSON_GetObjectItem(wf, "portal_page");
        const char *ssid = cJSON_IsString(jssid) ? jssid->valuestring : NULL;
        const bool ssid_ok = ssid && ssid[0] && strlen(ssid) <= 32 && cJSON_IsBool(jen);
        const bool clave_ok = sec_wifi_pass && strlen(sec_wifi_pass) >= 8 &&
                              strlen(sec_wifi_pass) <= 64;
        if (ssid_ok || clave_ok) {
            nvs_handle_t h;
            esp_err_t we = ESP_FAIL;
            if (nvs_open("wifi", NVS_READWRITE, &h) == ESP_OK) {
                we = ESP_OK;
                if (ssid_ok) {
                    we = nvs_set_str(h, "ssid", ssid);
                    if (we == ESP_OK) we = nvs_set_u8(h, "enabled", cJSON_IsTrue(jen) ? 1 : 0);
                }
                if (we == ESP_OK && clave_ok) we = nvs_set_str(h, "password", sec_wifi_pass);
                if (we == ESP_OK && cJSON_IsNumber(jpp) &&
                    jpp->valueint >= 0 && jpp->valueint <= 2)
                    we = nvs_set_u8(h, "portal_page", (uint8_t)jpp->valueint);
                if (we == ESP_OK) we = nvs_commit(h);
                nvs_close(h);
            }
            if (we != ESP_OK) {
                ESP_LOGW(TAG, "wifi del backup no restaurado: %s", esp_err_to_name(we));
            } else {
                ESP_LOGI(TAG, "wifi restaurado: ssid=%s, enabled=%d, clave=%s, portal_page=%d",
                         ssid_ok ? ssid : "(sin cambio)",
                         ssid_ok ? (int)(cJSON_IsTrue(jen) ? 1 : 0) : -1,
                         clave_ok ? "si" : "no",
                         cJSON_IsNumber(jpp) ? jpp->valueint : -1);
            }
        } else if (jssid) {
            ESP_LOGW(TAG, "wifi del backup invalido (ssid vacio/>32 o enabled sin valor): no se restaura");
        }
    }

    /* Credenciales de administracion (las de /ota, /keys, /save y config.tar).
     * Solo vienen en el blob cifrado; sin blob (backup viejo) no se tocan.
     * Se aplican al reiniciar, que es lo que hace el import cuando acaba bien. */
    if (sec_adm_pass && strlen(sec_adm_pass) >= 8 && strlen(sec_adm_pass) <= 32) {
        const char *auser = (sec_adm_user && sec_adm_user[0] &&
                             strlen(sec_adm_user) <= 32) ? sec_adm_user : "portal";
        nvs_handle_t h;
        esp_err_t ae = ESP_FAIL;
        if (nvs_open("wifi", NVS_READWRITE, &h) == ESP_OK) {
            ae = nvs_set_str(h, "adm_user", auser);
            if (ae == ESP_OK) ae = nvs_set_str(h, "adm_pass", sec_adm_pass);
            if (ae == ESP_OK) ae = nvs_commit(h);
            nvs_close(h);
        }
        if (ae == ESP_OK)
            ESP_LOGI(TAG, "credenciales de administracion restauradas (se aplican al reiniciar)");
        else
            ESP_LOGW(TAG, "no pude restaurar las credenciales de administracion: %s", esp_err_to_name(ae));
    }

    /* Frigo (19-nov-2026). Se aplica con los setters de siempre, que validan
     * rango y orden; un valor absurdo en el fichero no se aplica y no rompe el
     * resto de la importacion. Los backup antiguos no traen este bloque: se
     * saltan sin mas. */
    cJSON *fr = cJSON_GetObjectItem(root, "frigo");
    if (cJSON_IsObject(fr)) {
        /* Cada valor se aplica SOLO si esta y es del tipo correcto; los setters
         * vuelven a validar el rango y el orden, asi que un fichero retocado a
         * mano no puede dejar el frigo en un estado imposible. */
        /* OJO: el cast a uint8_t va DESPUES de comprobar el rango del JSON. Si no,
         * un 286 del fichero se convierte en 30 y se aplica en silencio: el
         * estado queda valido pero no es el del fichero (auditoria 19-nov-2026).
         * Rango util: 0..255, que es lo que cabe en el tipo. */
        cJSON *v_tmin = cJSON_GetObjectItem(fr, "t_min");
        cJSON *v_tmax = cJSON_GetObjectItem(fr, "t_max");
/* Numero entero y en 0..255: ademas de no desbordar el cast, exige que el
 * valor sea ENTERO (un 45.9 del fichero no se trunca a 45 en silencio). */
#define VALOR_U8_OK(v) (cJSON_IsNumber(v) && (v)->valueint >= 0 && \
                        (v)->valueint <= 255 && \
                        (double)(v)->valueint == (v)->valuedouble)
        if (VALOR_U8_OK(v_tmin) && VALOR_U8_OK(v_tmax)) {
            esp_err_t e = frigo_set_thresholds((uint8_t)v_tmin->valueint,
                                               (uint8_t)v_tmax->valueint);
            if (e != ESP_OK) {
                ESP_LOGW(TAG, "frigo: umbrales %d/%d rechazados (%s), se quedan como estan",
                         v_tmin->valueint, v_tmax->valueint, esp_err_to_name(e));
            }
        }
        cJSON *v_fmin = cJSON_GetObjectItem(fr, "fan_min_pct");
        if (VALOR_U8_OK(v_fmin)) {
            esp_err_t e = frigo_set_fan_min((uint8_t)v_fmin->valueint);
            if (e != ESP_OK) {
                ESP_LOGW(TAG, "frigo: suelo %d%% rechazado (%s)",
                         v_fmin->valueint, esp_err_to_name(e));
            }
        }
        /* El SoC de activacion primero: el de corte se valida contra el. */
        cJSON *v_son  = cJSON_GetObjectItem(fr, "sol_soc_on");
        cJSON *v_soff = cJSON_GetObjectItem(fr, "sol_soc_off");
        if (VALOR_U8_OK(v_son)) {
            esp_err_t e = frigo_solar_set_soc_on((uint8_t)v_son->valueint);
            if (e != ESP_OK) {
                ESP_LOGW(TAG, "frigo: SoC de activacion %d%% rechazado (%s)",
                         v_son->valueint, esp_err_to_name(e));
            }
        }
        if (VALOR_U8_OK(v_soff)) {
            esp_err_t e = frigo_solar_set_soc_off((uint8_t)v_soff->valueint);
            if (e != ESP_OK) {
                ESP_LOGW(TAG, "frigo: SoC de corte %d%% rechazado (%s)",
                         v_soff->valueint, esp_err_to_name(e));
            }
        }
        cJSON *v_en = cJSON_GetObjectItem(fr, "sol_enabled");
        if (cJSON_IsBool(v_en)) {
            esp_err_t e = frigo_solar_set_enabled(cJSON_IsTrue(v_en));
            if (e != ESP_OK) ESP_LOGW(TAG, "frigo: interruptor solar no aplicado (%s)",
                                      esp_err_to_name(e));
        }
#undef VALOR_U8_OK

        /* Nivel del termostato apuntado a mano (13-dic-2026): -1 = sin apuntar,
         * 0..4 = nivel. Solo se aplica si es un entero valido. */
        cJSON *v_termo = cJSON_GetObjectItem(fr, "termo");
        if (cJSON_IsNumber(v_termo) && v_termo->valueint >= 0 &&
            v_termo->valueint <= FRIGO_TERMO_MAX &&
            (double)v_termo->valueint == v_termo->valuedouble) {
            if (frigo_termo_set((uint8_t)v_termo->valueint) != ESP_OK)
                ESP_LOGW(TAG, "frigo: no pude restaurar el nivel del termostato");
        }

        frigo_state_t fst;
        frigo_get_state_copy(&fst);
        ESP_LOGI(TAG, "frigo importado: umbrales %d/%d, suelo %d%%, sol %s %d/%d",
                 (int)fst.T_min, (int)fst.T_max, (int)fst.fan_min_pct,
                 frigo_solar_get_enabled() ? "on" : "off",
                 (int)frigo_solar_get_soc_on(), (int)frigo_solar_get_soc_off());
    }

    /* Victron devices: sustitución completa */

    cJSON *vict = cJSON_GetObjectItem(root, "victron_devices");
    if (cJSON_IsArray(vict)) {
        victron_device_config_t devs[VICTRON_MAX_DEVICES];
        memset(devs, 0, sizeof(devs));
        uint8_t count = 0;
        /* De donde sale la clave AES, por orden: del blob cifrado "secrets" de
         * la copia nueva (14-dic-2026), del aes_key_hex en claro de una copia
         * antigua, y si no de la NVS actual casando por MAC (un ciclo
         * exportar/importar sin claves no las pierde). */
        victron_device_config_t cur[VICTRON_MAX_DEVICES];
        uint8_t cur_count = 0;
        load_victron_devices(cur, &cur_count, VICTRON_MAX_DEVICES);
        cJSON *d;
        cJSON_ArrayForEach(d, vict) {
            if (count >= VICTRON_MAX_DEVICES) break;
            const char *mac  = cJSON_GetObjectItem(d, "mac") ? cJSON_GetObjectItem(d, "mac")->valuestring : NULL;
            const char *khex = cJSON_GetObjectItem(d, "aes_key_hex") ? cJSON_GetObjectItem(d, "aes_key_hex")->valuestring : NULL;
            if (!khex && sec) {
                const cJSON *sv = cJSON_GetObjectItem(sec, "victron");
                const cJSON *e;
                cJSON_ArrayForEach(e, sv) {
                    const cJSON *em = cJSON_GetObjectItem(e, "mac");
                    const cJSON *ek = cJSON_GetObjectItem(e, "key");
                    if (cJSON_IsString(em) && cJSON_IsString(ek) &&
                        strcasecmp(em->valuestring, mac) == 0) {
                        khex = ek->valuestring;
                        break;
                    }
                }
            }
            cJSON *jname = cJSON_GetObjectItem(d, "name");
            const char *name = cJSON_IsString(jname) ? jname->valuestring : "";
            bool en = cJSON_IsTrue(cJSON_GetObjectItem(d, "enabled"));
            if (!mac) continue;
            strncpy(devs[count].mac_address, mac, sizeof(devs[count].mac_address) - 1);
            strncpy(devs[count].device_name, name, sizeof(devs[count].device_name) - 1);

            bool have_key = (khex && strlen(khex) == 32 &&
                             hex_decode(khex, devs[count].aes_key, 16) == 0);
            if (!have_key) {
                for (uint8_t k = 0; k < cur_count; k++) {
                    if (strcasecmp(cur[k].mac_address, devs[count].mac_address) == 0) {
                        memcpy(devs[count].aes_key, cur[k].aes_key, 16);
                        have_key = true;
                        break;
                    }
                }
            }
            /* Sin clave utilizable el dispositivo no sirve para nada: no lo
             * guardamos (evita dejar una entrada con clave a ceros). */
            if (!have_key) {
                ESP_LOGW(TAG, "Import: %s sin clave AES (ni en el backup ni en NVS), omitido", mac);
                memset(&devs[count], 0, sizeof(devs[count]));
                continue;
            }
            devs[count].enabled = en;
            count++;
        }
        save_victron_devices(devs, count);
    }

    cJSON *vd = cJSON_GetObjectItem(root, "victron_debug");
    if (vd) save_victron_debug(cJSON_IsTrue(vd));

    cJSON_Delete(root);
    if (sec) cJSON_Delete(sec);
    ESP_LOGI(TAG, "Importado desde %s", path);
    return ESP_OK;
}
