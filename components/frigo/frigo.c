#include "frigo.h"
#include "frigo_solar.h"
#include "onewire_bus.h"
#include "ds18b20.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

static const char *TAG = "FRIGO";

#define NVS_NS           "frigo"

/* Lo pone load_nvs y lo consume la escritura de despues: no se puede escribir
 * dentro de load_nvs porque abre la NVS en solo lectura. */
static bool s_migrar_umbrales;
#define NVS_KEY_ASSIGN   "assign"
#define NVS_KEY_TMIN     "tmin"
#define NVS_KEY_TMAX     "tmax"
/* Version de los umbrales guardados. Sirve para que un cambio del valor por
 * DEFECTO llegue a los aparatos que ya tienen los suyos escritos: sin esto, lo
 * guardado gana siempre y el cambio no se notaria en la unica placa que
 * importa, la que esta montada. Se sube al cambiar los defectos. */
#define NVS_KEY_UMBRAL_V "umbral_v"
#define UMBRAL_VERSION   2
#define NVS_KEY_FANMIN   "fanmin"
#define NVS_KEY_SOL_EN   "sol_en"
#define NVS_KEY_SOL_ON   "sol_on"
#define NVS_KEY_SOL_OFF  "sol_off"
#define NVS_KEY_ROLEADDR "roleaddr"
/* Acumulado de sol de hoy: dia en formato AAAAMMDD + milisegundos. Se apunta
 * cada ~5 min para que un reinicio a mediodia (OTA, corte de 12 V) no deje el
 * chivato y la columna min_solar_hoy del CSV mintiendo a la baja. Auditoria del
 * 13-sep-2026. */
#define NVS_KEY_SOL_DIA  "sol_dia"
#define NVS_KEY_SOL_MS   "sol_ms"
#define SOL_GUARDAR_MS   (5u * 60u * 1000u)

#define READ_INTERVAL_MS   2000
#define LEDC_CHANNEL       LEDC_CHANNEL_0
#define LEDC_TIMER         LEDC_TIMER_0
#define LEDC_RESOLUTION    LEDC_TIMER_10_BIT
#define FAN_HYST_DEG       0.5f

static frigo_state_t      s_state = {
    .T_Aletas     = -127.0f,
    .T_Congelador = -127.0f,
    .T_Exterior   = -127.0f,
    /* 45/55 desde el 23-ago-2026 (antes 40/50, y 35/45 en las primeras
     * versiones). El ventilador arranca a 45 grados de aleta y llega al maximo
     * a 55. Peticion del usuario sobre su frigo trivalente Dometic. */
    .T_min        = 45,
    .T_max        = 55,
    .fan_min_pct  = FRIGO_FAN_MIN_DUTY_PCT,
    .assignment   = {0, 1, 2},
};
static SemaphoreHandle_t  s_mutex = NULL;
/* Ultima copia consistente de s_state, actualizada bajo lock en cada lectura
 * correcta; sirve de fallback si el lock esta ocupado (evita leer s_state
 * a medio escribir). */
static frigo_state_t      s_last_good;
static bool                s_last_good_valid = false;
static frigo_update_cb_t  s_cb    = NULL;
static frigo_heartbeat_cb_t s_hb_cb = NULL;
static onewire_bus_handle_t s_bus  = NULL;
static ds18b20_device_handle_t s_devs[FRIGO_MAX_SENSORS] = {0};
/* Ultimo valor bueno de cada sonda y fallos seguidos. Sin esto, UN error de CRC
 * en la lectura del scratchpad dejaba el ciclo sin dato: la sonda se pintaba
 * vacia y, si era la de aletas (la que manda sobre el ventilador), el ventilador
 * se paraba en seco. Caso real del 13-nov-2026 con la sonda de aletas: la
 * detectaba y "a veces fallaba". */
static float    s_ultimo_bueno[FRIGO_MAX_SENSORS]    = {-127.0f, -127.0f, -127.0f};
static uint8_t  s_fallos_seguidos[FRIGO_MAX_SENSORS] = {0, 0, 0};
static int64_t  s_ultimo_aviso_us = 0;
#define SONDAS_FALLOS_TOLERADOS  3    /* ciclos (~3 s) aguantando el ultimo valor */
#define SONDAS_AVISO_CADA_US     (60LL * 1000000LL)   /* y un aviso por minuto como mucho */
/* Config del bus guardada: hace falta para poder recrearlo en caliente. */
static onewire_bus_config_t s_bus_cfg = { .bus_gpio_num = FRIGO_ONEWIRE_GPIO };
static onewire_bus_rmt_config_t s_rmt_cfg = { .max_rx_bytes = 10 };
/* Ultimo estado de banderas visto, para avisar solo cuando aparece el problema
 * y no en cada escaneo mientras dura. */
static uint8_t s_scan_flags = 0;
/* La UI pide escaneo desde otro hilo; frigo_task lo atiende. */
static volatile bool s_rescan_req = false;
/* Una lectura fuera de este margen no es una temperatura: es un error disfrazado
 * (85.0 es el valor de power-on del DS18B20 y -127 el "sin dato").
 *
 * Y 85.0 EXACTO tampoco vale, aunque caiga dentro del margen: es lo que devuelve
 * el DS18B20 que aun no ha convertido (registro de power-on). Con el margen a
 * secas se colaba como temperatura buena y, si era la sonda de aletas, ponia el
 * ventilador al 100 % (85 > T_max). Un frigo no esta nunca a 85 grados; si
 * algun dia hiciera falta ese valor, que venga de una conversion de verdad, no
 * del registro de arranque. Detectado el 19-nov-2026 junto con el desfase de la
 * pantalla del panel del frigo. */
static bool temp_valida(float t)
{
    if (t == 85.0f) return false;
    return t >= -120.0f && t <= 125.0f;
}

/* Definida mas abajo (junto al resto del escaneo), pero frigo_task la usa antes. */
static void escanear_y_aplicar(bool recuperar);
/* Cuando el sim inyecta datos (banco sin sondas), frigo_task deja de escribir
 * s_state para no pisar los valores simulados (evita el parpadeo de las temps). */
static volatile bool s_sim_mode = false;

/* Modo excedente solar: config + estado + ultima telemetria empujada por main. */
static bool     s_sol_en      = false;
static uint8_t  s_sol_on_pct  = 95;
static uint8_t  s_sol_off_pct = 80;
static frigo_solar_sm_t s_sol_sm = {0};
static uint16_t s_sol_soc_deci = 0;
static uint16_t s_sol_pv_w     = 0;
static bool     s_sol_shore    = false;
static bool     s_sol_fresh    = false;
static uint32_t s_sol_feed_ms  = 0;
/* Tiempo que el frigo ha estado tirando del excedente solar HOY. Se acumula en
 * frigo_solar_tick (corre cada ~1 s) con el reloj monotonico: el intervalo que
 * se suma es el YA transcurrido con el rele cerrado. El dia lo marca el RTC; si
 * el RTC no fuese valido (pila agotada), no se reinicia y cuenta desde el
 * arranque. Lo consume el log (columna min_solar_hoy) y el chivato del panel. */
static uint32_t s_sol_last_ms  = 0;
static uint32_t s_sol_ms_hoy   = 0;
static int      s_sol_dia      = -1;
/* Ultimo valor apuntado en NVS y cuando: para guardar solo si ha cambiado y
 * como mucho cada SOL_GUARDAR_MS. */
static uint32_t s_sol_ms_guardado   = 0;
static uint32_t s_sol_last_save_ms  = 0;
/* Simulacion (banco/capturas): que se VEA el excedente activo sin cerrar el
 * rele. Solo surte efecto con s_sim_mode ya puesto por frigo_sim_inject(), y
 * solo lo llama sim_overview.c con SIM_OVERVIEW_ENABLE=1; en produccion nadie
 * llama a frigo_sim_solar() y esto se queda en false. */
static volatile bool     s_sim_solar     = false;
static volatile uint16_t s_sim_solar_min = 0;

