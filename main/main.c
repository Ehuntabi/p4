/* main.c */
#include <stdio.h>
#include <sys/time.h>
#include <inttypes.h>
#include <lvgl.h>
#include "display.h"
#include "esp_bsp.h"
#include "esp_lvgl_port.h"
#include "victron_ble.h"
#include "esp_log.h"
#include "esp_flash.h"
#include "esp_chip_info.h"
#include "hal/efuse_hal.h"   /* blk_version: variantes rev1.x/rev3.x y PMU/PVT */
#include "esp_system.h"
#include "esp_hosted.h"   /* version del firmware de la radio (C6) */
#include "esp_heap_caps.h"
#include "ui.h"
#include "night_window.h"
#include "data/dashboard_state.h"
#include "portal/config_server.h"
#include "portal/config_server_viaje.h"
#include "gps/gps.h"
#include "frigo.h"
#include "battery_history.h"
#include "stack_watch.h"
#include "perf.h"
#include "log_cleanup.h"
#include "alerts.h"
#include "audio_es8311.h"
#include "esp_bsp.h"
#include "rtc_rx8025t.h"
#include "datalogger.h"
#include "sd_diag.h"
#include "ui/views/frigo_panel.h"
#include "camera.h"
#include "ui/vigilancia/ausente_mode.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_task_wdt.h"
#include "esp_ota_ops.h"
#include "version_build.h"   /* el sello: commit y fecha DEL COMMIT (22-nov-2026) */
#include "watchdog.h"
#include "config_storage.h"
#include "log_capture/log_capture.h"
#include "data/energy_today.h"
#include "data/trip_computer.h"
#include "data/bombonas.h"
#include "data/repostajes.h"
#include "data/historicos_sd.h"   /* historicos portables en la SD (10-dic-2026) */
#include "data/historicos_borrados.h"   /* lapidas: lo borrado a mano no vuelve */
#include "data/gas_frigo.h"
#include "data/senso4s_estado.h"
#include "data/termo_media.h"
#include "data/solar_daily.h"
#include "ui/settings/settings_panel.h"
#include "ui/settings/settings_common.h"   /* ui_show_info_dialog: aviso de NVS borrada (A1-06) */
#include "ne185/ne185.h"
#include "ne185_vlog.h"
#include "net/udp_tx.h"
#include "net/udp_latido.h"
#include "sim_overview.h"
#include "splash.h"
#include <time.h>

/* Zona horaria de Madrid (CET/CEST con DST automático).
 * Formato POSIX TZ: cambio último domingo de marzo (M3.5.0) y octubre (M10.5.0/3) */
#define TZ_EUROPE_MADRID "CET-1CEST,M3.5.0,M10.5.0/3"

static const char *TAG = "VICTRON_LVGL_APP";
#define logSection(section) ESP_LOGI(TAG, "\n\n***** %s *****\n", section)
#define HEAP_LOG_INTERVAL_US (60ULL * 1000000)    /* 1 min: PRUEBA */
#define LOG_INTERVAL_MS    (5 * 60 * 1000)             /* 5 minutos */
#define ALARM_RISE_MINUTES  30      /* minutos subiendo para alarma */
#define ALARM_TEMP_THRESHOLD -2.0f  /* °C — si supera esto y lleva subiendo 30min */

/* ── Traza de memoria ─────────────────────────────────────────
 * Se quito el reinicio automatico de 24 h (venia del port inicial, sin ninguna
 * fuga diagnosticada detras). Esta traza es lo que permite comprobar si de
 * verdad no hacia falta: si el heap libre baja con los dias de uptime hay fuga
 * y habra que buscarla (o volver a poner el reinicio). */
static void heap_log_cb(void *arg)
{
    /* La DMA es la que se agota primero (Wi-Fi fuerte + tarjeta SD a la vez) y la
     * que provoco el panic del SPI en v3.5: por eso va con su minimo y con el
     * bloque mas grande que queda, que es lo que dice si cabe una transferencia. */
    /* SIN heap_caps_get_largest_free_block (auditoria 13-nov): esa funcion
     * recorre TODOS los bloques libres del heap con el cerrojo global tomado e
     * interrupciones fuera, y esto corre en el callback de un esp_timer, o sea en
     * la tarea de timers compartida. El dato sigue disponible, a mano, en
     * GET /api/perf. */
    ESP_LOGI(TAG,
        "uptime %llus | heap libre %" PRIu32 " min %" PRIu32
        " | interno %u min %u | DMA %u min %u | PSRAM %u",
        esp_timer_get_time() / 1000000ULL,
        esp_get_free_heap_size(),
        esp_get_minimum_free_heap_size(),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_DMA),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM)
    );
}

/* Empuja telemetria (Victron SoC/PV + NE185 shore/fresh) al modo excedente
 * solar del frigo, cada 1 s. fresh = todos los buses recientes. */
static void frigo_solar_feed_cb(void *arg)
{
    dashboard_snapshot_t snap;
    dashboard_state_snapshot(&snap);
    ne185_data_t ne; ne185_get(&ne);
    bool fresh = snap.bat_fresh && snap.solar_fresh && ne.fresh;
    frigo_solar_feed(snap.soc_deci, snap.pv_w, ne.shore, fresh);
}

/* ── Odómetro del viaje: alimenta el contador de km con el GPS ────
 * Cada 5 s. Es un compromiso: mas a menudo no mide mejor (el ruido del
 * receptor domina en distancias cortas) y mas espaciado empieza a cortar las
 * curvas en linea recta. Los umbrales de filtrado viven en trip_computer.c. */
static void gps_odometro_cb(void *arg)
{
    gps_data_t g;
    gps_get(&g);
    trip_computer_on_gps(g.hay_fix, g.satelites, g.lat, g.lon, g.vel_kmh);
}

/* ── Backup periódico de hora a NVS ──────────────────────────── */
static void rtc_backup_timer_cb(void *arg)
{
    /* Re-comprobar el VLF (pila CR1220) aqui: antes SOLO se miraba una vez,
     * en rtc_init(), asi que una pila que se moria EN MARCHA (caida lenta,
     * semanas/meses de uptime -- el timer que ya corre cada hora es cadencia
     * de sobra) no se detectaba hasta el siguiente power-on, sin ningun
     * aviso previo para cambiarla. Independiente del "hora aun no valida"
     * de abajo: el chequeo de VLF no necesita que el sistema ya tenga hora
     * buena. Solo deja rastro en el log (una tarjeta de aviso en la UI
     * seria un cambio de UI aparte que no venia pedido aqui). Detectado por el
     * usuario el 09-sep-2026. */
    if (rtc_is_ready() && rtc_check_vlf_now()) {
        ESP_LOGW(TAG, "RTC: pila CR1220 baja o recien caida -- la hora puede haberse perdido");
    }

    time_t now = time(NULL);
    if (now < 1000000000L) return;  /* hora aún no válida */
    nvs_handle_t nh;
    if (nvs_open("rtc_backup", NVS_READWRITE, &nh) == ESP_OK) {
        /* SE COMPRUEBA EL nvs_set_i64, NO EL nvs_commit (auditoria del
         * 25-nov-2026, H-13): en IDF 5.5.5 nvs_commit() con un handle valido
         * devuelve SIEMPRE ESP_OK (la escritura de verdad ocurre dentro de
         * nvs_set_*), asi que este aviso no podia salir nunca y la hora se dejaba
         * de respaldar en silencio (NVS llena). Despues, tras un corte con la pila
         * del RTC muerta, se restauraba una hora de semanas antes y todos los CSV
         * y apuntes del viaje nacian con fecha falsa. */
        esp_err_t err = nvs_set_i64(nh, "epoch", (int64_t)now);
        if (err == ESP_OK) err = nvs_commit(nh);
        if (err != ESP_OK) ESP_LOGW(TAG, "backup de hora no persistio: %s", esp_err_to_name(err));
        nvs_close(nh);
    }
}

/* ── Modo nocturno: aplica brillo según hora local del RTC ─────── */
extern ui_state_t *ui_get_state(void);

/* La ventana del modo nocturno vive en night_window.c: antes habia un helper
 * aqui y otro en settings_panel.c, con semantica OPUESTA para inicio==fin
 * (arreglado el 01-dic-2026). */

/* Auto-brillo por luminosidad de la camara: APAGADO (23-ago-2026).
 *
 * Estaba encendido y bajaba la pantalla al 15 % nada mas arrancar. Se midio con
 * el log de brillo y hacia lo que se le pidio -- la camara veia luma 13 de 255 y
 * el mapeo de abajo daba 15 % -- pero el resultado no vale: "siempre baja mucho
 * la pantalla" (usuario, tras un dia usandolo).
 *
 * El problema de fondo es que la camara es MAL SENSOR DE LUZ AMBIENTE. Esta para
 * ver, no para medir: apunta a donde apunta, y ademas su ISP autoexpone, con lo
 * que compensa la oscuridad y la medida deja de representar la luz que hay donde
 * esta la pantalla. Ese mapeo se calibro ademas cuando la camara llevaba
 * ganancia fija, que ya no.
 *
 * El brillo pasa a ser el de Ajustes mas el modo nocturno, que es predecible.
 * Para recuperarlo: poner esto a true (y probablemente subir MINB, que a 12 deja
 * la pantalla casi apagada). */
static bool s_auto_brightness = false;

/* Mapea luminosidad ambiente (0-255) a brillo de pantalla (%). Suelo de
 * seguridad para que la pantalla nunca quede ilegible, y cuantizado a pasos de
 * 5% para que no parpadee con variaciones pequenas de luz. */
