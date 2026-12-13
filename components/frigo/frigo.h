#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "frigo_sondas.h"

/* GPIOs físicamente accesibles vía el header JP1 (2x13 / 2.54 mm) del módulo
 * Guition JC1060P470C_I. Antes estaban en 26 y 21, que NO están enrutados al
 * conector — sólo eran selecciones sobre el papel. */
#define FRIGO_ONEWIRE_GPIO    4    /* JP1 pin 13 — DS18B20 1-Wire (pullup 4.7 kΩ a 3.3 V) */
#define FRIGO_FAN_GPIO        5    /* JP1 pin 15 — PWM ventilador (LEDC) */
/* Ataque del ventilador en la PCB NUEVA (12-nov-2026): el GPIO5 va DIRECTO a
 * la puerta del IRLR7843 a traves de R3 (100 ohmios), con R4 (10k) de
 * pull-down, D2 de rueda libre y C2 100 uF. **Ya NO hay PC817**: el
 * optoacoplador era el cuello de botella (conmutaba en microsegundos y a duty
 * bajo ni llegaba a conmutar), y era lo que impedia subir de 18 kHz.
 *
 * Con ataque directo el limite pasa a ser el LEDC (10 bits, 80 MHz de APB: da
 * hasta ~78 kHz) y el propio MOSFET, que conmuta en nanosegundos. Asi que:
 *   - 18 kHz funcionaba y sigue valiendo;
 *   - 25 kHz es mejor: por encima de 20 kHz no lo oye NADIE (los oidos jovenes
 *     llegan a ~19-20 kHz) y es la frecuencia tipica de los ventiladores.
 * No bajar a frecuencias audibles (1-5 kHz): se oye el zumbido.
 *
 * Ojo al probarlo en el frigo de verdad: (1) que arranca desde parado (hay
 * kickstart del 100 % durante 700 ms y suelo de duty del 30 %) y (2) que el
 * MOSFET no calienta. Si arranca peor, volver a 18000. */
#define FRIGO_FAN_FREQ_HZ  25000
#define FRIGO_FAN_MIN_DUTY_PCT 30  /* suelo: con PWM sobre alimentacion (MOSFET), por debajo el fan no gira. 0=apagado */
/* La rampa del ventilador (componentes/frigo/frigo.c) arranca DESDE EL SUELO y
 * sube de 0 a 100 % en 5 s; ya no hay pulso de arranque al 100 %: el primer paso
 * va al minimo util (FRIGO_FAN_MIN_DUTY_PCT) porque por debajo el motor no gira,
 * y de ahi sube 1 % cada 50 ms. Al parar, la misma rampa. */
#define FRIGO_MAX_SENSORS     3

/* Dos cabeceras declaran el mismo tope por separado (frigo_sondas.h no puede
 * incluir frigo.h: tiene que compilar en el PC sin ESP-IDF). Que no se separen. */
_Static_assert(FRIGO_SONDAS_MAX == FRIGO_MAX_SENSORS,
               "FRIGO_SONDAS_MAX y FRIGO_MAX_SENSORS deben coincidir");

/* ── Modo "aprovechar excedente solar" (rele 12V del frigo) ──────
 * GPIO1 (JP1, liberado del PZEM). Rele piloto que inyecta 13V a la bobina del
 * rele tocho que hoy activa el D+ en marcha. Nivel alto = rele energizado. */
#define FRIGO_SOLAR_RELAY_GPIO   1

typedef enum {
    FRIGO_SLOT_ALETAS     = 0,
    FRIGO_SLOT_CONGELADOR = 1,
    FRIGO_SLOT_EXTERIOR   = 2,
} frigo_slot_t;

/* Modo de funcionamiento del ventilador.
 * AUTO: pct se calcula segun T_Aletas y los thresholds T_min/T_max.
 * OFF/MODE_50/MODE_100: pct fijo, los thresholds se ignoran.
 * No persiste en NVS: cada reset arranca en AUTO. */