/* ── NVS ─────────────────────────────────────────────────────── */
static void nvs_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t buf[FRIGO_MAX_SENSORS];
    size_t  len = sizeof(buf);
    if (nvs_get_blob(h, NVS_KEY_ASSIGN, buf, &len) == ESP_OK)
        memcpy(s_state.assignment, buf, FRIGO_MAX_SENSORS);
    /* Direccion de la sonda de cada rol. Si no esta (primer arranque con esta
     * version), queda a cero y escanear_y_aplicar hace la migracion desde
     * assignment[]. */
    size_t rlen = sizeof(s_state.role_addr);
    if (nvs_get_blob(h, NVS_KEY_ROLEADDR, s_state.role_addr, &rlen) != ESP_OK)
        memset(s_state.role_addr, 0, sizeof(s_state.role_addr));
    uint8_t v;
    uint8_t umbral_v = 0;
    nvs_get_u8(h, NVS_KEY_UMBRAL_V, &umbral_v);
    if (umbral_v >= UMBRAL_VERSION) {
        /* Al dia: manda lo guardado, que puede ser un ajuste del usuario.
         * Mismos limites que ya exige frigo_set_thresholds() al guardar --
         * un valor de NVS corrupto (bit volteado, escritura a medias) no
         * tiene por que respetarlos, y sin este clamp llevaria el
         * ventilador a un umbral sin sentido (o T_min >= T_max) hasta el
         * proximo ajuste manual. Si tras el clamp el orden sigue mal, mejor
         * quedarse con los valores de fabrica que arriesgarlo. Solo
         * importacion (config_backup.c) tenia este tipo de clamp; aqui, en
         * la carga normal de NVS, faltaba. Detectado por el usuario el
         * 09-sep-2026. */
        uint8_t tmin = s_state.T_min, tmax = s_state.T_max;
        if (nvs_get_u8(h, NVS_KEY_TMIN, &v) == ESP_OK) tmin = v;
        if (nvs_get_u8(h, NVS_KEY_TMAX, &v) == ESP_OK) tmax = v;
        if (tmin < 30) tmin = 30;
        if (tmax > 60) tmax = 60;
        if (tmin < tmax) {
            s_state.T_min = tmin;
            s_state.T_max = tmax;
        } else {
            ESP_LOGW(TAG, "umbrales de NVS fuera de rango (%u/%u tras clamp), "
                          "uso los de fabrica %d/%d",
                     tmin, tmax, s_state.T_min, s_state.T_max);
        }
    } else {
        /* Umbrales de una version anterior: se dejan los nuevos por defecto y
         * se marcan como migrados. Ocurre UNA vez; a partir de ahi, lo que
         * ponga el usuario en Ajustes se respeta. */
        s_migrar_umbrales = true;
        ESP_LOGW(TAG, "umbrales antiguos en NVS -> paso a los nuevos por "
                      "defecto %d/%d", s_state.T_min, s_state.T_max);
    }
    if (nvs_get_u8(h, NVS_KEY_FANMIN, &v) == ESP_OK) {
        s_state.fan_min_pct = (v > 60) ? 60 : v;   /* mismo techo que frigo_set_fan_min() */
    }
    uint8_t sv;
    if (nvs_get_u8(h, NVS_KEY_SOL_EN,  &sv) == ESP_OK) s_sol_en      = sv ? true : false;
    if (nvs_get_u8(h, NVS_KEY_SOL_ON,  &sv) == ESP_OK) {
        if (sv < 80) sv = 80;                       /* mismos limites que */
        if (sv > 100) sv = 100;                      /* frigo_solar_set_soc_on() */
        s_sol_on_pct = sv;
    }
    if (nvs_get_u8(h, NVS_KEY_SOL_OFF, &sv) == ESP_OK) {
        if (sv < 50) sv = 50;                        /* mismos limites que */
        if (sv > (uint8_t)(s_sol_on_pct - 5)) sv = (uint8_t)(s_sol_on_pct - 5);  /* frigo_solar_set_soc_off() */
        s_sol_off_pct = sv;
    }
    /* Acumulado de sol de hoy. Se carga tal cual: si el dia guardado no es el de
     * hoy, el propio tick lo pone a cero en cuanto tenga fecha del RTC. */
    {
        uint32_t dia = 0, ms = 0;
        if (nvs_get_u32(h, NVS_KEY_SOL_DIA, &dia) == ESP_OK &&
            nvs_get_u32(h, NVS_KEY_SOL_MS,  &ms)  == ESP_OK && ms > 0) {
            s_sol_dia    = (int)dia;
            s_sol_ms_hoy = ms;
        }
    }
    nvs_close(h);
}

/* NVS save en tarea dedicada para no bloquear LVGL */
static void nvs_save_task(void *arg)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            nvs_set_blob(h, NVS_KEY_ASSIGN, s_state.assignment, FRIGO_MAX_SENSORS);
            nvs_set_blob(h, NVS_KEY_ROLEADDR, s_state.role_addr,
                         sizeof(s_state.role_addr));
            nvs_set_u8(h, NVS_KEY_UMBRAL_V, UMBRAL_VERSION);
            nvs_set_u8(h, NVS_KEY_TMIN, s_state.T_min);
            nvs_set_u8(h, NVS_KEY_TMAX, s_state.T_max);
            nvs_set_u8(h, NVS_KEY_FANMIN, s_state.fan_min_pct);
            nvs_set_u8(h, NVS_KEY_SOL_EN,  s_sol_en ? 1 : 0);
            nvs_set_u8(h, NVS_KEY_SOL_ON,  s_sol_on_pct);
            nvs_set_u8(h, NVS_KEY_SOL_OFF, s_sol_off_pct);
            xSemaphoreGive(s_mutex);
        } else {
            /* Se iba SIN ESCRIBIR NADA y sin decirlo: el ajuste que el usuario
             * acababa de tocar se perdia en silencio y solo se notaba al
             * siguiente arranque, cuando volvia al valor de antes. Improbable
             * (la lectura de sondas no retiene este cerrojo), pero mientras no
             * se demuestre lo contrario esto es lo unico que explicaria que los
             * umbrales del frigo volvieran solos. */
            ESP_LOGE(TAG, "NO se pudo guardar en NVS: cerrojo ocupado. "
                          "El ajuste que acabas de cambiar se ha PERDIDO.");
        }
        nvs_commit(h);
        nvs_close(h);
    }
    vTaskDelete(NULL);
}

static void nvs_save(void)
{
    if (xTaskCreate(nvs_save_task, "frigo_nvs", 3072, NULL, 3, NULL) != pdPASS)
        ESP_LOGW(TAG, "nvs_save: no pude crear la tarea, ajuste no persistido");
}

/* ── PWM ─────────────────────────────────────────────────────── */
/* Ultimo % efectivamente aplicado al LEDC (tras suelo/kickstart). Sirve para
 * detectar el paso de parado->girando y disparar el pulso de arranque. */
static volatile uint8_t s_last_applied = 0;   /* la lee la tarea de esp_timer (kick) */

/* Duty crudo al LEDC (0-100% -> 0-1023 en 10 bits). SIN log: las marcas de
 * carga se ponen una vez por rampa, no por escalon (ver fan_rampa). */
static void fan_apply_duty(uint8_t pct)
{
    uint32_t duty = ((uint32_t)pct * 1023) / 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL);
}