static int luma_to_brightness(uint8_t luma)
{
    const int MINB  = 12;   /* nunca por debajo (visibilidad) */
    /* SCALE = luma a la que se alcanza el 100%. La camara va con ganancia ~7x
     * (para la foto), que sube la luma -> SCALE alto para no saturar el brillo.
     * Recalibrar si se cambia la ganancia. La direccion (tenue->tenue) se mantiene. */
    const int SCALE = 300;
    int b = MINB + (int)luma * (100 - MINB) / SCALE;
    if (b > 100) b = 100;
    if (b < MINB) b = MINB;
    return (b / 5) * 5;     /* pasos de 5% -> sin parpadeo */
}

static SemaphoreHandle_t s_bright_mutex = NULL;   /* serializa night_mode_timer_cb */

static void night_mode_timer_cb(void *arg)
{
    ui_state_t *ui = (ui_state_t *)arg;
    if (!ui) return;

    /* Serializar: este cb corre desde la tarea esp_timer (4s) Y desde LVGL via
     * brightness_apply_now (ausente). Sin esto, s_last_target sufre lost-update y los
     * ledc_set/update se cruzan -> la pantalla podia reencenderse en vigilancia. */
    if (s_bright_mutex) xSemaphoreTake(s_bright_mutex, portMAX_DELAY);

    /* Solo aplicamos si el objetivo cambia (evita reescribir el duty del LEDC). */
    static int s_last_target = -1;
    int target;

    /* ¿Estamos dentro de la franja nocturna? Se usa en dos ramas (reposo con
     * salvapantallas activo y reposo sin el), asi que se calcula una sola vez. */
    const bool night_win = night_is_now(ui->night_mode.enabled,
                                       ui->night_mode.start_h,
                                       ui->night_mode.end_h);

    const char *motivo = "?";
    if (ausente_is_active()) {
        /* Modo ausente: precedencia MAXIMA -> pantalla apagada y se mantiene asi. */
        target = 0;
        motivo = "ausente";
    } else if (ui->screensaver.active) {
        if (night_win) {
            /* En reposo dentro de la franja nocturna la pantalla debe estar
             * APAGADA, aunque el salvapantallas solo la hubiera atenuado (caso:
             * el salvapantallas ya estaba activo en modo Atenuar cuando entro la
             * hora de noche; ni este cb ni screensaver_timer_cb reevaluaban el
             * apagado porque ambos salen si active==true). El toque la despierta
             * via screensaver_wake (restaura porque active==true). */
            target = 0;
            motivo = "reposo+noche";
        } else {
            /* Fuera de la noche, el salvapantallas gestiona su propio brillo. */
            if (s_bright_mutex) xSemaphoreGive(s_bright_mutex);
            return;
        }
    } else {
        /* Precedencia: franja nocturna (pantalla APAGADA por horario) > auto-brillo
         * por luminosidad de la camara > brillo manual. El modo noche NUNCA lo pisa
         * el auto-brillo (requisito del usuario). */
        uint8_t luma;
        if (night_win) {
            /* Franja nocturna: NO forzamos 0 aqui. El apagado en reposo lo hace
             * el salvapantallas (screensaver_timer_cb -> 0% + active=true) para
             * que el TOQUE pueda despertar la pantalla (screensaver_wake solo
             * restaura si active==true). Si apagaramos con active=false, el
             * toque no reencenderia (bug pantalla negra irrecuperable). De noche
             * mantenemos brillo manual; el auto-brillo sigue sin aplicar. */
            target = ui->brightness;
            motivo = "franja nocturna (manual)";
        } else if (s_auto_brightness && camera_get_luma(&luma)) {
            target = luma_to_brightness(luma);
            /* El dato clave del diagnostico: que luz dice ver la camara. */
            static char aut[48];
            snprintf(aut, sizeof(aut), "AUTO camara luma=%u", (unsigned)luma);
            motivo = aut;
        } else {
            target = ui->brightness;
            motivo = "manual (Ajustes)";
        }
    }

    if (target == s_last_target) {
        if (s_bright_mutex) xSemaphoreGive(s_bright_mutex);
        return;
    }
    /* De donde sale el brillo. Sin esto la pantalla se atenuaba sola y no habia
     * forma de saber quien mandaba: el auto-brillo de la camara, el modo noche,
     * el salvapantallas o el ajuste manual. Diagnostico del 22-ago-2026. */
    ESP_LOGI(TAG, "brillo %d%% -> %d%% (%s)", s_last_target, target, motivo);
    s_last_target = target;
    bsp_display_brightness_set(target);
    if (s_bright_mutex) xSemaphoreGive(s_bright_mutex);
}

/* ── Estado UI global ────────────────────────────────────────── */
static ui_state_t *s_ui = NULL;

/* Re-aplica el brillo segun la arbitracion actual (night_mode_timer_cb). Lo usa
 * el modo ausente para apagar/restaurar la pantalla al instante, sin esperar al
 * tick de 4 s del timer. */
void brightness_apply_now(void)
{
    if (s_ui) night_mode_timer_cb(s_ui);
}

/* ── Callback frigo: actualiza UI + log cada 5 min ──────────── */
/* Latido del watchdog para frigo_task. Lo invoca frigo_task en cada
 * iteracion (via frigo_set_heartbeat_cb), no el simulador, asi que vigila
 * la tarea real aunque el modo simulacion este activo. */
static void frigo_heartbeat(void) { watchdog_heartbeat(WD_TASK_FRIGO); }

/* Mismo patron para los otros dos componentes con tarea propia de volcado a
 * SD (ver datalogger_set_heartbeat_cb / battery_history_set_heartbeat_cb):
 * antes ninguna de las tres estaba vigilada, asi que un atasco de SD/FAT en
 * cualquiera de ellas no lo detectaba nadie. Detectado por el usuario el
 * 09-sep-2026. */
static void dl_flush_heartbeat(void) { watchdog_heartbeat(WD_TASK_DL_FLUSH); }
static void bh_flush_heartbeat(void) { watchdog_heartbeat(WD_TASK_BH_FLUSH); }
/* Completa la cobertura de tareas de volcado a SD (09-sep-2026): las 3
 * "pesadas" (dl_flush/bh_flush/viaje_tick) ya se vigilaban desde antes;
 * estas dos quedaban fuera. ne185_vlog.c esta en main/, asi que su
 * vlog_flush_task llama a watchdog_heartbeat() directamente -- no necesita
 * este patron de callback. */
static void log_cleanup_heartbeat(void) { watchdog_heartbeat(WD_TASK_LOG_CLEANUP); }