typedef enum {
    FRIGO_MODE_AUTO = 0,
    FRIGO_MODE_OFF  = 1,
    FRIGO_MODE_50   = 2,
    FRIGO_MODE_100  = 3,
} frigo_mode_t;

typedef struct {
    uint64_t address;
    bool     valid;
} frigo_sensor_addr_t;

typedef struct {
    float   T_Aletas;
    float   T_Congelador;
    float   T_Exterior;
    uint8_t fan_percent;
    uint8_t T_min;
    uint8_t T_max;
    uint8_t fan_min_pct;   /* suelo PWM ajustable: % minimo al que el fan gira. 0=sin suelo */
    uint8_t n_sensors;
    frigo_sensor_addr_t sensors[FRIGO_MAX_SENSORS];
    /* Rol -> indice en sensors[], o FRIGO_SONDA_AUSENTE si esa sonda no responde
     * ahora mismo. Campo DERIVADO: se recalcula en cada escaneo a partir de
     * role_addr. Los lectores deben comprobar `< n_sensors` antes de indexar. */
    uint8_t assignment[FRIGO_MAX_SENSORS];
    /* Direccion ROM de la sonda de cada rol (0 = rol sin asignar). Es lo que
     * ancla cada rol a una sonda fisica concreta. Persiste en NVS. */
    uint64_t role_addr[FRIGO_MAX_SENSORS];
    /* Banderas FRIGO_SCAN_* que acaban de activarse y que el usuario aun no ha
     * visto. La UI las lee, ensenia el aviso y llama a frigo_ack_scan_event(). */
    uint8_t scan_event;
    frigo_mode_t mode;
} frigo_state_t;

typedef void (*frigo_update_cb_t)(const frigo_state_t *state);

esp_err_t frigo_init(frigo_update_cb_t cb);

/* Copia atomica del estado bajo mutex. Sustituye al antiguo frigo_get_state()
 * que devolvia un puntero al estado interno: los lectores (UI, udp_tx) podian
 * leer campos a medio actualizar por frigo_task/sim (datos rasgados entre
 * campos). Copiar bajo lock garantiza una foto coherente. */
void frigo_get_state_copy(frigo_state_t *out);

/* Hook de "estoy vivo": frigo_task lo invoca en cada iteracion de su bucle.
 * Permite a la app vigilar la tarea (watchdog) sin que el componente frigo
 * dependa de modulos de la app. NULL = sin vigilancia. */
typedef void (*frigo_heartbeat_cb_t)(void);
void frigo_set_heartbeat_cb(frigo_heartbeat_cb_t cb);

/* Inyeccion para modo simulacion: sobreescribe temperaturas y % fan. */
void frigo_sim_inject(float t_aletas, float t_congelador,
                      float t_exterior, uint8_t fan_percent);
/* Inyeccion para modo simulacion: hace que el excedente solar se reporte como
 * activo (con esos minutos de hoy inventados) para que salga en las capturas de
 * pantalla. NO cierra el rele del frigo. Solo lo llama sim_overview.c. */
void frigo_sim_solar(bool activo, uint16_t minutos_hoy);
/* Asigna una sonda a un rol MANTENIENDO la invariante "cada sonda, como mucho en
 * un rol" (A16/D9, 17-oct-2026).
 *
 * Si la sonda ya estaba en OTRO rol, los dos se intercambian; y si el rol de
 * destino NO tenia sonda (FRIGO_SONDA_AUSENTE, que es el caso que rompia el swap
 * que vivia en frigo_panel.c), la sonda se MUEVE y el otro rol se queda sin
 * ninguna. Antes, en ese caso, el primer paso del swap pedia asignar 0xFF -- que
 * la API de asignacion de entonces rechazaba -- y los dos roles acababan
 * apuntando a la MISMA
 * sonda: en AUTO el ventilador comparaba dos temperaturas identicas.
 *
 * Todo va bajo un solo cerrojo y un solo guardado en NVS, asi que no hay un
 * estado intermedio visible para la tarea del frigo ni para la UI. Devuelve
 * ESP_ERR_INVALID_ARG si la sonda no existe y ESP_ERR_TIMEOUT si el cerrojo no
 * llego: ahora SI hay que mirar el retorno. */