/* ── RAMPA LARGA DEL VENTILADOR (14-nov-2026: alargada otra vez) ────────────
 *
 * De 0 al objetivo a **10 %/s**: 1 % cada 100 ms, o sea **0 -> 100 en 10
 * segundos** (7 s de verdad, porque los primeros 30 % van de golpe al suelo).
 * Antes eran 200 ms (10 % cada 15 ms) con un pulso al 100 % de 700 ms (el
 * "kickstart"), luego 20 %/s (1 % cada 50 ms). Se alarga por gusto: no hay
 * prisa y el arranque queda escalonado, sin escalones que se oigan.
 *
 * POR QUE ASI Y NO UN SALTO AL 100 %. Una rampa lenta reduce la corriente de
 * arranque (el pico de un motor parado es el mayor que va a pedir), el golpe en
 * el rail de 12 V y el ruido del arranque.
 *
 * EL SUELO SI VA DE GOLPE, y es a proposito: por debajo del minimo util (30 %,
 * ajustable en Ajustes) el ventilador no gira, asi que la rampa EMPIEZA ahi y
 * sube desde ahi. Ese primer paso (0 -> 30 %) es un sexto del escalon de antes.
 *
 * LA MISMA RAMPA PARA ARRANCAR Y PARA PARAR (peticion del dueno): 1 % cada
 * 100 ms en los dos sentidos, o sea 10 s de 0 a 100, 7 s de 30 a 100 y 10 s de
 * 100 a 0. Al parar
 * el motor se acompania hasta 0 en vez de cortarle la corriente de golpe (eso
 * ultimo es lo que mas castiga al MOSFET y al rail: cortar 1 A de 12 V de un
 * tajo). Tarda un poco mas en quedarse quieto, y da igual: el ventilador del
 * frigo no tiene ninguna prisa por pararse.
 */
#define FAN_RAMP_STEP_PCT   1     /* % por paso, subiendo y bajando */
#define FAN_RAMP_STEP_MS    100   /* y cada cuanto: 1 %/100 ms = 10 %/s */
static esp_timer_handle_t s_ramp_timer = NULL;
static volatile uint8_t   s_ramp_actual;
static volatile uint8_t   s_ramp_fin;

static void fan_ramp_cb(void *arg)
{
    (void)arg;
    uint8_t a = s_ramp_actual, f = s_ramp_fin;
    if (a == f) {
        if (s_ramp_timer) esp_timer_stop(s_ramp_timer);
        return;
    }
    if (a < f) a = (uint8_t)((f - a > FAN_RAMP_STEP_PCT) ? a + FAN_RAMP_STEP_PCT : f);
    else       a = (uint8_t)((a - f > FAN_RAMP_STEP_PCT) ? a - FAN_RAMP_STEP_PCT : f);
    s_ramp_actual = a;
    fan_apply_duty(a);
}

/* Lleva el ventilador al pct pedido en rampa (o de golpe si no hay temporizador).
 * Se llama SIEMPRE con s_mutex tomado (fan_set_percent), asi que leer s_state es
 * seguro; el callback de la rampa no entra aqui. */
static void fan_rampa(uint8_t pct)
{
    if (!s_ramp_timer) { fan_apply_duty(pct); s_ramp_actual = pct; return; }
    if (pct == s_ramp_actual && s_ramp_actual == s_ramp_fin) return;

    /* Parado -> girando: el PRIMER paso va al minimo util. Por debajo de el no
     * gira, y pasar por ahi despacio solo calienta el motor sin mover aire. */
    if (s_ramp_actual == 0 && pct > 0) {
        uint8_t piso = s_state.fan_min_pct ? s_state.fan_min_pct : FRIGO_FAN_MIN_DUTY_PCT;
        if (piso > pct) piso = pct;
        s_ramp_actual = piso;
        fan_apply_duty(piso);
    }
    s_ramp_fin = pct;
    esp_timer_stop(s_ramp_timer);
    esp_timer_start_periodic(s_ramp_timer, (uint64_t)FAN_RAMP_STEP_MS * 1000);
}

static void fan_pwm_init(void)
{
    ledc_timer_config_t timer = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .timer_num       = LEDC_TIMER,
        .duty_resolution = LEDC_RESOLUTION,
        .freq_hz         = FRIGO_FAN_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&timer);

    ledc_channel_config_t ch = {
        .gpio_num   = FRIGO_FAN_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = LEDC_CHANNEL,
        .timer_sel  = LEDC_TIMER,
        .duty       = 0,
        .hpoint     = 0,
    };
    ledc_channel_config(&ch);

    const esp_timer_create_args_t ramp = {
        .callback = fan_ramp_cb,
        .name     = "fan_ramp",
    };
    if (esp_timer_create(&ramp, &s_ramp_timer) != ESP_OK) {
        ESP_LOGW(TAG, "rampa del ventilador no creada; se aplicara de golpe");
        s_ramp_timer = NULL;
    }
}

static void fan_set_percent(uint8_t pct)
{
    /* Suelo: con PWM sobre la alimentacion (MOSFET) por debajo de este % el
     * ventilador no llega a girar; lo forzamos al minimo util. Ajustable desde
     * la UI (s_state.fan_min_pct, persistido en NVS). 0 = sin suelo / apagado.
     * Llamada siempre con s_mutex tomado, asi que leer s_state es seguro. */
    uint8_t floor_pct = s_state.fan_min_pct;
    if (pct > 0 && pct < floor_pct) pct = floor_pct;

    /* SIN KICKSTART desde el 13-nov-2026: el arranque es la rampa larga (que
     * empieza en el minimo util y de ahi sube 10 %/s). Una rampa en curso se
     * sustituye por esta, que es lo que se pide. */
    fan_rampa(pct);
    s_last_applied = pct;
}

/* ── Lógica ventilador proporcional con histéresis ───────────── */
static uint8_t compute_fan(float t_aletas, uint8_t t_min, uint8_t t_max,
                            uint8_t fan_prev)
{
    if (t_aletas < -120.0f) return 0;

    float tmin = (float)t_min;
    float tmax = (float)t_max;

    if (t_aletas < tmin - FAN_HYST_DEG) return 0;
    if (t_aletas > tmax + FAN_HYST_DEG) return 100;

    if (t_aletas <= tmin) {
        if (fan_prev == 0) return 0;
        return 20;
    }

    float ratio = (t_aletas - tmin) / (tmax - tmin);
    uint8_t pct = (uint8_t)(20.0f + ratio * 80.0f);
    if (pct > 100) pct = 100;
    return pct;
}

/* Un tick de la maquina de estados del modo excedente solar. Se llama en cada
 * iteracion de frigo_task (~1-3 s; MIN_ON=30min tolera esa cadencia). */
/* FORZADO PARA PROBAR LA SALIDA (12-nov-2026).
 *
 * El modo automatico necesita SoC >= 80 % y >= 80 W de panel sostenidos 60 s,
 * o sea sol de verdad. En casa o en el taller no hay forma de probar el rele
 * (ni la salida del conector) sin inventarse el sol, asi que hay un modo de
 * prueba: -1 = automatico, 0 = forzado apagado, 1 = forzado encendido.
 * Caduca solo a los 10 min para que una prueba olvidada no deje el frigo
 * tirando de la bateria. Mientras esta forzado NO se acumulan minutos de sol
 * del dia (eso tiene que seguir contando solo el sol de verdad). */
static int      s_sol_forzado = -1;
static uint32_t s_sol_forzado_desde_ms;

#define FRIGO_SOLAR_FORZADO_MAX_MS (10u * 60u * 1000u)

void frigo_solar_forzar(int modo)
{
    if (modo > 1) modo = 1;
    if (modo < -1) modo = -1;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
    s_sol_forzado = modo;
    s_sol_forzado_desde_ms = (uint32_t)(esp_timer_get_time() / 1000);
    xSemaphoreGive(s_mutex);
    ESP_LOGW(TAG, "SOLAR: salida de excedente %s", modo < 0 ? "en AUTOMATICO" :
             (modo ? "FORZADA ENCENDIDA (prueba)" : "FORZADA APAGADA (prueba)"));
}

int frigo_solar_get_forzado(void)
{
    return s_sol_forzado;
}