static void frigo_update_cb(const frigo_state_t *state)
{
    /* Estimacion de gas: la MISMA T_Aletas que se pinta y que se registra.
     * Electrico = frigo en 12 V (excedente solar o motor) o en 220 V: ahi no
     * hay quemador y no se cuenta gas. Va antes del corte por s_ui porque el
     * gas no depende de la pantalla. */
    bool electrico = frigo_solar_get_active();
    if (!electrico) {
        ne185_data_t cd;
        ne185_get(&cd);
        electrico = cd.shore;
    }
    if (!electrico) electrico = dashboard_state_motor_running();
    gas_frigo_update(state->T_Aletas, state->T_Exterior, electrico);

    /* Temperatura media del congelador POR NIVEL DE TERMOSTATO (13-dic-2026).
     * El nivel se apunta a mano desde la app (el termostato del frigo es
     * mecanico y sus 4 LEDs no llegan a la P4). Aqui solo se acumula por dia,
     * con el dt real entre muestras: el frigo lee cada 2 s. */
    {
        static int64_t s_termo_us;
        const int64_t ahora_us = esp_timer_get_time();
        double dt = s_termo_us ? (double)(ahora_us - s_termo_us) / 1000000.0 : 0.0;
        s_termo_us = ahora_us;
        time_t t = time(NULL);
        if (t >= 1609459200) {              /* 2021: el reloj ya esta puesto */
            struct tm tm_l;
            localtime_r(&t, &tm_l);
            /* Dia local estable: anyo*1000 + dia del anyo. */
            termo_media_global_anyade((tm_l.tm_year + 1900) * 1000 + tm_l.tm_yday,
                                      frigo_termo_get(), state->T_Congelador, dt);
        }
    }

    if (!s_ui) return;

    /* ── Alarma congelador ─────────────────────────────────────── */
    static int64_t s_rising_since  = 0;
    static float   s_rise_peak     = -200.0f;  /* T maxima vista durante la racha */
    static bool    s_alarm_active  = false;
    /* Tolerancia a ruido de lectura y a las mesetas de temperatura por cambio
     * de fase del hielo (se funde a T casi constante un buen rato antes de
     * seguir subiendo). Sin esto, exigir subida estricta muestra a muestra
     * (~cada 2.8s, ver READ_INTERVAL_MS en frigo.c) nunca acumula los N
     * minutos seguidos en un sensor real: una sola meseta o bajada de ruido
     * reinicia el contador a cero y la alarma no llega a sonar nunca. */
    const float FREEZER_NOISE_MARGIN_C = 0.5f;

    /* ── Gracia de arranque del viaje ─────────────────────────────────────
     * El frigo empieza a TEMPERATURA AMBIENTE y tarda un buen rato en bajar, y
     * en ese rato se cumple solo el criterio de la alarma (esta "subiendo" desde
     * el primer valor, que arranca el pico en -200, y esta por encima del
     * umbral). Resultado: aviso FALSO en cada salida, hasta que el compresor
     * consigue enfriar. Peticion del usuario (28-sep-2026): no alarmar hasta que
     * el viaje lleve al menos 2 horas.
     *
     * Las 2 h se cuentan desde el inicio del viaje (trip_computer, que es quien
     * lo pone a cero al declararlo en la cabina o a mano con "Poner a cero") y,
     * si no hay viaje en curso o el reloj no esta puesto, desde que arranco la
     * pantalla. Durante la gracia tambien se reinicia la racha, para que al
     * acabarse empiece a contar de cero con la temperatura de ese momento. */
    #define FREEZER_GRACIA_VIAJE_S  (2 * 3600)
    trip_computer_t trip;
    trip_computer_get(&trip);
    const time_t ahora_s = time(NULL);
    const bool reloj_ok = (ahora_s > 1600000000);      /* > sep-2020 */
    int64_t desde_s;
    if (trip.reset_epoch > 0 && reloj_ok) {
        desde_s = (int64_t)ahora_s - (int64_t)trip.reset_epoch;
    } else {
        desde_s = (int64_t)(esp_timer_get_time() / 1000000);   /* desde el arranque */
    }
    const bool en_gracia = (desde_s < FREEZER_GRACIA_VIAJE_S);

    float T = state->T_Congelador;
    int64_t now_ms = esp_timer_get_time() / 1000;

    if (en_gracia) {
        /* Sin evaluar la alarma, y con la racha a cero para que al salir de la
         * gracia se empiece de nuevo (si no, arrastraria los minutos de antes). */
        s_rising_since = 0;
        s_rise_peak = -200.0f;
        if (s_alarm_active) {
            s_alarm_active = false;
            ui_set_freezer_alarm(s_ui, false);
        }
    } else if (T > -120.0f) {  /* sensor conectado */
        if (s_rising_since != 0 && T < s_rise_peak - FREEZER_NOISE_MARGIN_C) {
            /* bajada real (no ruido/meseta): cortar la racha */
            s_rising_since = 0;
        }
        if (s_rising_since == 0 && T > s_rise_peak) {
            /* posible inicio de una nueva subida */
            s_rising_since = now_ms;
            s_rise_peak = T;
        } else if (s_rising_since != 0) {
            if (T > s_rise_peak) s_rise_peak = T;
        }

        if (s_rising_since != 0) {
            int64_t rising_ms = now_ms - s_rising_since;
            bool alarma = (rising_ms >= (int64_t)alerts_get_freezer_minutes() * 60 * 1000)
                          && (T > alerts_get_freezer_temp_c());
            if (alarma != s_alarm_active) {
                s_alarm_active = alarma;
                /* ui_set_freezer_alarm solo escribe un bool (no toca LVGL):
                 * llamarlo FUERA del lock para que el estado de alarma se
                 * propague aunque lvgl_port_lock haga timeout; si no, el flanco
                 * no se reintenta y la alarma nunca se muestra/quita. */
                ui_set_freezer_alarm(s_ui, alarma);
            }
        } else if (s_alarm_active) {
            s_alarm_active = false;
            /* Fuera del lock: escritor de bool seguro sin LVGL (ver arriba). */
            ui_set_freezer_alarm(s_ui, false);
        }
    }

    /* ── Actualizar UI ─────────────────────────────────────────── */
    if (lvgl_port_lock(50)) {
        ui_frigo_panel_update(s_ui, state);
        lvgl_port_unlock();
    }

    /* ── Log cada 5 minutos ────────────────────────────────────── */
    static int64_t s_last_log = 0;
    int64_t now = esp_timer_get_time() / 1000;
    if (now - s_last_log >= LOG_INTERVAL_MS) {
        /* EL RELOJ SOLO AVANZA SI LA MUESTRA HA ENTRADO (auditoria del
         * 27-oct-2026, B14): antes se ponia s_last_log = now y se llamaba a
         * datalogger_log() sin mirar el retorno, asi que un timeout del mutex
         * tiraba la muestra de esos 5 minutos sin reintento: un ESP_LOGW y un
         * agujero en el historico. Si falla, se reintenta en 30 s. */
        /* El gas del dia va en la misma fila: asi el consumo diario queda en
         * el CSV de la tarjeta y no solo en los 30 dias de la NVS. -1 si aun
         * no hay dato (reloj sin hora al arrancar). */
        gas_frigo_resumen_t gr;
        gas_frigo_resumen(&gr);
        if (datalogger_log(state, gr.hay_hoy ? gr.hoy_g : -1.0f) == ESP_OK) {
            s_last_log = now;
        } else {
            s_last_log = now - LOG_INTERVAL_MS + 30000;
        }
    }
}

/* ── Touch callback para screensaver ─────────────────────────── */
static void touch_activity_cb(lv_indev_drv_t *drv, uint8_t event)
{
    /* EL BEEP DEL CLIC, DESDE AQUI (auditoria del 27-oct-2026, B10). El handler
     * estaba colgado de lv_scr_act() dando por hecho que LV_EVENT_CLICKED sube
     * al padre, y en LVGL eso solo pasa con LV_OBJ_FLAG_EVENT_BUBBLE: la llevan
     * las tarjetas del Overview y dos graficos, y ningun boton. Resultado: al
     * pulsar "Guardar red", "Cerrar" o cualquier boton no sonaba nada. El
     * feedback del indev recibe el CLICKED de verdad -- lo emite el propio
     * driver cuando la pulsacion acaba en clic y no en arrastre --, y ademas
     * respeta el caso del salvapantallas (allu se consume la pulsacion y no hay
     * CLICKED que suene). */
    if (event == LV_EVENT_CLICKED) {
        ui_global_click_beep_cb(NULL);
        return;
    }
    if (event != LV_EVENT_PRESSED) return;
    /* Si el salvapantallas esta activo, este primer toque solo debe
     * despertarlo, NO navegar. feedback_cb corre antes de despachar el evento
     * al widget; consumimos la pulsacion con lv_indev_wait_release() para que
     * no genere CLICKED ni gesto en el widget de debajo. Hace falta un segundo
     * toque para cambiar de pantalla. */
    bool was_active = ui_screensaver_is_active();
    ui_notify_user_activity();              /* despierta: active -> false */
    if (was_active) {
        lv_indev_t *indev = lv_indev_get_act();
        if (indev) lv_indev_wait_release(indev);
    }
}

/* Tarea one-shot: 30s tras boot vuelca el buffer log_capture a SD con el
 * reset reason en el nombre, y aplica rotacion FIFO (max 20 archivos).
 * Asume que la SD ya esta montada (datalogger_init ya ha corrido). */
static void log_autosave_task(void *arg)
{
    (void)arg;
    /* Migrar logs/crash sueltos de antes de organizar por dia (una vez,
     * antes de escribir nada nuevo). La SD ya esta montada. */
    log_capture_migrate_legacy_flat_files();

    /* Coredump (si lo hay) primero: no depende del ring buffer en RAM, ya esta
     * en flash desde el crash. La SD ya esta montada (ver comentario arriba). */
    esp_err_t cd_err = log_capture_export_coredump(20);
    if (cd_err == ESP_OK) {
        ESP_LOGW("LOGSAVE", "coredump de un crash anterior exportado a /sdcard/logs/<dia>/crash_*.txt; "
                            "volcado completo en /sdcard/coredump/crash_full.bin");
    } else if (cd_err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW("LOGSAVE", "coredump export fallo: %s", esp_err_to_name(cd_err));
    }

    vTaskDelay(pdMS_TO_TICKS(30000));
    esp_err_t err = log_capture_autosave_now(20);
    if (err == ESP_OK) {
        ESP_LOGI("LOGSAVE", "autosave OK -> /sdcard/logs/<dia>/log_*.txt (rotacion FIFO 20)");
    } else {
        ESP_LOGW("LOGSAVE", "autosave failed: %s", esp_err_to_name(err));
    }
    vTaskDelete(NULL);
}


/* ── Arranque en fases ───────────────────────────────────────────────────
 * Mismo orden y comportamiento que antes, solo descompuesto en funciones
 * nombradas para que app_main() se lea de un vistazo: cada init_*() ocupa el
 * mismo hueco del arranque donde vivia su bloque original, sin reordenar
 * nada. ─────────────────────────────────────────────────────────────────── */

/* Log de diagnostico de arranque: captura en RAM, motivo del ultimo reset,
 * info del chip y de flash/heap. Devuelve false si no se pudo leer la flash
 * (aborta el arranque, como hacia el `return` original). */
static bool init_boot_diagnostics(void)
{
    /* --- Captura de logs en RAM (hook a esp_log_set_vprintf) --- */
    /* Antes que nada para capturar todo el boot. Ringbuffer en PSRAM ~120 KB. */
    log_capture_init();

    /* Motivo del ULTIMO reinicio (diagnostico de reinicios espontaneos por la
     * camara). La ROM no saca el motivo por USB-Serial-JTAG; lo imprime la app.
     * 1=POWERON 2=EXT 3=SW 4=PANIC 5=INT_WDT 6=TASK_WDT 7=WDT 9=BROWNOUT 10=SDIO */
    ESP_LOGW(TAG, "### MOTIVO ULTIMO REINICIO: %d ###", (int)esp_reset_reason());

    /* Que firmware corre: version (del tag) y el SELLO del commit que lleva
     * dentro. Sin esto no habia forma de saber desde fuera que imagen esta
     * instalada: en pantalla se ve en Ajustes -> Acerca de, pero para comprobar
     * por log una OTA o un grabado por cable hacia falta aqui.
     *
     * La fecha es la DEL COMMIT, no la de compilacion (app_desc->date): esa se
     * congela al compilar el componente y el 22-nov la P4 decia "14 NOV" con
     * codigo del 22 dentro (ver scripts/gen_version_header.cmake). */
    const esp_app_desc_t *app_desc = esp_app_get_description();
    ESP_LOGW(TAG, "### FIRMWARE: %s commit %s (%s%s); app IDF %s ###",
             app_desc->version, JB_COMMIT, JB_BUILD_STAMP,
             JB_BUILD_DIRTY ? ", sin commitear" : "", app_desc->idf_ver);

    /* Bootloader REALMENTE instalado, no el que se compila con la app: se lee
     * de su particion. Necesario para saber si la B arrastra un bootloader
     * 5.5.2-5.5.4 (fallo PMP/PSRAM XIP) o si ya esta en 5.5.5+ (v6.9). */
    esp_bootloader_desc_t bdesc;
    esp_err_t b_err = esp_ota_get_bootloader_description(NULL, &bdesc);
    if (b_err == ESP_OK) {
        ESP_LOGW(TAG, "### BOOTLOADER: IDF %s; build %s ###",
                 bdesc.idf_ver, bdesc.date_time[0] ? bdesc.date_time : "(sin fecha)");
    } else {
        ESP_LOGW(TAG, "### BOOTLOADER: no se pudo leer (%s) ###",
                 esp_err_to_name(b_err));
    }

    /* --- Chip info --- */
    logSection("LVGL init start");
    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);
    uint32_t blk_version = efuse_hal_blk_version();