esp_err_t frigo_asignar_rol_con_swap(frigo_slot_t slot, uint8_t sensor_idx);
/* Umbrales de T_Aletas para el ventilador en AUTO. Rango 30..60 en pasos de 5,
 * con t_min < t_max. Por debajo de t_min el ventilador esta parado, por encima
 * de t_max va al 100 %, y entre medias interpola. */
esp_err_t frigo_set_thresholds(uint8_t t_min, uint8_t t_max);
/* Ajusta el suelo PWM (% minimo al que el ventilador gira). Se persiste en NVS.
 * Rango util 0..60 en pasos de 5; 0 = sin suelo (aplica el % calculado tal cual). */
esp_err_t frigo_set_fan_min(uint8_t pct);
void frigo_set_mode(frigo_mode_t m);

/* ── Termostato del frigo (nivel 0..4) ─────────────────────────────────────
 * El termostato del frigo es mecanico y sus 4 LEDs NO llegan a la P4: no hay
 * ninguna senal suya. Este nivel se apunta A MANO (desde la app) para poder
 * relacionar el consumo de gas y la temperatura del congelador con el ajuste.
 * Se guarda en la NVS y se escribe en cada muestra del CSV del frigo.
 * FRIGO_TERMO_SIN_DATO (0xFF) = todavia no se ha puesto; el CSV escribe -1. */
#define FRIGO_TERMO_MAX        4
#define FRIGO_TERMO_SIN_DATO   0xFF
uint8_t   frigo_termo_get(void);
/* Solo 0..FRIGO_TERMO_MAX. Guarda en NVS y devuelve ESP_ERR_INVALID_ARG si no. */
esp_err_t frigo_termo_set(uint8_t nivel);

/* Pide un escaneo del bus 1-Wire. Solo levanta una bandera: el escaneo real lo
 * hace frigo_task, que es la unica que puede tocar el bus sin pisar la lectura
 * de temperaturas. Se puede llamar desde la UI sin riesgo. */
void frigo_request_rescan(void);

/* La UI confirma que ya ha enseniado el aviso: baja scan_event. */
void frigo_ack_scan_event(void);
void frigo_addr_to_str(const frigo_sensor_addr_t *addr, char *buf, size_t len);

/* main empuja telemetria Victron + NE185 (~1 Hz). shore = hay 230V.
 * fresh = false si falta dato reciente de cualquiera de los dos buses. */
void frigo_solar_feed(uint16_t soc_deci, uint16_t pv_w, bool shore, bool fresh);

/* Config del modo (persiste en NVS namespace "frigo"). */
esp_err_t frigo_solar_set_enabled(bool on);
esp_err_t frigo_solar_set_soc_on(uint8_t pct);   /* clamp 80..100 */
esp_err_t frigo_solar_set_soc_off(uint8_t pct);  /* clamp 50..(soc_on-5) */
bool     frigo_solar_get_enabled(void);
uint8_t  frigo_solar_get_soc_on(void);
uint8_t  frigo_solar_get_soc_off(void);
/* Estado ON real (rele activado por excedente). Para el indicador principal. */
bool     frigo_solar_get_active(void);
/* Rele CRUDO (cerrado = true), sin el AND con el interruptor. */
bool     frigo_solar_get_rele(void);
/* Prueba de la salida: -1 = automatico, 0 = forzado apagado, 1 = forzado
 * encendido. Caduca a los 10 min. Sirve para comprobar el rele/salida sin sol. */
void     frigo_solar_forzar(int modo);
int      frigo_solar_get_forzado(void);
/* Segundos que el frigo lleva hoy alimentado por excedente solar (acumula
 * mientras el rele esta cerrado; se pone a cero al cambiar de dia). */
uint32_t frigo_solar_get_seg_hoy(void);