static void frigo_solar_tick(void)
{
    bool relay;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    /* Frescura efectiva: main debe refrescar; si deja de hacerlo, no fresco.
     * Ventana de 10 s (antes 3 s): main alimenta cada 1 s desde la tarea
     * esp_timer COMPARTIDA, donde tambien corren los flush a SD y el auto-off
     * del portal. Un atasco puntual de esa tarea (fclose lento en la SD SPI)
     * bastaba para abrir el rele del frigo y obligar a rehacer todo el ciclo
     * SoC+PV+debounce. Esto NO relaja la comprobacion real de datos rancios:
     * la frescura de bateria/solar ya la valida dashboard_state con su propia
     * ventana de 30 s antes de llegar aqui (ver frigo_solar_feed_cb). */
    bool fresh = s_sol_fresh && ((uint32_t)(now - s_sol_feed_ms) < 10000u);
    frigo_solar_in_t in = {
        .enabled = s_sol_en, .soc_deci = s_sol_soc_deci, .pv_w = s_sol_pv_w,
        .shore = s_sol_shore, .fresh = fresh, .soc_on_pct = s_sol_on_pct,
        .soc_off_pct = s_sol_off_pct, .now_ms = now,
    };
    bool prev = s_sol_sm.active;

    /* Caducidad del forzado (10 min). */
    if (s_sol_forzado >= 0 &&
        (uint32_t)(now - s_sol_forzado_desde_ms) >= FRIGO_SOLAR_FORZADO_MAX_MS) {
        s_sol_forzado = -1;
        ESP_LOGW(TAG, "SOLAR: la prueba forzada caduco (10 min), vuelve el automatico");
    }

    if (s_sol_forzado >= 0) {
        relay = (s_sol_forzado != 0);
        s_sol_sm.active = relay;     /* que el log de cambio lo vea */
        s_sol_sm.arming = false;
    } else {
        relay = frigo_solar_eval(&in, &s_sol_sm);
    }

    /* Acumulado de hoy. Se suma el intervalo anterior (por eso mira prev, el
     * estado con el que ha estado el rele durante ese rato, no el nuevo). El
     * delta se acota a 30 s: si la tarea se atasca, no se inventan minutos. */
    if (s_sol_last_ms != 0 && now > s_sol_last_ms) {
        uint32_t delta = now - s_sol_last_ms;
        /* Tope de 30 s: la vuelta del frigo puede tardar ~6 s (enumeracion del
         * bus con el bus muerto) y un atasco mayor no debe inventar minutos. */
        if (delta > 30000u) delta = 30000u;
        if (prev && s_sol_forzado < 0) s_sol_ms_hoy += delta;
    }
    s_sol_last_ms = now;
    /* Corte de dia: solo cuando el RTC da una fecha creible (tm_year > 100).
     * El dia se apunta como AAAAMMDD (y no tm_yday) para no confundirlo con el
     * mismo dia del ano anterior. Si el dia guardado en NVS no es el de hoy,
     * esto deja el acumulado a cero: no se arrastra el sol de ayer. */
    time_t ahora = time(NULL);
    struct tm t;
    localtime_r(&ahora, &t);
    if (t.tm_year > 100) {
        int dia_hoy = (t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday;
        if (dia_hoy != s_sol_dia) {
            s_sol_dia    = dia_hoy;
            s_sol_ms_hoy = 0;
        }
    }
    /* Guardar el acumulado en NVS cada 5 min (solo si ha cambiado): un reinicio
     * a mediodia no puede dejar el chivato y la columna del CSV diciendo que hoy
     * ha habido menos sol del que ha habido. */
    bool guardar_sol = (s_sol_dia > 0 && s_sol_ms_hoy != s_sol_ms_guardado &&
                        (s_sol_last_save_ms == 0 ||
                         (now - s_sol_last_save_ms) >= SOL_GUARDAR_MS));
    uint32_t sol_dia_a_guardar = (uint32_t)s_sol_dia;
    uint32_t sol_ms_a_guardar  = s_sol_ms_hoy;
    /* A10-03 (auditoria del 29-nov-2026): el log de abajo leia
     * s_sol_soc_deci/s_sol_pv_w DESPUES de soltar el mutex: otro tick podia
     * escribirlos a medias (par torn). Se copian aqui, bajo el cerrojo, igual
     * que ya se hacia con sol_dia/sol_ms. */
    uint16_t soc_deci_log = s_sol_soc_deci;
    uint16_t pv_w_log     = s_sol_pv_w;
    /* A10-01 (auditoria del 29-nov-2026): el marcador de "guardado" se ponia
     * AQUI, antes de escribir en NVS y sin mirar retornos: con NVS llena o
     * corrupta los minutos de sol del dia se perdian en silencio al reiniciar.
     * El marcador ahora solo avanza si el set+commit entran limpios (ver el
     * bloque de abajo), asi que un fallo se reintenta en el siguiente tick. */
    xSemaphoreGive(s_mutex);

    gpio_set_level(FRIGO_SOLAR_RELAY_GPIO, relay ? 1 : 0);
    if (relay != prev)
        ESP_LOGI(TAG, "Excedente solar: frigo 12V %s (SoC=%.1f%% PV=%dW)",
                 relay ? "ON" : "OFF", soc_deci_log / 10.0f, (int)pv_w_log);

    /* Fuera del mutex: NVS puede tardar ~15 ms y aqui no estorba a nadie.
     * A10-01: retornos comprobados y commit explicito; si algo falla se avisa
     * (acotado a una vez por minuto para no inundar el log) y el marcador no
     * avanza, asi que el proximo tick lo vuelve a intentar. */
    if (guardar_sol) {
        nvs_handle_t h;
        esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_u32(h, NVS_KEY_SOL_DIA, sol_dia_a_guardar);
            if (err == ESP_OK) err = nvs_set_u32(h, NVS_KEY_SOL_MS, sol_ms_a_guardar);
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err == ESP_OK) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_sol_ms_guardado  = sol_ms_a_guardar;
            s_sol_last_save_ms = now;
            xSemaphoreGive(s_mutex);
        } else {
            /* R-03 de la verificacion del 29-nov-2026: antes, al fallar, el
             * marcador no avanzaba y este tick corre a ~1 Hz (frigo_task), asi
             * que la NVS se reintentaba CADA SEGUNDO para siempre. Se avanza el
             * marcador tambien al fallar: el reintento va al ritmo normal de
             * SOL_GUARDAR_MS (5 min) y el aviso sigue acotado a uno por minuto. */
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_sol_last_save_ms = now;
            xSemaphoreGive(s_mutex);
            static int64_t s_sol_nvs_aviso_us = 0;
            const int64_t t = esp_timer_get_time();
            if (t - s_sol_nvs_aviso_us > 60000000LL) {
                s_sol_nvs_aviso_us = t;
                ESP_LOGW(TAG, "acumulado solar del dia no persistio (%s): se reintentara "
                              "en el proximo guardado (5 min)", esp_err_to_name(err));
            }
        }
    }
}