#if CONFIG_ESP_ENABLE_PVT
    const char *pvt = "PVT on";
#else
    const char *pvt = "PVT off";
#endif
    ESP_LOGI(TAG,
        "This is %s chip, %d cores, rev %u.%u, blk_version %" PRIu32 ", %s, features: %s%s%s%s",
        CONFIG_IDF_TARGET, chip_info.cores,
        (unsigned)(chip_info.revision / 100), (unsigned)(chip_info.revision % 100),
        blk_version, pvt,
        (chip_info.features & CHIP_FEATURE_WIFI_BGN)   ? "WiFi/"    : "",
        (chip_info.features & CHIP_FEATURE_BT)         ? "BT/"      : "",
        (chip_info.features & CHIP_FEATURE_BLE)        ? "BLE/"     : "",
        (chip_info.features & CHIP_FEATURE_IEEE802154) ? "802.15.4" : ""
    );

    /* --- Flash and heap info --- */
    uint32_t flash_size;
    if (esp_flash_get_size(NULL, &flash_size) != ESP_OK) {
        ESP_LOGE(TAG, "Get flash size failed");
        return false;
    }
    ESP_LOGI(TAG,
        "%" PRIu32 "MB flash, min free heap: %" PRIu32 ", free PSRAM: %u",
        flash_size / (1024 * 1024),
        esp_get_minimum_free_heap_size(),
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM)
    );
    return true;
}

/* NVS + clave Wi-Fi del portal + watchdog. Debe ir ANTES de la UI: Ajustes
 * lee la clave una sola vez al arrancar. */