/* ── Tarea de lectura ────────────────────────────────────────── */
static void frigo_task(void *arg)
{
    while (1) {
        if (s_hb_cb) s_hb_cb();  /* latido watchdog */
        frigo_solar_tick();

        /* Modo simulacion (banco sin sondas): manda el sim, aqui NO tocamos
         * s_state para no pisar sus valores. El watchdog ya se alimento arriba. */
        if (s_sim_mode) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }

        /* Escaneo del bus: bajo peticion, o de fondo cada 5 min.
         * Va AQUI, antes del corte por "no hay sondas": si no, cuando el bus se
         * queda vacio nunca se volveria a mirar. El periodico usa el camino
         * barato (sin recrear el bus) para no molestar a un sistema que va bien;
         * el manual usa el de recuperacion, porque el usuario acaba de tocar el
         * cableado y lo normal es que el bus este en mal estado. */
        static uint32_t ultimo_scan_ms = 0;
        uint32_t ahora_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (s_rescan_req) {
            s_rescan_req = false;
            escanear_y_aplicar(true);
            ultimo_scan_ms = ahora_ms;
        } else if (ahora_ms - ultimo_scan_ms >= 5 * 60 * 1000) {
            escanear_y_aplicar(false);
            ultimo_scan_ms = ahora_ms;
        }

        /* Si no hay sensores DS18B20, igualmente atendemos los cambios de
         * modo OFF/50/100 (que no requieren temperatura) para que la UI
         * refleje correctamente el ventilador. Solo AUTO necesita sensor.
         * Antes, el continue prematuro impedia llamar al callback y la UI
         * (incluido el indicador LED del ventilador) no se actualizaba. */
        if (s_state.n_sensors == 0) {
            if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_state.T_Aletas     = -127.0f;
                s_state.T_Congelador = -127.0f;
                s_state.T_Exterior   = -127.0f;
                uint8_t pct;
                switch (s_state.mode) {
                    case FRIGO_MODE_OFF:  pct = 0;   break;
                    case FRIGO_MODE_50:   pct = 50;  break;
                    case FRIGO_MODE_100:  pct = 100; break;
                    case FRIGO_MODE_AUTO:
                    default:              pct = 0;   break;  /* sin temp -> 0 */
                }
                if (pct != s_state.fan_percent) {
                    s_state.fan_percent = pct;
                    fan_set_percent(pct);
                    ESP_LOGI(TAG, "Fan → %d%% (mode=%d, sin DS18B20)",
                             pct, (int)s_state.mode);
                }
                xSemaphoreGive(s_mutex);
            }
            if (s_cb) s_cb(&s_state);
            vTaskDelay(pdMS_TO_TICKS(1000));  /* poll modo a 1Hz */
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(READ_INTERVAL_MS));

        float temps[FRIGO_MAX_SENSORS] = {-127.0f, -127.0f, -127.0f};

        /* Broadcast DE VERDAD: un solo reset + SKIP_ROM + 800 ms para todas las
         * sondas (ds18b20_trigger_temperature_conversion_for_all, que ya incluye
         * la espera). Antes se llamaba a ds18b20_trigger_temperature_conversion()
         * una vez por sonda, y CADA una hace su propio reset + 800 ms: con 3
         * sondas mas los 800 ms de aqui el ciclo se iba a 3-4 s, y con el bus
         * muerto a ~8,8 s contra un Task WDT de 10 s sin latido en medio
         * (auditoria del 13-nov). Los handles pueden ser NULL: el bus enumero la
         * sonda pero crear el dispositivo fallo (ver escanear_y_aplicar). */
        if (s_bus && s_state.n_sensors > 0) {
            ds18b20_trigger_temperature_conversion_for_all(s_bus);
        }
        if (s_hb_cb) s_hb_cb();   /* latido: la lectura puede tardar casi 1 s */

        for (int i = 0; i < s_state.n_sensors; i++) {
            float t = -127.0f;
            esp_err_t err = ESP_ERR_INVALID_STATE;
            if (s_devs[i]) {
                /* DOS intentos: la lectura del scratchpad son 9 bytes, repetirla
                 * cuesta microsegundos y evita perder el ciclo por un CRC suelto
                 * (la sonda de aletas "a veces fallaba", 13-nov-2026). */
                for (int intento = 0; intento < 2; intento++) {
                    err = ds18b20_get_temperature(s_devs[i], &t);
                    if (err == ESP_OK) break;
                }
            }
            if (err == ESP_OK && temp_valida(t)) {
                temps[i] = t;
                s_ultimo_bueno[i] = t;
                if (s_fallos_seguidos[i] > 0) {
                    ESP_LOGI(TAG, "sonda %d vuelve a leer bien (%.1f)", i, t);
                    s_fallos_seguidos[i] = 0;
                }
            } else {
                if (s_fallos_seguidos[i] < 255) s_fallos_seguidos[i]++;
                /* Un fallo suelto no borra la sonda: se aguanta el ultimo valor
                 * bueno unos ciclos (~3 s). Pasado ese plazo si se da por
                 * perdida, y con la de aletas el ventilador se para, que es lo
                 * seguro. */
                if (s_fallos_seguidos[i] <= SONDAS_FALLOS_TOLERADOS) {
                    temps[i] = s_ultimo_bueno[i];
                }
                int64_t ahora = esp_timer_get_time();
                if (ahora - s_ultimo_aviso_us > SONDAS_AVISO_CADA_US) {
                    s_ultimo_aviso_us = ahora;
                    char dir[24] = "?";
                    if (i < FRIGO_MAX_SENSORS) {
                        frigo_addr_to_str(&s_state.sensors[i], dir, sizeof(dir));
                    }
                    ESP_LOGW(TAG, "sonda %d (%s) no lee: %s (seguidos %u, %s)",
                             i, dir, esp_err_to_name(err), (unsigned)s_fallos_seguidos[i],
                             s_fallos_seguidos[i] <= SONDAS_FALLOS_TOLERADOS
                                 ? "aguanto el ultimo valor" : "sin dato");
                }
            }
        }

        if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            #define TEMP_INVALID(t) ((t) < -120.0f || (t) > 125.0f)
            /* Un rol sin sonda vale FRIGO_SONDA_AUSENTE (0xFF) y desbordaria
             * temps[]. -127.0f es el "sin dato" que ya usa todo el componente. */
            #define TEMP_DE(slot) \
                (s_state.assignment[(slot)] < s_state.n_sensors \
                     ? temps[s_state.assignment[(slot)]] : -127.0f)
            float ta = TEMP_DE(FRIGO_SLOT_ALETAS);
            float tc = TEMP_DE(FRIGO_SLOT_CONGELADOR);
            float te = TEMP_DE(FRIGO_SLOT_EXTERIOR);
            #undef TEMP_DE
            s_state.T_Aletas     = TEMP_INVALID(ta) ? -127.0f : ta;
            s_state.T_Congelador = TEMP_INVALID(tc) ? -127.0f : tc;
            s_state.T_Exterior   = TEMP_INVALID(te) ? -127.0f : te;

            uint8_t pct;
            switch (s_state.mode) {
                case FRIGO_MODE_OFF:  pct = 0;   break;
                case FRIGO_MODE_50:   pct = 50;  break;
                case FRIGO_MODE_100:  pct = 100; break;
                case FRIGO_MODE_AUTO:
                default:
                    /* Sin sonda de aletas no se inventa una temperatura: mismo
                     * criterio que la rama "sin DS18B20" de mas arriba, el
                     * ventilador se para. */
                    pct = (s_state.T_Aletas <= -120.0f)
                            ? 0
                            : compute_fan(s_state.T_Aletas, s_state.T_min,
                                          s_state.T_max, s_state.fan_percent);
                    break;
            }
            if (pct != s_state.fan_percent) {
                s_state.fan_percent = pct;
                fan_set_percent(pct);
                ESP_LOGI(TAG, "Fan → %d%% (mode=%d) T_Aletas=%.1f T_min=%d T_max=%d",
                         pct, (int)s_state.mode, s_state.T_Aletas,
                         s_state.T_min, s_state.T_max);
            }
            xSemaphoreGive(s_mutex);
        }

        if (s_cb) s_cb(&s_state);
    }
    vTaskDelete(NULL);
}

/* ── Escaneo del bus 1-Wire ──────────────────────────────────── */

/* Recorre el bus y deja en 'out' las direcciones encontradas. Devuelve cuantas.
 *
 * 'recuperar' controla el coste: en el escaneo periodico se intenta primero por
 * las buenas (un reset sobre el bus que ya existe). Solo si eso falla se destruye
 * y recrea el bus, porque tras un timeout el canal RX del RMT queda en
 * INVALID_STATE y los resets siguientes sobre el mismo handle NO tocan el cable
 * (son un no-op silencioso).
 *
 * El "solo si eso falla se destruye y recrea" de arriba NO se cumplia para
 * el escaneo periodico: con intentos=1 el bucle de abajo nunca llegaba a
 * intento>0, que es justo donde vive el codigo de recrear el bus (mas
 * abajo, "if (intento > 0)"). Si el bus quedaba en INVALID_STATE, el
 * escaneo de cada 5 min repetia el MISMO reset-que-no-toca-el-cable para
 * siempre -- sondas perdidas hasta que alguien tocara el cableado y pidiera
 * un rescan manual (recuperar=true). Con intentos=2 el periodico sigue
 * intentando primero por las buenas (intento=0, barato) pero AHORA si le da
 * la segunda oportunidad -- con recreacion de bus -- que el comentario ya
 * decia que deberia tener. No sube a 5 (como el manual) para no gastar de
 * mas en un camino que corre solo de fondo. Detectado por el usuario el
 * 09-sep-2026. */
static int bus_enumerar(uint64_t out[FRIGO_MAX_SENSORS], bool recuperar)
{
    int n = 0;
    const int intentos = recuperar ? 5 : 2;

    for (int intento = 0; intento < intentos && n == 0; intento++) {
        /* Latido: un escaneo con el bus muerto tarda ~6 s (5 intentos x ~1,2 s
         * medidos). El vigilante reinicia la pantalla a los 10 s sin latido, y
         * el resto del ciclo se come otros ~2,8 s: sin esto quedaba ~1 s de
         * margen. En frigo_init aun no hay latido (s_hb_cb es NULL) y no hace
         * falta, porque la tarea vigilada todavia no existe. */
        if (s_hb_cb) s_hb_cb();

        if (intento > 0) {
            if (s_bus) onewire_bus_del(s_bus);   /* puede venir NULL de un fallo previo */
            s_bus = NULL;
            vTaskDelay(pdMS_TO_TICKS(200));
            if (onewire_new_bus_rmt(&s_bus_cfg, &s_rmt_cfg, &s_bus) != ESP_OK) {
                ESP_LOGE(TAG, "intento %d: recrear bus fallo", intento);
                s_bus = NULL;
                continue;
            }
        }
        if (!s_bus) continue;

        esp_err_t rr = onewire_bus_reset(s_bus);
        if (rr != ESP_OK) {
            /* DEBUG y no INFO: esto corre cada 5 min y llenaria el log de la SD. */
            ESP_LOGD(TAG, "intento %d: reset=%s", intento, esp_err_to_name(rr));
            vTaskDelay(pdMS_TO_TICKS(150));
            continue;
        }
        onewire_device_iter_handle_t iter;
        if (onewire_new_device_iter(s_bus, &iter) != ESP_OK) continue;
        onewire_device_t dev;
        while (onewire_device_iter_get_next(iter, &dev) == ESP_OK
               && n < FRIGO_MAX_SENSORS) {
            out[n++] = dev.address;
        }
        onewire_del_device_iter(iter);
    }
    return n;
}

/* Escanea y deja el estado coherente. Llamar SOLO desde frigo_task, o desde
 * frigo_init antes de arrancarla: toca s_devs y s_state. */
static void escanear_y_aplicar(bool recuperar)
{
    /* Soltar los dispositivos ANTES de tocar el bus. Dos motivos:
     *  - ds18b20_new_device_from_enumeration reserva memoria: si solo se
     *    sobreescribian los punteros, cada escaneo (uno cada 5 min) fugaba lo
     *    reservado en el anterior.
     *  - bus_enumerar puede destruir y recrear el bus, y entonces estos handles
     *    quedarian colgando; hay que soltarlos mientras el bus sigue vivo. */
    for (int i = 0; i < FRIGO_MAX_SENSORS; i++) {
        if (s_devs[i]) {
            ds18b20_del_device(s_devs[i]);
            s_devs[i] = NULL;
        }
    }

    uint64_t hay[FRIGO_MAX_SENSORS] = {0};
    int n = bus_enumerar(hay, recuperar);

    for (int i = 0; i < n; i++) {
        onewire_device_t dev = { .bus = s_bus, .address = hay[i] };
        ds18b20_config_t ds_cfg = {};
        if (ds18b20_new_device_from_enumeration(&dev, &ds_cfg, &s_devs[i]) != ESP_OK)
            s_devs[i] = NULL;
    }

    /* Primer arranque con esta version: anclar a las direcciones la asignacion
     * por posicion que ya tuviera guardada el usuario. */
    frigo_sondas_migrar(hay, n, s_state.assignment, s_state.role_addr);

    frigo_scan_result_t r = frigo_sondas_resolver(hay, n, s_state.role_addr);

    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.n_sensors = (uint8_t)n;
    for (int i = 0; i < FRIGO_MAX_SENSORS; i++) {
        s_state.sensors[i].address = (i < n) ? hay[i] : 0;
        s_state.sensors[i].valid   = (i < n);
        s_state.assignment[i]      = r.asignacion[i];
    }
    s_state.scan_event |= frigo_sondas_evento(s_scan_flags, r.flags);
    s_scan_flags = r.flags;
    if (s_mutex) xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "%d sonda(s) en bus GPIO%d (flags=0x%02x)",
             n, FRIGO_ONEWIRE_GPIO, r.flags);
}

/* ── API pública ─────────────────────────────────────────────── */
esp_err_t frigo_init(frigo_update_cb_t cb)
{
    s_cb = cb;

    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        ESP_LOGE(TAG, "No se pudo crear mutex");
        return ESP_ERR_NO_MEM;
    }

    nvs_load();
    /* Si venia de una version con otros umbrales, se persisten los nuevos ya:
     * asi la migracion ocurre una sola vez y a partir de ahi manda lo que el
     * usuario ponga en Ajustes. */
    if (s_migrar_umbrales) { s_migrar_umbrales = false; nvs_save(); }

    /* Rele piloto del modo excedente solar: salida, apagado al arrancar. */
    gpio_config_t sol_cfg = {
        .pin_bit_mask = 1ULL << FRIGO_SOLAR_RELAY_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&sol_cfg);
    gpio_set_level(FRIGO_SOLAR_RELAY_GPIO, 0);

    ESP_RETURN_ON_ERROR(
        onewire_new_bus_rmt(&s_bus_cfg, &s_rmt_cfg, &s_bus),
        TAG, "onewire_new_bus_rmt falló");

    /* Primer escaneo por el camino de recuperacion: un DS18B20 puede no dar pulso
     * de presencia en el primer reset frio tras el power-on, y ahi hay que
     * destruir y recrear el bus entre intentos (ver bus_enumerar). */
    escanear_y_aplicar(true);

    /* NOTA: aqui habia un apaño que, ante un indice fuera de rango, reapuntaba el
     * rol a la sonda 0 EN SILENCIO -> se regulaba con la sonda equivocada sin
     * decir nada. Ya no hace falta: los roles van por direccion, y el que no tiene
     * sonda presente se queda en FRIGO_SONDA_AUSENTE. */

    fan_pwm_init();
    fan_set_percent(0);

    /* Si esto falla (sin heap para la pila de 8 KB) la tarea no arranca, y
     * antes frigo_init() devolvia ESP_OK igualmente: main.c registraba el
     * heartbeat en un vacio (nada lo iba a llamar nunca). Con la tarea
     * inexistente el watchdog no lo detecta como cuelgue (nunca late = no se
     * vigila, ver watchdog.c), pero devolver el fallo de verdad es lo
     * correcto -- que quien llama sepa que el frigo no esta operativo.
     * Detectado auditando el 07-sep-2026. */
    if (xTaskCreate(frigo_task, "frigo", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "No se pudo crear la tarea frigo");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void frigo_get_state_copy(frigo_state_t *out)
{
    if (!out) return;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        *out = s_state;
        s_last_good = s_state;
        s_last_good_valid = true;
        xSemaphoreGive(s_mutex);
    } else if (s_last_good_valid) {
        /* mutex no disponible: devolver la ultima copia consistente en vez
         * de leer s_state desprotegida (podria estar a medio escribir). */
        *out = s_last_good;
    } else {
        /* aun no hay ninguna copia consistente (arranque muy temprano) */
        *out = s_state;
    }
}

void frigo_set_heartbeat_cb(frigo_heartbeat_cb_t cb) { s_hb_cb = cb; }