static void init_nvs_wifi_pass_watchdog(void)
{
    /* --- NVS --- */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* A1-06 (auditoria del 29-nov-2026): esto era un borrado ENTERO en
         * silencio -- ajustes, claves de los Victron, respaldo de hora. La
         * cabina avisa con un modal (main_app.c); aqui al menos queda el log
         * claro y una marca en NVS para que la UI pueda avisar en cuanto
         * alguien la lea (mostrarla pediria un fichero de UI fuera de este
         * pase; ver el informe). */
        ESP_LOGW(TAG, "NVS borrada: ajustes perdidos (%s)", esp_err_to_name(nvs_err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
        nvs_handle_t h;
        if (nvs_open("sys", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_u8(h, "nvs_borrada", 1);
            nvs_commit(h);
            nvs_close(h);
        }
    }
    ESP_ERROR_CHECK(nvs_err);

    /* Diario persistente del ultimo fallo de SD (causa, hora, contadores y
     * ultimas lineas W/E): vive en NVS para sobrevivir a un corte de bateria.
     * Al arrancar suelta lo que hubiera del arranque anterior en el log. */
    sd_diag_init();

    /* Clave del Wi-Fi de la pantalla: aleatoria por equipo, y migra las de
     * fabrica antiguas. AQUI, antes de la UI: Ajustes lee la clave una sola vez
     * al arrancar y si no enseniaria la vieja mientras el AP ya usa la nueva. */
    config_server_ensure_ap_password();

    /* --- Watchdog: registra causa del ultimo reset y arranca task monitor LVGL --- */
    watchdog_init();
}

/* A1-06 (verificacion del 29-nov-2026): si la NVS se borro al arrancar, el
 * dueño tiene que enterarse EN LA PANTALLA, no solo en el log de serie. La marca
 * la deja init_nvs_wifi_pass_watchdog() (arriba); aqui se lee, se borra (para
 * que el aviso salga una vez) y se enseña cuando la UI ya esta arriba, con el
 * splash cerrado. */
static void avisar_nvs_borrada(void)
{
    nvs_handle_t h;
    if (nvs_open("sys", NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t v = 0;
    const bool borrada = (nvs_get_u8(h, "nvs_borrada", &v) == ESP_OK && v != 0);
    if (borrada) {
        nvs_erase_key(h, "nvs_borrada");
        nvs_commit(h);
    }
    nvs_close(h);
    if (!borrada) return;
    if (lvgl_port_lock(2000)) {
        ui_show_info_dialog("Memoria interna reiniciada",
            "La configuracion interna no se pudo leer\ny se ha borrado al arrancar:\n\n"
            "Wi-Fi, claves de los Victron y ajustes\nvuelven a los de fabrica.");
        lvgl_port_unlock();
    }
    ESP_LOGW(TAG, "NVS borrada: aviso ensenado en pantalla (A1-06)");
}

/* Display + UI + splash (se muestra aqui, se oculta en finish_boot_splash)
 * + callback de touch para el salvapantallas. */
static void init_display_ui(void)
{
    logSection("Display init");
    /* buffer_size y rotate quedan puestos por compatibilidad de API, pero
     * esp_bsp.c los IGNORA (ver el comentario junto a bsp_display_new_
     * with_handles() ahi -- incluye por que NO hay que "arreglar" rotate a
     * secas: desincroniza el tactil GT911 si no va acompañado del
     * transform correspondiente). Antes esto tenia un #if sobre un
     * LVGL_PORT_ROTATION_DEGREE local puesto a 90 -- parecia que la
     * pantalla rotaba 90 grados y nunca lo habia hecho, puro ruido.
     * Detectado por el usuario el 09-sep-2026. */
    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size   = EXAMPLE_LCD_QSPI_H_RES * EXAMPLE_LCD_QSPI_V_RES,
        .rotate        = LV_DISP_ROT_NONE,
    };
    /* Bump LVGL task stack 7168 -> 12288 B. Margen para draw recursion +
     * assert handler en escenarios pesados (modales anidados, etc).
     * Coste ~5 KB en RAM interna (de ~474 KB libres tras LV_MEM_CUSTOM). */
    /* SUBIDA de 12288 a 20480 el 21-sep-2026, con medida: la bateria de pruebas
     * recorrio las pantallas (chart, historico de bateria, historico solar y el
     * cartel de OTA) con el cerrojo de LVGL y el peor caso consumio 11052 B de
     * pila. Con 12288 quedaban ~1,2 KB de margen, y eso en la placa de reserva
     * con los historicos VACIOS: con datos reales (graficas con muchos puntos) el
     * camino es mas profundo. El sintoma de quedarse corto es un reinicio
     * ("Guru Meditation Error: Stack protection fault") al abrir un historico. */
    cfg.lvgl_port_cfg.task_stack = 20480;
    /* EL BUS I2C SE INICIALIZA AQUI, JUNTO AL DISPLAY (auditoria del 29-nov-2026,
     * H-47 resto): estaba dentro de bsp_touch_new() (esp_bsp.c), o sea que el
     * bus dependia del camino del tactil -- si el display o el tactil fallaban,
     * se perdia de paso el bus y con el el RTC, el audio y la camara. Sale del
     * tactil y se vigila su retorno con el mismo esp_restart que el display:
     * sin bus no hay reloj, ni beep, ni camara, y quedarse mudo no arregla
     * nada. */
    if (bsp_i2c_init() != ESP_OK) {
        ESP_LOGE(TAG, "NO arranca el bus I2C: reinicio (sin el no hay RTC, audio "
                      "ni camara)");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    /* Y EL RETORNO SE MIRA (auditoria del 25-nov-2026, H-47): si el display no
     * arranca, s_disp queda NULL y todo lo que dependa de el se salta en silencio,
     * llegandose al final del arranque para marcar la version como buena. Con
     * esto, al menos, queda dicho en el log y la OTA que traiga una pantalla
     * muerta no se valida. (El bus I2C ya no va por aqui: se inicializa justo
     * arriba, fuera del camino del tactil.) */
    if (!bsp_display_start_with_config(&cfg)) {
        ESP_LOGE(TAG, "NO arranca la pantalla: la imagen no se dara por buena y se "
                      "reiniciara (si venia de una OTA, el bootloader revierte)");
        esp_task_wdt_reset();   /* A1-01: cuerda antes de la espera del reinicio */
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    bsp_display_brightness_set(80);

    /* --- UI --- */
    /* Marca fina: si main se queda aqui, la etapa dira 'lock LVGL/flush DSI'. */
    watchdog_etapa_marca(WD_ETAPA_LVGL);
    if (lvgl_port_lock(0)) {
        s_ui = ui_get_state();
        ui_init();
        /* Splash inmediatamente despues de ui_init para tapar la pantalla
         * mientras dura el resto del setup (BLE, audio, datalogger...). */
        splash_show();
        /* Repintado COMPLETO del panel al arrancar. Hace falta cuando el
         * arranque viene de una actualizacion por Wi-Fi: el reinicio de la OTA
         * es un reset por software, el panel MIPI-DSI NO se reinicializa, y su
         * RAM se queda con el ultimo fotograma de la sesion anterior -- que es
         * justo el aviso "Actualizando firmware" congelado. LVGL repinta solo
         * lo que cambia (regiones sucias), asi que ese cartel se quedaba en la
         * pantalla para siempre aunque el framebuffer ya tuviera la UI nueva
         * (comprobado el 6-oct-2026: la captura de /captura traia el fondo
         * normal y la pantalla fisica seguia con el aviso). Invalidar todo y
         * refrescar reescribe los 1024x600 y borra lo viejo. */
        lv_obj_invalidate(lv_scr_act());
        lv_obj_invalidate(lv_layer_top());
        lv_obj_invalidate(lv_layer_sys());
        lv_refr_now(NULL);
        lvgl_port_unlock();
    }
    /* No volvemos a tocar el brillo aqui: ya esta a 80% desde la linea de
     * arriba, y night_mode_timer_cb al final del boot lo lleva al valor de
     * usuario en una sola transicion visible. */

    /* --- Touch callback --- */
    lv_indev_t *indev = bsp_display_get_input_dev();
    if (indev) {
        indev->driver->feedback_cb = touch_activity_cb;
    }
}

/* SD + auto-save de logs + hora (TZ/RTC/backup NVS) + frigo + mutex de
 * dashboard_state. */
static void init_sd_rtc_frigo(void)
{
    /* --- SD + RTC + Frigo --- */
    esp_err_t sd_err = datalogger_init();
    if (sd_err != ESP_OK) {
        ESP_LOGW(TAG, "datalogger_init failed: %s", esp_err_to_name(sd_err));
    } else {
        /* Mismo criterio que frigo mas abajo: solo vigilar lo que de verdad
         * arranco. */
        datalogger_set_heartbeat_cb(dl_flush_heartbeat);
    }

    /* Si alguna vez se encendio el simulador, dejo apartado el registro real
     * del dia como "<csv>.real" y el inventado ocupando su nombre. Aqui se
     * deshace, antes de que el registrador toque el csv de hoy. No hace nada
     * en el caso normal (no hay .real que devolver). */
    if (sd_err == ESP_OK) sim_overview_restaurar_reales();

    /* El viaje abierto que guarda la NVS tiene que existir en ESTA tarjeta. Si
     * no existe (se cambio la tarjeta, se formateo, se borro la carpeta desde el
     * PC, o un corte de corriente partio un renombrado), la P4 se quedaba
     * bloqueada sin salida: ni cerraba, ni abria, ni aceptaba apuntes. Aqui se
     * limpia ese estado. Antes que nada mas toque /sdcard/viajes.
     * OJO: sd_err == ESP_OK NO quiere decir que la tarjeta este montada
     * (datalogger_init devuelve OK aunque el montaje falle), asi que la
     * comprobacion de verdad la hace dentro viaje_reparar_al_arrancar() con
     * datalogger_sd_montada(). */
    if (sd_err == ESP_OK) viaje_reparar_al_arrancar();

    /* A1-01 (auditoria del 29-nov-2026): el montaje de la SD (con sus reintentos
     * y cortes de corriente) y la reparacion de viajes son de lo mas largo del
     * arranque: cuerda al TWDT antes de seguir. */
    esp_task_wdt_reset();

    /* EL AUTO-SAVE DE LOGS NO SE CREA AQUI (auditoria del 25-nov-2026, H-30;
     * recolocado en la del 29-nov-2026, A1-05). La tarea va con prioridad 3 y
     * la tarea principal de IDF a 1, asi que adelanta al arranque: creada aqui
     * exportaba el coredump ANTES de que existiera el reloj (settimeofday esta
     * unas lineas mas abajo) -- carpeta 19700101 y mtime 1980 (FatFs clampa),
     * o sea el mas viejo: la rotacion FIFO lo borraba el primero, justo en el
     * arranque en el que el coredump importa. Se crea al final de
     * init_sd_rtc_frigo(), con la hora ya puesta. */

    /* Para capturar pantallas: carrusel a demanda (Settings) o los endpoints
     * HTTP /capturas y /captura?n=<i> sobre el AP del P4. El antiguo auto-tour
     * a BMP quedo retirado (la escritura de 16 BMP grandes ahogaba la CPU). */

    /* TZ desde NVS (default Madrid) antes de cualquier settimeofday/mktime/localtime */
    {
        char tz_buf[48];
        load_timezone(tz_buf, sizeof(tz_buf));
        setenv("TZ", tz_buf, 1);
        tzset();
        ESP_LOGI(TAG, "TZ: %s", tz_buf);
    }

    esp_err_t rtc_err = rtc_init(bsp_i2c_get_handle());
    /* EL RTC GUARDA UTC (14-oct-2026). Antes guardaba hora local y se convertia
     * con mktime(isdst=-1), o sea ADIVINANDO el horario de verano: una placa
     * apagada justo en el cambio de hora arrancaba una hora desviada hasta el
     * primer fix del GPS. Con UTC no hay nada que adivinar.
     *
     * MIGRACION, UNA VEZ: si la marca RTC_EN_UTC no esta (placa recien
     * actualizada), lo que hay guardado es hora local vieja: se convierte con
     * mktime como antes y se reescribe en UTC, para no arrancar con dos horas de
     * error justo despues de grabar. */
    struct tm t_rtc;
    if (rtc_get_time(&t_rtc) == ESP_OK && t_rtc.tm_year >= 120) {
        time_t epoch;
        if (rtc_es_utc()) {
            epoch = rtc_epoch_utc(&t_rtc);
            ESP_LOGI(TAG, "Hora del RTC (UTC): %04d-%02d-%02d %02d:%02d:%02d",
                     t_rtc.tm_year + 1900, t_rtc.tm_mon + 1, t_rtc.tm_mday,
                     t_rtc.tm_hour, t_rtc.tm_min, t_rtc.tm_sec);
        } else {
            t_rtc.tm_isdst = -1;   /* hora local vieja: que mktime decida DST */
            epoch = mktime(&t_rtc);
            ESP_LOGW(TAG, "RTC con hora local (formato viejo): la paso a UTC "
                          "(%04d-%02d-%02d %02d:%02d:%02d local)",
                     t_rtc.tm_year + 1900, t_rtc.tm_mon + 1, t_rtc.tm_mday,
                     t_rtc.tm_hour, t_rtc.tm_min, t_rtc.tm_sec);
            struct tm t_utc;
            gmtime_r(&epoch, &t_utc);
            rtc_set_time(&t_utc);
            rtc_marca_utc();
        }
        struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
        settimeofday(&tv, NULL);
    } else {
        /* RTC sin hora válida — restaurar desde backup NVS */
        nvs_handle_t nh;
        if (nvs_open("rtc_backup", NVS_READONLY, &nh) == ESP_OK) {
            int64_t epoch = 0;
            if (nvs_get_i64(nh, "epoch", &epoch) == ESP_OK && epoch > 1000000000L) {
                struct timeval tv = { .tv_sec = (time_t)epoch, .tv_usec = 0 };
                settimeofday(&tv, NULL);
                ESP_LOGI(TAG, "Hora restaurada desde NVS backup: %lld", epoch);
            }
            nvs_close(nh);
        }
    }
    if (rtc_err != ESP_OK)
        ESP_LOGW(TAG, "rtc_init failed: %s", esp_err_to_name(rtc_err));

    /* Refresco inmediato del label de la hora — sin esperar al timer de 30s */
    ui_refresh_clock();
    esp_task_wdt_reset();   /* A1-01: RTC (I2C) + restauracion de hora, hechos */

    /* GPS: despues del RTC y de la TZ a proposito. En cuanto tenga posicion
     * pone el reloj en hora, y para escribir el RTC en hora LOCAL necesita la
     * TZ ya configurada; si arrancara antes, la primera puesta en hora se iria
     * las horas del huso. */
    gps_init();

    gas_frigo_init();   /* el estimador necesita la fecha de hoy ya puesta */
    esp_err_t frigo_err = frigo_init(frigo_update_cb);
    if (frigo_err != ESP_OK) {
        ESP_LOGW(TAG, "frigo_init failed: %s", esp_err_to_name(frigo_err));
    } else {
        /* Solo si la tarea arranco de verdad: registrar el heartbeat con
         * frigo_init() fallado no vigilaba nada util, pero tampoco es donde
         * debe decidirse -- el contrato correcto es "solo late lo que existe".
         * Detectado auditando el 07-sep-2026. */
        frigo_set_heartbeat_cb(frigo_heartbeat);

        /* La pestana del frigo se construyo en ui_init() (mucho antes: linea
         * ~589), con el estado todavia SIN cargar de la NVS. Hasta el primer
         * ciclo de la tarea (~2 s) la pantalla ensenaria los valores de fabrica
         * mientras el control ya usa los guardados. Un refresco aqui, con la
         * NVS ya leida, deja pantalla y control de acuerdo desde el primer
         * fotograma. Detectado el 19-nov-2026.
         *
         * Se llama SOLO al repintado del panel (ui_frigo_panel_update), no al
         * callback entero: frigo_update_cb lleva la alarma del congelador
         * (que depende de alerts_init(), mas abajo) y el log a SD (que
         * depende del datalogger). Repintar no depende de nada de eso. */
        frigo_state_t st_boot;
        frigo_get_state_copy(&st_boot);
        if (lvgl_port_lock(200)) {
            ui_frigo_panel_update(s_ui, &st_boot);
            lvgl_port_unlock();
        }
    }

    /* EL AUTO-SAVE DE LOGS SE CREA AQUI, AL FINAL (auditoria del 25-nov-2026,
     * H-30; recolocado en la del 29-nov-2026, A1-05): arriba se decia que ya
     * estaba puesto el reloj y era falso -- el settimeofday esta unas lineas
     * mas arriba, asi que ahora si es verdad. Con prioridad 3 la tarea
     * adelanta a la principal (1) y exporta el coredump al arrancar: con la
     * hora ya puesta sale en su carpeta de verdad, no como crash_*_19700101
     * (mtime 1980, el primero que la rotacion FIFO borra). */
    if (xTaskCreate(log_autosave_task, "logsave", 12288, NULL, 3, NULL) != pdPASS)
        ESP_LOGE(TAG, "no he podido crear la tarea de auto-save de logs");

    /* Crear el mutex de dashboard_state antes de arrancar httpd/BLE/sim,
     * que son los que acceden al estado concurrentemente. */
    dashboard_state_init();
    senso4s_estado_init();
}

/* Wi-Fi AP + portal HTTP + publisher UDP hacia el mini. */
/* Deja en el log el firmware que lleva la radio (el C6). Con la 0.0.27 no
 * habia forma de preguntarselo; desde la 2.12.13 si, y ademas importa: el host
 * y el esclavo van EMPAREJADOS, y con un C6 viejo el AP funciona pero el BLE no
 * arranca (medido el 23-sep-2026). Se pregunta en segundo plano porque el
 * transporte tarda ~11 s en levantarse, y no se bloquea el arranque por esto.
 * Ver documentacion/C6_FIRMWARE_ACTUALIZACION.md. */
static void radio_version_task(void *arg)
{
    (void)arg;
    for (int intento = 0; intento < 15; intento++) {
        esp_hosted_coprocessor_fwver_t v = {0};
        if (esp_hosted_get_coprocessor_fwversion(&v) == ESP_OK) {
            if (v.major1 == 0 && v.minor1 == 0) {
                ESP_LOGW(TAG, "Radio C6: no dice su version (firmware anterior a la "
                              "2.12.13). El BLE no funcionara hasta actualizarla: ver "
                              "tools/c6_updater/LEEME.md");
            } else {
                ESP_LOGI(TAG, "Radio C6: firmware %u.%u.%u",
                         (unsigned)v.major1, (unsigned)v.minor1, (unsigned)v.patch1);
                /* LA RADIO VA EMPAREJADA CON EL HOST (11-dic-2026, arbitraje):
                 * este firmware lleva esp_hosted 3.x; con una radio 2.x el AP
                 * funciona pero el BLE no engancha, y las placas ya se
                 * migraron. Si alguna vuelve con la radio vieja, que se VEA. */
                if (v.major1 < 3u) {
                    ESP_LOGE(TAG, "Radio C6: %u.%u es MAS VIEJA que el host 3.x: el "
                                  "BLE no enganchara. Actualizala con el transportador "
                                  "(tools/c6_updater).",
                             (unsigned)v.major1, (unsigned)v.minor1);
                    ui_aviso_breve("Radio C6 mas vieja que el firmware: el BLE no "
                                   "ira. Actualizala con el transportador.", 6000);
                }
            }
            vTaskDelete(NULL);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    ESP_LOGW(TAG, "Radio C6: no he podido preguntar su version de firmware");
    vTaskDelete(NULL);
}

static void init_network(void)
{
    /* ── ARRANCAR EL HOST DE LA RADIO AQUI, NO ANTES (09-dic-2026) ───────────
     *
     * Con esp_hosted 3.x el host se inicializa SOLO antes de app_main
     * (CONFIG_ESP_HOSTED_AUTO_CALL_INIT_BEFORE_APP_MAIN). En esta placa eso es
     * veneno: el datalogger mete el C6 en reset mientras identifica la SD
     * ("C6 en reset durante la identificacion de la SD", sobre los 3,8 s) y el
     * host ya lo habia enumerado, asi que la primera transferencia grande se
     * queda con un estado SDIO viejo y da timeout:
     *
     *   E eh_sdio: sdio_write_streaming_iter: 0: Failed to send data
     *   E eh_sdio: Unrecoverable host sdio state
     *   W eh_host_xport: TRANSPORT_FAILURE: forcing host reset   -> abort()
     *
     * Con la 2.13.1 el orden ya era este de hecho (el host arrancaba despues
     * del baile del reset). Aqui se hace explicito: se apaga el auto-init en
     * sdkconfig y se enciende el host justo despues de la SD y antes del AP,
     * que es el punto que interesa. Ver documentacion/C6_FIRMWARE_ACTUALIZACION.md.
     *
     * Si falla, NO se aborta: se sigue y que lo diga el log. Con la radio muda
     * la pantalla tiene que seguir arrancando (misma regla que victron_ble). */
    esp_err_t herr = esp_hosted_init();
    if (herr != ESP_OK) {
        ESP_LOGE(TAG, "esp_hosted_init fallo: %s (0x%x) -- la radio no responde",
                 esp_err_to_name(herr), herr);
    } else {
        herr = esp_hosted_connect_to_slave();
        if (herr != ESP_OK) {
            ESP_LOGE(TAG, "esp_hosted_connect_to_slave fallo: %s (0x%x)",
                     esp_err_to_name(herr), herr);
        } else {
            ESP_LOGI(TAG, "host de la radio (esp_hosted) arrancado tras la SD");
        }
    }

    /* --- WiFi + config server --- */
    /* SE RESPETA EL ESP_FAIL DE wifi_ap_init (A7-04, auditoria del 29-nov-2026):
     * el fail-closed corta el AP cuando sale ABIERTO (o no se puede comprobar)
     * y devuelve ESP_FAIL; arrancar aqui el HTTP+DNS igual servia el portal
     * sobre ese AP con las credenciales Basic en claro. El portal queda parado
     * y el aviso queda en el log (en wifi_ap_init). */
    esp_err_t werr = wifi_ap_init();
    if (werr == ESP_OK) {
        config_server_start();
    } else {
        ESP_LOGW(TAG, "wifi_ap_init fallo (%s): NO arranco el portal HTTP+DNS "
                      "(no se sirve sobre un AP sin garantias)",
                 esp_err_to_name(werr));
    }
    /* Actualizar SSID real del AP en el UI */
    if (s_ui) ui_update_wifi_ssid(s_ui);

    /* --- Publisher UDP hacia el mini (1 Hz broadcast 192.168.4.255:4242) --- */
    udp_tx_start();
    /* --- Escucha del latido de la cabina (unicast 4243 cada 2 s) ---
     * Es lo que le dice al vigilante del AP si el enlace va bien en los DOS
     * sentidos; sin esto solo puede mirar su tabla de concesiones DHCP. */
    udp_latido_start();

    /* Que quede en el log que firmware lleva la radio (util para soporte).
     * EL RETORNO SE COMPRUEBA (A1-07, auditoria del 29-nov-2026; mismo criterio
     * que H-48 en udp_tx.c): si la tarea no se crea, la version de la radio no
     * sale por ningun lado y no quedaba ni una linea que lo dijera. */
    if (xTaskCreate(radio_version_task, "radio_ver", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no he podido crear la tarea de version de la radio (C6): "
                      "su firmware no quedara en el log");
    }
}

/* Historicos (bateria/energia/viaje/solar) + alertas + NE185. */
static void init_telemetry(void)
{
    if (battery_history_init() == ESP_OK) {
        /* Mismo criterio que frigo/datalogger: solo vigilar lo que de
         * verdad arranco. */
        battery_history_set_heartbeat_cb(bh_flush_heartbeat);
    }
    /* Retencion de logs (18-sep-2026): los CSV de datos (bateria/frigo/ne185v)
     * ocupan ~570 KB al dia, asi que se guardan 120 dias -- un viaje de 3 meses
     * cabe entero (con 60 se perdian los primeros 30 dias en marcha). Las
     * sesiones de vigilancia son otra cosa (hasta ~35 MB cada una): se quedan
     * en 60 dias, que fue la retencion que se decidio el 24-ago-2026. */
    log_cleanup_init(120);                 /* datos: viajes de hasta 4 meses */
    log_cleanup_set_vigilancia_days(60);   /* camaras: como estaba */
    /* Si la placa se reinicio estando en modo ausente (corte de corriente,
     * OTA, lo que sea), el modo queda apagado y la furgo sin vigilancia: se
     * lee de NVS para poder avisar (aviso que publica /ausente y enseña la
     * app). Aqui, una vez, al arrancar. */
    ausente_boot_check();
    /* El aviso de "se van a borrar N ficheros" NO se hace aqui: el recorrido de
     * directorios de log_cleanup es de lo mas hambriento de pila de ESP-IDF y
     * main_task tiene ~3,5 KB. Puesto aqui, la placa se caia con
     * "Guru Meditation Error: Core 0 panic'ed (Stack protection fault)" justo
     * despues de arrancar la camara (lo cazo la bateria de pruebas del
     * 21-sep-2026, con coredump incluido). Va dentro de la tarea de limpieza,
     * que tiene 6144 B y ya hace ese mismo recorrido. */
    if (log_cleanup_task_handle()) log_cleanup_set_heartbeat_cb(log_cleanup_heartbeat);
    alerts_init();
    energy_today_init();
    trip_computer_init();
    /* Las LAPIDAS antes que nada de los historicos: lo que se borro a mano no
     * puede volver de los CSV de los viajes ni del historicos.json de la
     * tarjeta, y los dos modulos de abajo ya pueden importar al arrancar. */
    historicos_borrados_init();
    bombonas_init();      /* registro de cambios de bombona (Ajustes -> Autocaravana) */
    repostajes_init();    /* historico de repostajes (NVS; se importa de la SD al abrirlo) */
    /* HISTORICOS PORTABLES (10-dic-2026): suma a la NVS lo que traiga
     * /sdcard/vehiculo/historicos.json. Va AQUI y no en init_sd_rtc_frigo()
     * aunque la SD se monte alli, porque las dos NVS que hay que rellenar se
     * cargan justo arriba (bombonas_init/repostajes_init); y no en
     * init_network() porque es anterior a este init.
     *
     * Que no frene el arranque ni lo tumbe:
     *   - el cerrojo de la SD se pide con 1000 ms (no los 3000 de la escritura)
     *     y, si la tarjeta esta ocupada, se sigue arrancando;
     *   - que el fichero no exista es lo normal en una tarjeta sin historicos y
     *     NO es un error; solo un fallo real de tarjeta devuelve false, y aqui
     *     se queda en un aviso (la pantalla ya tiene la NVS, y el portal puede
     *     reintentar con /api/historicos/recuperar);
     *   - si hay apuntes nuevos, el propio modulo reescribe el JSON y esa
     *     escritura va con el mismo tope de SD. La primera vez que esta placa
     *     abre los historicos puede caer aqui la importacion unica de los CSV
     *     de la tarjeta (ver repostajes.c/bombonas.c), que es trabajo que ya
     *     hacia la pantalla. */
    {
        int nuevas = 0;
        esp_task_wdt_reset();   /* el arranque esta vigilado: cuerda antes */
        if (!historicos_sd_importar(&nuevas)) {
            ESP_LOGW(TAG, "no he podido recuperar los historicos de la tarjeta "
                          "(sigo arrancando con los de la NVS)");
        } else if (nuevas > 0) {
            ESP_LOGI(TAG, "historicos recuperados de la tarjeta: %d apuntes nuevos", nuevas);
            /* AVISO EN PANTALLA (pedido del duenno, 10-dic-2026): el resultado
             * de la importacion solo salia por el log, o sea que habia que
             * enterarse con el cable puesto. Se avisa SOLO cuando hay algo
             * nuevo (un arranque sin novedades no merece un cartel), con un
             * aviso breve que se quita solo: no es modal y no pide ningun toque
             * (ver ui_aviso_breve en ui.c, con el porque de ese mecanismo).
             *
             * AQUI ya existe la UI (se creo en init_display_ui, ~2 s), pero
             * SEGUIMOS EN LA TAREA DE app_main, no en la de LVGL: el cerrojo lo
             * coge la propia funcion y si no puede no pinta nada y sigue. El
             * splash aun esta puesto (se quita 1 s mas tarde en
             * finish_boot_splash): el aviso se crea en lv_layer_top DESPUES,
             * asi que se ve encima y sigue en pantalla cuando el splash se va. */
            char aviso[64];
            snprintf(aviso, sizeof aviso, "Históricos: %d apuntes de la tarjeta", nuevas);
            ui_aviso_breve(aviso, 5000);
        }
    }
    /* Produccion solar dia a dia (compara temporadas: placa de 125 W vs la de
     * 250/300 W prevista). Despues del montaje de SD: lee su historico de ahi. */
    solar_daily_init();

    /* NE185 (RS-485 directo via MAX485 onboard, UART1 GPIO 26/27).
     * Habla con el derivador Nordelettronica NE185 que sustituye al
     * panel NE187 retirado. Conector J5 expone el bus en MX 1.25 4P. */
    ne185_init();

    /* Log de comparacion voltaje NE185 (crudo) vs SmartShunt. Solo escribe CSV
     * en la SD, no pinta nada. Sirve para deducir la formula real del NE185,
     * que hoy esta sin verificar (ver ne185_vlog.h). */
    ne185_vlog_init();
}

/* Anuncio Senso4s (nivel de bombona): se parsea y se guarda el ultimo estado
 * valido. Corre en la tarea NimBLE; no toca LVGL. */
static void senso4s_ble_cb(uint16_t company_id, const uint8_t *data,
                           size_t len, const uint8_t addr[6])
{
    senso4s_adv_t adv;
    if (senso4s_parse_adv(company_id, data, len, addr, &adv)) {
        senso4s_estado_aplicar(&adv);
    }
}

/* Audio (codec ES8311 + beep de prueba) + BLE Victron. */
static void init_audio_ble(void)
{
    /* Audio: inicializar codec ES8311 + PA y hacer beep de prueba */
    {
        i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();
        if (i2c_bus) {
            esp_err_t ar = audio_init(i2c_bus);
            if (ar == ESP_OK) {
                /* Beeps en bucle para diagnostico */
                audio_play_jingle(AUDIO_JINGLE_BOOT_OK);
            } else {
                ESP_LOGW(TAG, "audio_init falla: %s", esp_err_to_name(ar));
            }
        } else {
            ESP_LOGW(TAG, "I2C bus no disponible para audio");
        }
    }
    /* Telemetria del viaje: mientras haya uno abierto, va dejando su rastro en
     * la carpeta del viaje ademas del historico de siempre. */
    viaje_telemetria_start();
    stack_watch_start();
    perf_start();

    victron_ble_register_callback(ui_on_panel_data);

    /* Senso4s (nivel de bombona): anuncios sin cifrar en el mismo escaneo. Se
     * parsean y guardan aqui; la UI/el portal los leen del estado. */
    victron_ble_register_extra_adv_cb(senso4s_ble_cb);

    /* EL ARRANQUE DEL BLE VA EN SU PROPIA TAREA (09-dic-2026). victron_ble_init()
     * habla con la radio por RPC para encender el controlador BT del C6, y ese
     * RPC puede tardar o quedarse en el timeout de 5 s. En la tarea main eso
     * revienta el watchdog (paso en el banco: "task_wdt: - main (CPU 0)" con el
     * host 3.x y la radio 2.x, que no entiende el mensaje). En su tarea, un fallo
     * de la radio se queda en un aviso y la pantalla sigue arrancando. */
    victron_ble_task_arrancar();

    /* Modo simulacion: inyecta datos ficticios para previsualizar Overview.
     * DESACTIVADO en produccion (doble seguro, como el tour): descomentar la
     * llamada Y poner SIM_OVERVIEW_ENABLE=1 en sim_overview.h para usarlo.
     * Se activo brevemente el 07-sep-2026 en la P4 de reserva para las
     * pruebas de banco con la 35cabina; desactivado otra vez el mismo dia. */
    /* Simulacion: con SIM_OVERVIEW_ENABLE a 1 inyecta datos ficticios (banco). */
    if (SIM_OVERVIEW_ENABLE) {
        sim_overview_start();
    }
}

/* Timers periodicos: traza de memoria, backup de hora, y modo nocturno
 * (auto-brillo por hora/luminosidad). */
static void init_periodic_timers(void)
{
    /* --- Traza de memoria cada 10 min (vigilar fugas con uptime largo) --- */
    static esp_timer_handle_t heap_log_timer;
    const esp_timer_create_args_t heap_log_timer_args = {
        .callback        = &heap_log_cb,
        .arg             = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name            = "heap_log",
    };
    esp_err_t timer_err = esp_timer_create(&heap_log_timer_args, &heap_log_timer);
    if (timer_err == ESP_OK) timer_err = esp_timer_start_periodic(heap_log_timer, HEAP_LOG_INTERVAL_US);
    if (timer_err != ESP_OK) ESP_LOGW(TAG, "timer heap_log no arranco: %s", esp_err_to_name(timer_err));

    /* --- Odometro del viaje por GPS, cada 5 s --- */
    static esp_timer_handle_t gps_odo_timer;
    const esp_timer_create_args_t gps_odo_args = {
        .callback        = &gps_odometro_cb,
        .arg             = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name            = "gps_odo",
    };
    timer_err = esp_timer_create(&gps_odo_args, &gps_odo_timer);
    if (timer_err == ESP_OK) timer_err = esp_timer_start_periodic(gps_odo_timer, 5ULL * 1000000ULL);
    if (timer_err != ESP_OK) ESP_LOGW(TAG, "timer gps_odo no arranco: %s", esp_err_to_name(timer_err));

    /* Backup horario de la hora del sistema en NVS */
    static esp_timer_handle_t rtc_backup_timer;
    const esp_timer_create_args_t rtc_backup_args = {
        .callback        = &rtc_backup_timer_cb,
        .arg             = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name            = "rtc_backup",
    };
    timer_err = esp_timer_create(&rtc_backup_args, &rtc_backup_timer);
    /* Cada 5 MINUTOS, no cada hora (auditoria del 13-oct-2026): si el RX8025T
     * pierde la hora (pila, o corte), este respaldo es lo que se restaura al
     * arrancar, y con una hora de cadencia el reloj volvia hasta 1 h + lo que
     * durara el corte atras. Con 5 min, el error es de minutos. Son 288 commits
     * al dia en una NVS de 16 KB: el desgaste no es problema (auditoria de
     * rendimiento) y ya hay otros cuatro escritores con esa misma cadencia. */
    if (timer_err == ESP_OK) timer_err = esp_timer_start_periodic(rtc_backup_timer, 300ULL * 1000000ULL);
    if (timer_err != ESP_OK) ESP_LOGW(TAG, "timer rtc_backup no arranco: %s", esp_err_to_name(timer_err));

    /* Modo nocturno: re-evalúa cada 60 s y aplica brillo segun la hora. */
    s_bright_mutex = xSemaphoreCreateMutex();   /* serializa el cb de brillo (R3) */
    static esp_timer_handle_t night_timer;
    const esp_timer_create_args_t night_args = {
        .callback        = &night_mode_timer_cb,
        .arg             = s_ui,
        .dispatch_method = ESP_TIMER_TASK,
        .name            = "night_mode",
    };
    timer_err = esp_timer_create(&night_args, &night_timer);
    /* Cada 4 s: suficiente para que el auto-brillo siga la luz ambiente con
     * fluidez (la luma ya va suavizada) sin trabajo inutil (aplica solo si cambia). */
    if (timer_err == ESP_OK) timer_err = esp_timer_start_periodic(night_timer, 4ULL * 1000000ULL);
    if (timer_err != ESP_OK) ESP_LOGW(TAG, "timer night_mode no arranco: %s", esp_err_to_name(timer_err));
    /* Aplicación inmediata para no esperar al arrancar */
    night_mode_timer_cb(s_ui);
}

/* Splash visible al menos 1.5 s desde su creacion (splash_show, en
 * init_display_ui), luego ocultar y ofrecer el aviso de "Nuevo viaje?". */
static void finish_boot_splash(void)
{
    if (lvgl_port_lock(0)) {
        splash_hide();
        /* Aqui salia el aviso "Nuevo viaje?" (24-ago-2026: retirado). Era un
         * SEGUNDO viaje, en paralelo al del cuaderno de la cabina, y preguntaba
         * por el en la pantalla de atras. Ahora los contadores los abre y los
         * cierra el viaje de verdad, por /api/viaje. */
        lvgl_port_unlock();
    }
}

/* Camara (fase 1: solo init + deteccion, sin tocar brillo todavia) + feed
 * periodico de telemetria al modo excedente solar del frigo. */
static void init_camera_and_solar_feed(void)
{
    /* (EL CERROJO DEL BUS SD SE CREA AHORA AL PRINCIPIO DE app_main: ver el
     * comentario de alli. Nacio aqui el 16-oct-2026, pero este init es el ULTIMO,
     * asi que durante medio arranque -- datalogger, logs, portal -- el lock
     * devolvia true sin tomar nada; auditoria del 27-oct-2026, B13.) */
    /* Fase 1 camara: solo init + deteccion del sensor (NO toca el brillo todavia).
     * Si falla, el resto del firmware sigue normal (aislado). */
    camera_init(bsp_i2c_get_handle());
    /* La camara solo captura si alguien necesita la imagen: la vigilancia, o el
     * auto-brillo. Con el auto-brillo apagado (que es lo que hay hoy) se queda
     * en reposo en vez de coger un fotograma cada 2 s para nadie. Si algun dia
     * se vuelve a poner s_auto_brightness a true, esto lo reactiva solo. */
    camera_set_luma_wanted(s_auto_brightness);

    /* Feed periodico de telemetria (Victron SoC/PV + NE185 shore/fresh)
     * al modo excedente solar del frigo. */
    const esp_timer_create_args_t sol_feed = {
        .callback = frigo_solar_feed_cb,
        .name     = "sol_feed",
    };
    esp_timer_handle_t sol_feed_timer;
    esp_err_t timer_err = esp_timer_create(&sol_feed, &sol_feed_timer);
    if (timer_err == ESP_OK) timer_err = esp_timer_start_periodic(sol_feed_timer, 1000000);  /* 1 s */
    if (timer_err != ESP_OK) ESP_LOGW(TAG, "timer sol_feed no arranco: %s", esp_err_to_name(timer_err));
}

/* Marca la version actual como buena (cancela el rollback automatico de OTA
 * si venimos de una actualizacion "a prueba"). */
static void mark_boot_successful(void)
{
    /* Damos por buena esta version: hemos llegado al final del arranque.
     *
     * Si viene de una actualizacion por Wi-Fi, hasta aqui estaba "a prueba"; si
     * se hubiera colgado antes (pantalla DSI, camara, SD, C6...) el bootloader
     * habria vuelto SOLO a la version anterior en el siguiente arranque. En un
     * arranque normal (grabado por cable) no hace nada.
     *
     * Requiere CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE y un bootloader grabado por
     * USB: ver el comentario en sdkconfig.defaults. */
    esp_err_t ota_ok = esp_ota_mark_app_valid_cancel_rollback();
    if (ota_ok != ESP_OK) {
        ESP_LOGW("main", "no se pudo marcar la version como buena: %s",
                 esp_err_to_name(ota_ok));
    }
}

/* ── app_main ────────────────────────────────────────────────── */
void app_main(void)
{
    /* EL ARRANQUE, VIGILADO (A1-01, auditoria del 29-nov-2026): el Task WDT de
     * IDF solo llevaba las dos tareas idle y el monitor SW (watchdog.c) mira
     * los heartbeats de las demas tareas -- este arranque no lo vigilaba nadie:
     * un init que se colgara dejaba la placa encendida y muda para siempre.
     * Patron de la cabina (main_app.c): la tarea principal se suscribe al TWDT
     * desde el principio y se le da cuerda en las esperas largas de abajo; al
     * terminar app_main la tarea muere y el TWDT la desuscribe solo. (Falta el
     * retoque complementario en watchdog.c -- anotar el arranque para el
     * monitor SW -- que hace otro agente.) */
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    /* La etapa se guarda en RTC_NOINIT: si este arranque se cuelga, el
     * siguiente watchdog_init() dira en que fase se quedo. Se marca ANTES de
     * cada init_*; el reset del TWDT va despues. */
    watchdog_etapa_inicio();
    watchdog_etapa_marca(WD_ETAPA_DIAG);

    /* EL CERROJO DEL BUS SD, ANTES QUE NADA (auditoria del 27-oct-2026, B13).
     * Lo usan el datalogger, el historico de bateria, los logs, el portal entero
     * y la propia camara. Se creaba dentro de init_camera_and_solar_feed(), que
     * es el ULTIMO init: durante todo el arranque anterior camera_sd_bus_lock()
     * devolvia true SIN TOMAR NADA (el mutex era NULL), que es justo la carrera
     * que el cerrojo existe para evitar. Es idempotente, asi que no cambia nada
     * mas. */
    camera_sd_bus_init();
    /* NO SE VUELVE DE app_main CON EL SISTEMA A MEDIO MONTAR (auditoria del
     * 25-nov-2026, H-11): volver de app_main mata la tarea principal y aqui se
     * saldria ANTES de montar NVS, watchdog, UI y AP: placa encendida, muda y sin
     * nadie que la reinicie (el Task WDT vigila las idle, que siguen corriendo).
     * Si esto falla, se reinicia. */
    if (!init_boot_diagnostics()) {
        ESP_LOGE(TAG, "diagnostico de arranque fallido: reinicio en vez de quedarme mudo");
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    watchdog_etapa_marca(WD_ETAPA_NVS_WDT);
    init_nvs_wifi_pass_watchdog();
    esp_task_wdt_reset();   /* A1-01: NVS + clave del AP + watchdog_init */
    watchdog_etapa_marca(WD_ETAPA_DISPLAY);
    init_display_ui();
    esp_task_wdt_reset();   /* A1-01: panel DSI + LVGL + splash */
    watchdog_etapa_marca(WD_ETAPA_SD_RTC_FRIGO);
    init_sd_rtc_frigo();
    esp_task_wdt_reset();   /* A1-01: SD + RTC + hora + frigo */
    watchdog_etapa_marca(WD_ETAPA_NETWORK);
    init_network();
    esp_task_wdt_reset();   /* A1-01: radio C6 + AP + portal + UDP */
    watchdog_etapa_marca(WD_ETAPA_TELEMETRY);
    init_telemetry();
    esp_task_wdt_reset();   /* A1-01: historicos + limpieza + alertas */
    watchdog_etapa_marca(WD_ETAPA_AUDIO_BLE);
    init_audio_ble();
    esp_task_wdt_reset();   /* A1-01: codec + BLE Victron */
    watchdog_etapa_marca(WD_ETAPA_TIMERS);
    init_periodic_timers();
    finish_boot_splash();
    esp_task_wdt_reset();   /* A1-01: timers + cierre del splash */
    avisar_nvs_borrada();   /* A1-06: la UI ya esta arriba; aviso si se borro la NVS */
    watchdog_etapa_marca(WD_ETAPA_CAMERA);
    init_camera_and_solar_feed();
    esp_task_wdt_reset();   /* A1-01: camara (init + deteccion del sensor) */

        /* Ya hay reloj (venga del RTC o del respaldo en NVS): apuntar la fecha de
     * este arranque. Si el arranque fue para reprogramar (cable, OTA o boton),
     * watchdog_anota_arranque() lo ignora a proposito. */
    watchdog_anota_arranque();

    /* REGRESION DE A1-01, arreglada el 29-nov-2026: app_main esta suscrita al
     * Task WDT desde el principio para que un cuelgue del ARRANQUE reinicie la
     * placa. Pero al volver de app_main la suscripcion se quedaba viva sin que
     * nadie la alimentara (la tarea main no se borra del todo al volver, visto
     * en el serial: "Task watchdog got triggered ... - main (CPU 0)" cada ~10 s
     * con la placa YA arrancada -- bucle de reinicios). El arranque ya esta
     * protegido (resets entre fases); a partir de aqui vigilan el monitor SW y
     * la tarea de stream de la camara, que se suscribe ella misma: se
     * DESUSCRIBE la tarea main y se acaban los falsos disparos. */
    esp_task_wdt_delete(NULL);

logSection("Setup complete");
    mark_boot_successful();
    watchdog_etapa_marca(WD_ETAPA_RUNNING);
    perf_log_pilas("final del arranque");
}