void frigo_sim_inject(float t_aletas, float t_congelador,
                      float t_exterior, uint8_t fan_percent)
{
    /* Sin init no hay mutex NI estado: inyectar aqui seria tocar memoria que
     * todavia no existe (y xSemaphoreTake(NULL) es un assert, no un fallo
     * suave). Se descarta la inyeccion, igual que hacen ne185 y gps. */
    if (!s_mutex) return;
    s_sim_mode = true;   /* a partir de ahora manda el sim: frigo_task no pisa */
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_state.T_Aletas     = t_aletas;
        s_state.T_Congelador = t_congelador;
        s_state.T_Exterior   = t_exterior;
        s_state.fan_percent  = fan_percent;
        xSemaphoreGive(s_mutex);
    }
    if (s_cb) s_cb(&s_state);
}

esp_err_t frigo_set_assignment(frigo_slot_t slot, uint8_t sensor_idx)
{
    /* Sin init no hay mutex NI estado: pedirlo seria un assert, no un fallo
     * suave (mismo criterio que frigo_sim_inject). */
    if (!s_mutex) return ESP_ERR_INVALID_STATE;
    if (slot >= FRIGO_MAX_SENSORS || sensor_idx >= s_state.n_sensors)
        return ESP_ERR_INVALID_ARG;
    /* EL CERROJO SE MIRA Y SE DICE (A16/D9, 17-oct-2026). Esto devolvia
     * ESP_OK aunque xSemaphoreTake fallara: el rol no se asignaba (el ajuste se
     * perdia en silencio), el nvs_save() guardaba el estado VIEJO y quien llamaba
     * no tenia forma de enterarse. Con la UI comprobando el retorno, un OK falso
     * es justo lo que la deja mintiendo. */
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    s_state.assignment[slot] = sensor_idx;
    /* Anclar el rol a la sonda FISICA elegida: es role_addr lo que sobrevive
     * a un reescaneo, assignment se recalcula a partir de el. */
    s_state.role_addr[slot] = s_state.sensors[sensor_idx].address;
    /* El usuario acaba de decidir, asi que la situacion ya no es "hay una
     * sonda sin rol": recalcular las banderas para no volver a avisar. */
    uint64_t hay[FRIGO_MAX_SENSORS] = {0};
    for (int i = 0; i < s_state.n_sensors; i++)
        hay[i] = s_state.sensors[i].address;
    s_scan_flags = frigo_sondas_resolver(hay, s_state.n_sensors,
                                         s_state.role_addr).flags;
    xSemaphoreGive(s_mutex);
    nvs_save();
    return ESP_OK;
}

/* ASIGNAR UN ROL CON SWAP, EN UNA SOLA OPERACION (A16/D9, 17-oct-2026).
 *
 * El swap vivia en frigo_panel.c, en dos llamadas a frigo_set_assignment() y sin
 * mirar el retorno. Si el rol de destino NO tenia sonda (assignment ==
 * FRIGO_SONDA_AUSENTE, 0xFF) el primer paso pedia asignar 0xFF, que
 * frigo_set_assignment() rechaza, y el segundo dejaba los DOS ROLES apuntando a
 * la MISMA sonda: en AUTO el ventilador comparaba dos temperaturas identicas y en
 * la pantalla salian dos roles con la misma lectura, sin decirlo.
 *
 * Aqui la operacion es una sola, bajo un cerrojo y con un unico guardado en NVS,
 * y mantiene la invariante de siempre (cada sonda pertenece como mucho a un rol):
 *   - la sonda estaba en otro rol y el destino TENIA sonda -> se intercambian;
 *   - la sonda estaba en otro rol y el destino NO tenia -> la sonda se MUEVE y el
 *     otro rol se queda sin ninguna (es lo que el usuario acaba de pedir al
 *     moverla; y el proximo escaneo avisara de que hay una sonda sin rol);
 *   - nadie la tenia -> asignacion normal.
 * Lo que NO se puede es intentar asignar FRIGO_SONDA_AUSENTE a un rol: no es una
 * sonda, y por eso el "rol sin sonda" de arriba se pone aqui mismo, en el estado,
 * sin pasar por la validacion de indices. */
esp_err_t frigo_asignar_rol_con_swap(frigo_slot_t slot, uint8_t sensor_idx)
{
    if (!s_mutex) return ESP_ERR_INVALID_STATE;
    if (slot >= FRIGO_MAX_SENSORS) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    if (sensor_idx >= s_state.n_sensors) {     /* el dropdown solo ofrece validos */
        xSemaphoreGive(s_mutex);
        return ESP_ERR_INVALID_ARG;
    }

    /* Quien tiene esa sonda ahora mismo: a lo sumo uno (es la invariante). */
    int otro = -1;
    for (int s = 0; s < FRIGO_MAX_SENSORS; s++) {
        if (s == (int)slot) continue;
        if (s_state.assignment[s] == sensor_idx) { otro = s; break; }
    }
    if (otro >= 0) {
        uint8_t prev = s_state.assignment[slot];
        if (prev < s_state.n_sensors) {
            /* Swap de verdad: el otro rol hereda la sonda que tenia el destino. */
            s_state.assignment[otro] = prev;
            s_state.role_addr[otro]  = s_state.sensors[prev].address;
        } else {
            /* El destino no tenia sonda: es un MOVER, el otro rol se queda sin
             * ninguna. role_addr = 0 es "rol sin asignar" para el resolutor, asi
             * que un reescaneo lo respeta (no se la reasigna por posicion). */
            s_state.assignment[otro] = FRIGO_SONDA_AUSENTE;
            s_state.role_addr[otro]  = 0;
        }
    }
    s_state.assignment[slot] = sensor_idx;
    s_state.role_addr[slot]  = s_state.sensors[sensor_idx].address;

    /* Las banderas, como en frigo_set_assignment(): el usuario acaba de decidir
     * y no se le vuelve a avisar de lo mismo. */
    uint64_t hay[FRIGO_MAX_SENSORS] = {0};
    for (int i = 0; i < s_state.n_sensors; i++)
        hay[i] = s_state.sensors[i].address;
    s_scan_flags = frigo_sondas_resolver(hay, s_state.n_sensors,
                                         s_state.role_addr).flags;
    xSemaphoreGive(s_mutex);
    nvs_save();
    return ESP_OK;
}

void frigo_set_mode(frigo_mode_t m)
{
    if (m > FRIGO_MODE_100) return;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
    s_state.mode = m;
    xSemaphoreGive(s_mutex);
    /* No persistir: por decision de diseno cada reset arranca en AUTO. */
}

esp_err_t frigo_set_thresholds(uint8_t t_min, uint8_t t_max)
{
    if (t_min < 30 || t_max > 60 || t_min >= t_max) return ESP_ERR_INVALID_ARG;
    if (t_min % 5 != 0 || t_max % 5 != 0)           return ESP_ERR_INVALID_ARG;
    /* Si no se consigue el cerrojo NO se toca nada y se dice: antes se devolvia
     * ESP_OK igual y ademas se persistia el valor viejo (auditoria 13-nov). Mismo
     * patron que frigo_set_assignment y frigo_solar_set_enabled. */
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;
    s_state.T_min = t_min;
    s_state.T_max = t_max;
    xSemaphoreGive(s_mutex);
    nvs_save();
    return ESP_OK;
}

esp_err_t frigo_set_fan_min(uint8_t pct)
{
    if (pct > 60)      return ESP_ERR_INVALID_ARG;   /* techo de cordura */
    if (pct % 5 != 0)  return ESP_ERR_INVALID_ARG;   /* pasos de 5 como los umbrales */
    /* Igual que los umbrales: sin cerrojo no se toca nada, se dice, y no se
     * persiste un valor que no se ha aplicado (auditoria 13-nov). */
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;
    s_state.fan_min_pct = pct;
    xSemaphoreGive(s_mutex);
    nvs_save();
    return ESP_OK;
}

void frigo_addr_to_str(const frigo_sensor_addr_t *sensor, char *buf, size_t len)
{
    uint64_t a = sensor->address;
    snprintf(buf, len, "%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X",
             (uint8_t)(a>>56), (uint8_t)(a>>48), (uint8_t)(a>>40), (uint8_t)(a>>32),
             (uint8_t)(a>>24), (uint8_t)(a>>16), (uint8_t)(a>>8),  (uint8_t)(a));
}

void frigo_solar_feed(uint16_t soc_deci, uint16_t pv_w, bool shore, bool fresh)
{
    if (!s_mutex) return;
    /* Sin SoC no se puede decidir si sobra energia: el rele se queda APAGADO.
     * Antes un SoC "sin dato" (102.3 % de mentira) cumplia el "SoC alto" que
     * exige la activacion y habria dado 12 V al frigo con la bateria a saber
     * como. Falla del lado seguro: no activar. Visto en el banco el
     * 24-sep-2026. */
    if (soc_deci > 1000) {
        fresh   = false;
        soc_deci = 0;
    }
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
    s_sol_soc_deci = soc_deci;
    s_sol_pv_w     = pv_w;
    s_sol_shore    = shore;
    s_sol_fresh    = fresh;
    s_sol_feed_ms  = (uint32_t)(esp_timer_get_time() / 1000);
    xSemaphoreGive(s_mutex);
}

esp_err_t frigo_solar_set_enabled(bool on)
{
    /* Un segundo de plazo y no 100 ms: si el cerrojo esta cogido por una
     * escritura en NVS o por el escaneo del bus, el interruptor se quedaba
     * movido en pantalla y el modo sin cambiar (o al reves), y el fallo era
     * silencioso porque el que llama no mira el resultado. */
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    s_sol_en = on;
    xSemaphoreGive(s_mutex);
    nvs_save();
    return ESP_OK;
}

esp_err_t frigo_solar_set_soc_on(uint8_t pct)
{
    if (pct < 80)  pct = 80;
    if (pct > 100) pct = 100;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;
    s_sol_on_pct = pct;
    if (s_sol_off_pct > (uint8_t)(pct - 5)) s_sol_off_pct = pct - 5;  /* mantener histeresis */
    xSemaphoreGive(s_mutex);
    nvs_save();
    return ESP_OK;
}

esp_err_t frigo_solar_set_soc_off(uint8_t pct)
{
    if (pct < 50) pct = 50;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (pct > (uint8_t)(s_sol_on_pct - 5)) pct = s_sol_on_pct - 5;
    s_sol_off_pct = pct;
    xSemaphoreGive(s_mutex);
    nvs_save();
    return ESP_OK;
}

bool frigo_solar_get_enabled(void)
{
    if (!s_mutex) return false;
    /* SIN MUTEX SE DEVUELVE EL ULTIMO VALOR BUENO (4-nov-2026). Antes devolvia
     * false, y eso mentia: si el cerrojo estaba cogido (una escritura en NVS, el
     * escaneo del bus), la pantalla contestaba "modo apagado" aunque estuviera
     * encendido. Se vio en el banco: interruptor apagado y debajo "ALIMENTANDO
     * POR SOLAR" en verde, con las aspas del ventilador en verde. El usuario lo
     * canto y tenia razon. get_active() ya lo hacia asi. */
    static bool s_last_en = false;
    bool v = s_last_en;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        v = s_sol_en;
        s_last_en = v;
        xSemaphoreGive(s_mutex);
    }
    return v;
}

uint8_t frigo_solar_get_soc_on(void)
{
    if (!s_mutex) return 95;
    /* ULTIMO VALOR BUENO, no el de fabrica: si el cerrojo esta ocupado no se
     * puede devolver 95, porque un export de la configuracion guardaria 95/80
     * en el fichero y al restaurarlo se perderia el ajuste del usuario
     * (auditoria del 19-nov-2026). */
    static uint8_t s_last_on = 95;
    uint8_t v = s_last_on;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        v = s_sol_on_pct;
        s_last_on = v;
        xSemaphoreGive(s_mutex);
    }
    return v;
}

uint8_t frigo_solar_get_soc_off(void)
{
    if (!s_mutex) return 80;
    static uint8_t s_last_off = 80;
    uint8_t v = s_last_off;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        v = s_sol_off_pct;
        s_last_off = v;
        xSemaphoreGive(s_mutex);
    }
    return v;
}

/* Estado CRUDO del rele del excedente: cerrado o abierto, sin el AND con el
 * interruptor. Existe para que la pantalla no mienta cuando la salida se fuerza
 * desde /control?dev=sol&mode=on (prueba): antes decia "Modo solar desactivado"
 * con el rele cerrado (auditoria del 19-nov-2026). */
bool frigo_solar_get_rele(void)
{
    if (!s_mutex) return false;
    /* ULTIMO VALOR BUENO (mismo patron que get_active/get_enabled, 4-nov-2026):
     * si el cerrojo esta ocupado no se puede inventar un "rele abierto", porque
     * la pantalla pasaria de verde a ambar y volveria (parpadeo) y diria "en
     * espera" mientras esta alimentando. */
    static bool s_last_rele = false;
    bool v = s_last_rele;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        v = s_sol_sm.active;
        s_last_rele = v;
        xSemaphoreGive(s_mutex);
    }
    return v;
}

bool frigo_solar_get_active(void)
{
    if (!s_mutex) return false;
    static bool s_last_active = false;
    bool v = false;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        /* ACTIVO = LA MAQUINA Y EL INTERRUPTOR (08-nov-2026). La maquina solo
         * apaga `active` en su siguiente vuelta (1-3 s, y mas si el bus esta
         * escaneando), asi que al quitar el interruptor la pantalla seguia
         * enseñando las aspas VERDES y "ALIMENTANDO POR SOLAR" un rato -- y si
         * la tarea estaba atascada, mucho mas. El usuario lo volvio a ver hoy:
         * "el ventilador en verde sin estar el switch activo". Con el AND, en
         * cuanto el interruptor esta fuera, esto es false SIEMPRE. */
        v = s_sol_sm.active && s_sol_en;
        s_last_active = v;                  /* ultimo valor bueno */
        xSemaphoreGive(s_mutex);
    } else {
        v = s_last_active;                  /* sin mutex: no inventar un "off" */
    }
    /* En modo simulacion manda lo que diga el sim: asi las capturas de pantalla
     * salen con el aviso de excedente sin tener que esperar a que haya sol. */
    if (s_sim_mode && s_sim_solar && s_sol_en) return true;   /* coherente con el interruptor */
    return v;
}

/* Segundos acumulados hoy con el frigo alimentado por excedente solar. */
uint32_t frigo_solar_get_seg_hoy(void)
{
    if (s_sim_mode && s_sim_solar) return (uint32_t)s_sim_solar_min * 60u;
    if (!s_mutex) return 0;
    static uint32_t s_last_seg = 0;
    uint32_t v = 0;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        v = s_sol_ms_hoy / 1000u;
        s_last_seg = v;                     /* ultimo valor bueno */
        xSemaphoreGive(s_mutex);
    } else {
        v = s_last_seg;                     /* sin mutex: no devolver un 0 falso */
    }
    return v;
}

/* Solo para el simulador de capturas (ver sim_overview.c). NO cierra el rele:
 * cambia unicamente lo que devuelven los dos getters de arriba. */
void frigo_sim_solar(bool activo, uint16_t minutos_hoy)
{
    s_sim_solar     = activo;
    s_sim_solar_min = minutos_hoy;
}

/* ── Escaneo bajo peticion ───────────────────────────────────── */

void frigo_request_rescan(void)
{
    /* Solo una bandera: el escaneo real lo hace frigo_task. Tocar el bus 1-Wire
     * desde el hilo de la UI se pisaria con la lectura de temperaturas. */
    s_rescan_req = true;
}

void frigo_ack_scan_event(void)
{
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_state.scan_event = 0;
        xSemaphoreGive(s_mutex);
    }
}
