/*
 * esp_bsp.c — BSP para Guition JC1060P470C_I
 *             ESP32-P4 · MIPI-DSI 2 lanes · JD9165BA · GT911
 *
 * PORT desde victronsolardisplayesp-multi-device
 *   Original: ESP32-S3 / QSPI / AXS15231B / 320×480
 *   Nuevo:    ESP32-P4 / MIPI-DSI / JD9165BA / 1024×600
 *
 * Secuencia de init del panel: tomada literalmente del fichero oficial
 *   MTK_JD9165BA_HKC7.0_IPS(QD070AS01-1)_1024x600_MIPI_2lane.dtsi
 *
 * Todo lo demás (ui.c, victron_ble, config_server…) no cambia.
 */

#include <string.h>
#include <math.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_memory_utils.h"  /* donde cae el buffer de dibujo */
#include "esp_ldo_regulator.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_mipi_dsi.h"
#include "hal/mipi_dsi_hal.h"
#include "hal/mipi_dsi_host_ll.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "perf.h"

/* Copia LOCAL del layout privado de esp_lcd_dsi_bus_t (esp-idf 5.5.5,
 * components/esp_lcd/dsi/mipi_dsi_priv.h). La necesitamos para acceder al
 * mipi_dsi_hal_context_t y deshabilitar el cmd_ack del DBI IO — IDF activa
 * cmd_ack=true por defecto y el panel JD9165 no responde con BTA, lo que
 * llena el FIFO TX tras 17 comandos y cuelga el host. Si esta struct
 * cambia en una versión futura del IDF, hay que sincronizar este typedef. */
typedef struct {
    int bus_id;
    mipi_dsi_hal_context_t hal;
    /* el resto no nos importa */
} bsp_priv_dsi_bus_t;

/* Si el offset de .hal cambia entre versiones de IDF, el cast en
 * (bsp_priv_dsi_bus_t *)mipi_dsi_bus accedería a basura y rompería el
 * workaround del BTA silenciosamente. Estos asserts FALLAN EN COMPILACIÓN
 * si el layout no coincide con lo confirmado en IDF 5.5.5. Si fallan al
 * upgradear IDF: regenera la struct mirando esp_lcd/dsi/mipi_dsi_priv.h. */
_Static_assert(offsetof(bsp_priv_dsi_bus_t, bus_id) == 0,
               "bsp_priv_dsi_bus_t: bus_id debe estar al offset 0");
_Static_assert(offsetof(bsp_priv_dsi_bus_t, hal) == sizeof(int),
               "bsp_priv_dsi_bus_t: hal sigue inmediatamente a bus_id");

/* Controlador JD9165BA */
#include "esp_lcd_jd9165.h"

/* Touch GT911 */
#include "esp_lcd_touch_gt911.h"

#include "esp_bsp.h"
#include "display.h"


/* Init sequence exacta del Demo Guition JC1060P470C_I (panel original). */
#if !CONFIG_JOINT_PANEL_LCD_V2
static const jd9165_lcd_init_cmd_t s_lcd_init_cmds_v1[] = {
    {0x30, (uint8_t[]){0x00}, 1, 0},
    {0xF7, (uint8_t[]){0x49,0x61,0x02,0x00}, 4, 0},
    {0x30, (uint8_t[]){0x01}, 1, 0},
    {0x04, (uint8_t[]){0x0C}, 1, 0},
    {0x05, (uint8_t[]){0x00}, 1, 0},
    {0x06, (uint8_t[]){0x00}, 1, 0},
    {0x0B, (uint8_t[]){0x11}, 1, 0},
    {0x17, (uint8_t[]){0x00}, 1, 0},
    {0x20, (uint8_t[]){0x04}, 1, 0},
    {0x1F, (uint8_t[]){0x05}, 1, 0},
    {0x23, (uint8_t[]){0x00}, 1, 0},
    {0x25, (uint8_t[]){0x19}, 1, 0},
    {0x28, (uint8_t[]){0x18}, 1, 0},
    {0x29, (uint8_t[]){0x04}, 1, 0},
    {0x2A, (uint8_t[]){0x01}, 1, 0},
    {0x2B, (uint8_t[]){0x04}, 1, 0},
    {0x2C, (uint8_t[]){0x01}, 1, 0},
    {0x30, (uint8_t[]){0x02}, 1, 0},
    {0x01, (uint8_t[]){0x22}, 1, 0},
    {0x03, (uint8_t[]){0x12}, 1, 0},
    {0x04, (uint8_t[]){0x00}, 1, 0},
    {0x05, (uint8_t[]){0x64}, 1, 0},
    {0x0A, (uint8_t[]){0x08}, 1, 0},
    {0x0B, (uint8_t[]){0x0A,0x1A,0x0B,0x0D,0x0D,0x11,0x10,0x06,0x08,0x1F,0x1D}, 11, 0},
    {0x0C, (uint8_t[]){0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D}, 11, 0},
    {0x0D, (uint8_t[]){0x16,0x1B,0x0B,0x0D,0x0D,0x11,0x10,0x07,0x09,0x1E,0x1C}, 11, 0},
    {0x0E, (uint8_t[]){0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D}, 11, 0},
    {0x0F, (uint8_t[]){0x16,0x1B,0x0D,0x0B,0x0D,0x11,0x10,0x1C,0x1E,0x09,0x07}, 11, 0},
    {0x10, (uint8_t[]){0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D}, 11, 0},
    {0x11, (uint8_t[]){0x0A,0x1A,0x0D,0x0B,0x0D,0x11,0x10,0x1D,0x1F,0x08,0x06}, 11, 0},
    {0x12, (uint8_t[]){0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D}, 11, 0},
    {0x14, (uint8_t[]){0x00,0x00,0x11,0x11}, 4, 0},
    {0x18, (uint8_t[]){0x99}, 1, 0},
    {0x30, (uint8_t[]){0x06}, 1, 0},
    {0x12, (uint8_t[]){0x36,0x2C,0x2E,0x3C,0x38,0x35,0x35,0x32,0x2E,0x1D,0x2B,0x21,0x16,0x29}, 14, 0},
    {0x13, (uint8_t[]){0x36,0x2C,0x2E,0x3C,0x38,0x35,0x35,0x32,0x2E,0x1D,0x2B,0x21,0x16,0x29}, 14, 0},
    {0x30, (uint8_t[]){0x0A}, 1, 0},
    {0x02, (uint8_t[]){0x4F}, 1, 0},
    {0x0B, (uint8_t[]){0x40}, 1, 0},
    {0x12, (uint8_t[]){0x3E}, 1, 0},
    {0x13, (uint8_t[]){0x78}, 1, 0},
    {0x30, (uint8_t[]){0x0D}, 1, 0},
    {0x0D, (uint8_t[]){0x04}, 1, 0},
    {0x10, (uint8_t[]){0x0C}, 1, 0},
    {0x11, (uint8_t[]){0x0C}, 1, 0},
    {0x12, (uint8_t[]){0x0C}, 1, 0},
    {0x13, (uint8_t[]){0x0C}, 1, 0},
    {0x30, (uint8_t[]){0x00}, 1, 0},
    {0x11, (uint8_t[]){0x00}, 1, 120},
    {0x29, (uint8_t[]){0x00}, 1, 20},
};
#endif

#if CONFIG_JOINT_PANEL_LCD_V2
/* Panel V2 (lote JC1060P470 de 2026): misma controladora JD9165BA, otro
 * panel de 7". Secuencia y timings tomados de Guition
 * JC1060P470C_I_W_Y_New_Panel (2026-07-13), via esp_lcd_jd9165 del PR 18695
 * de ESPHome. Con la secuencia del panel original las columnas salen como
 * bandas verticales. El NOP con delay replica el delay(120) previo de la
 * secuencia de referencia; el reset por software de panel_jd9165_reset ya
 * espera otros 120 ms. */
static const jd9165_lcd_init_cmd_t s_lcd_init_cmds_v2[] = {
    {0x00, NULL, 0, 120},
    {0x30, (uint8_t[]){0x00}, 1, 0},
    {0xF7, (uint8_t[]){0x49,0x61,0x02,0x00}, 4, 0},
    {0x30, (uint8_t[]){0x01}, 1, 0},
    {0x04, (uint8_t[]){0x0C}, 1, 0},
    {0x05, (uint8_t[]){0x08}, 1, 0},
    {0x0B, (uint8_t[]){0x11}, 1, 0},
    {0x20, (uint8_t[]){0x04}, 1, 0},
    {0x1F, (uint8_t[]){0x05}, 1, 0},
    {0x23, (uint8_t[]){0x38}, 1, 0},
    {0x28, (uint8_t[]){0x18}, 1, 0},
    {0x29, (uint8_t[]){0x29}, 1, 0},
    {0x2A, (uint8_t[]){0x01}, 1, 0},
    {0x2B, (uint8_t[]){0x29}, 1, 0},
    {0x2C, (uint8_t[]){0x01}, 1, 0},
    {0x30, (uint8_t[]){0x02}, 1, 0},
    {0x00, (uint8_t[]){0x05}, 1, 0},
    {0x01, (uint8_t[]){0x22}, 1, 0},
    {0x02, (uint8_t[]){0x08}, 1, 0},
    {0x03, (uint8_t[]){0x12}, 1, 0},
    {0x04, (uint8_t[]){0x16}, 1, 0},
    {0x05, (uint8_t[]){0x64}, 1, 0},
    {0x06, (uint8_t[]){0x00}, 1, 0},
    {0x07, (uint8_t[]){0x00}, 1, 0},
    {0x08, (uint8_t[]){0x78}, 1, 0},
    {0x09, (uint8_t[]){0x00}, 1, 0},
    {0x0A, (uint8_t[]){0x04}, 1, 0},
    {0x0B, (uint8_t[]){0x16,0x17,0x0B,0x0D,0x0D,0x0D,0x11,0x10,0x07,0x07,0x09}, 11, 0},
    {0x0C, (uint8_t[]){0x09,0x1E,0x1E,0x1C,0x1C,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D}, 11, 0},
    {0x0D, (uint8_t[]){0x0A,0x05,0x0B,0x0D,0x0D,0x0D,0x11,0x10,0x06,0x06,0x08}, 11, 0},
    {0x0E, (uint8_t[]){0x08,0x1F,0x1F,0x1D,0x1D,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D}, 11, 0},
    {0x0F, (uint8_t[]){0x0A,0x05,0x0D,0x0B,0x0D,0x0D,0x11,0x10,0x1D,0x1D,0x1F}, 11, 0},
    {0x10, (uint8_t[]){0x1F,0x08,0x08,0x06,0x06,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D}, 11, 0},
    {0x11, (uint8_t[]){0x16,0x17,0x0D,0x0B,0x0D,0x0D,0x11,0x10,0x1C,0x1C,0x1E}, 11, 0},
    {0x12, (uint8_t[]){0x1E,0x09,0x09,0x07,0x07,0x0D,0x0D,0x0D,0x0D,0x0D,0x0D}, 11, 0},
    {0x13, (uint8_t[]){0x00,0x00,0x00,0x00}, 4, 0},
    {0x14, (uint8_t[]){0x00,0x00,0x41,0x41}, 4, 0},
    {0x15, (uint8_t[]){0x00,0x00,0x00,0x00}, 4, 0},
    {0x17, (uint8_t[]){0x00}, 1, 0},
    {0x18, (uint8_t[]){0x85}, 1, 0},
    {0x19, (uint8_t[]){0x06,0x09}, 2, 0},
    {0x1A, (uint8_t[]){0x05,0x08}, 2, 0},
    {0x1B, (uint8_t[]){0x0A,0x04}, 2, 0},
    {0x26, (uint8_t[]){0x00}, 1, 0},
    {0x27, (uint8_t[]){0x00}, 1, 0},
    {0x30, (uint8_t[]){0x06}, 1, 0},
    {0x12, (uint8_t[]){0x3F,0x25,0x27,0x35,0x1D,0x1B,0x1B,0x1A,0x18,0x0A,0x2A,0x21,0x19,0x30}, 14, 0},
    {0x13, (uint8_t[]){0x3F,0x26,0x27,0x35,0x1E,0x1C,0x1C,0x1A,0x18,0x0B,0x2A,0x21,0x19,0x30}, 14, 0},
    {0x30, (uint8_t[]){0x0A}, 1, 0},
    {0x02, (uint8_t[]){0x4F}, 1, 0},
    {0x0B, (uint8_t[]){0x40}, 1, 0},
    {0x30, (uint8_t[]){0x0D}, 1, 0},
    {0x0D, (uint8_t[]){0x04}, 1, 0},
    {0x10, (uint8_t[]){0x05}, 1, 0},
    {0x11, (uint8_t[]){0x0C}, 1, 0},
    {0x12, (uint8_t[]){0x05}, 1, 0},
    {0x13, (uint8_t[]){0x0C}, 1, 0},
    {0x30, (uint8_t[]){0x00}, 1, 0},
    {0x11, NULL, 0, 120},
    {0x29, NULL, 0, 20},
};
#define BSP_LCD_INIT_CMDS s_lcd_init_cmds_v2
#else
#define BSP_LCD_INIT_CMDS s_lcd_init_cmds_v1
#endif


static const char *TAG = "bsp_jc1060";

/* ─────────────────────────────────────────────────────────────────────────────
 * Secuencia de inicialización JD9165BA
 * Fuente: MTK_JD9165BA_HKC7.0_IPS(QD070AS01-1)_1024x600_MIPI_2lane.dtsi
 * (se omiten las entradas REGFLAG_DELAY y REGFLAG_END_OF_TABLE, que el
 *  driver de IDF maneja mediante el campo delay_ms de jd9165_lcd_init_cmd_t)
 * ───────────────────────────────────────────────────────────────────────────*/

/* ── Estado interno ───────────────────────────────────────────────────────── */
static bool                      s_i2c_init      = false;
static i2c_master_bus_handle_t   s_i2c_handle    = NULL;
static bsp_lcd_handles_t         s_lcd_handles   = {0};
static esp_ldo_channel_handle_t  s_dsi_ldo       = NULL;
static esp_lcd_touch_handle_t    s_touch         = NULL;
static esp_lcd_panel_io_handle_t s_tp_io         = NULL;

#if LVGL_VERSION_MAJOR >= 9
static lv_display_t *s_disp      = NULL;
#else
static lv_disp_t    *s_disp      = NULL;
#endif
static lv_indev_t   *s_disp_indev = NULL;

/* ════════════════════════════════════════════════════════════════════════════
 * I2C
 * ════════════════════════════════════════════════════════════════════════════*/

esp_err_t bsp_i2c_init(void)
{
    if (s_i2c_init) return ESP_OK;

    const i2c_master_bus_config_t cfg = {
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .sda_io_num        = BSP_I2C_SDA,
        .scl_io_num        = BSP_I2C_SCL,
        .i2c_port          = BSP_I2C_NUM,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &s_i2c_handle),
                        TAG, "i2c_new_master_bus");
    s_i2c_init = true;
    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_get_handle(void) { return s_i2c_handle; }

/* ════════════════════════════════════════════════════════════════════════════
 * Backlight — LEDC PWM
 * ════════════════════════════════════════════════════════════════════════════*/

esp_err_t bsp_display_brightness_init(void)
{
    const ledc_timer_config_t tmr = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num       = BSP_LEDC_TIMER_NUM,
        .freq_hz         = 5000,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t ch = {
        .gpio_num   = BSP_LCD_BACKLIGHT,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = BSP_LEDC_CHANNEL_NUM,
        .intr_type  = LEDC_INTR_DISABLE,
        .timer_sel  = BSP_LEDC_TIMER_NUM,
        .duty       = 0,
        .hpoint     = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&tmr),  TAG, "ledc_timer");
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ch), TAG, "ledc_channel");
    return ESP_OK;
}

/* Ultimo brillo pedido, en %: la OTA apaga la pantalla mientras graba flash y
 * luego tiene que devolverla al brillo que tuviera el usuario. */
static int s_brillo_pct = 0;

esp_err_t bsp_display_brightness_set(int pct)
{
    if (pct > 100) pct = 100;
    if (pct <   0) pct =   0;
    s_brillo_pct = pct;
    ESP_LOGI(TAG, "Backlight %d%%", pct);
    /* Correccion gamma (~2.2): el ojo percibe el brillo de forma logaritmica,
     * no lineal. Sin esto el tramo 5-50% se siente "todo apagado" y 50-100%
     * apenas cambia. pct=0 y pct=100 siguen mapeando a duty 0 y 1023. */
    uint32_t duty = (uint32_t)(1023.0f * powf((float)pct / 100.0f, 2.2f) + 0.5f);
    ESP_RETURN_ON_ERROR(ledc_set_duty(LEDC_LOW_SPEED_MODE, BSP_LEDC_CHANNEL_NUM, duty),
                        TAG, "ledc_set_duty");
    ESP_RETURN_ON_ERROR(ledc_update_duty(LEDC_LOW_SPEED_MODE, BSP_LEDC_CHANNEL_NUM),
                        TAG, "ledc_update_duty");
    return ESP_OK;
}

/* Ultimo brillo pedido (%). El duty real lleva correccion gamma, asi que no se
 * puede sacar de ledc_get_duty(). */
int bsp_display_brightness_get(void)
{
    return s_brillo_pct;
}

/* ════════════════════════════════════════════════════════════════════════════
 * LDO interno para el PHY MIPI-DSI (ESP32-P4 específico)
 * ════════════════════════════════════════════════════════════════════════════*/

static esp_err_t bsp_enable_dsi_phy_power(void)
{
#if BSP_MIPI_DSI_PHY_PWR_LDO_CHAN > 0
    const esp_ldo_channel_config_t ldo = {
        .chan_id    = BSP_MIPI_DSI_PHY_PWR_LDO_CHAN,
        .voltage_mv = BSP_MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo, &s_dsi_ldo),
                        TAG, "ldo_acquire DSI PHY");
    ESP_LOGI(TAG, "MIPI DSI PHY powered (LDO ch%d @ %d mV)",
             BSP_MIPI_DSI_PHY_PWR_LDO_CHAN, BSP_MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV);
    /* Esperar a que el LDO se estabilice antes de inicializar el PHY DSI */
    vTaskDelay(pdMS_TO_TICKS(10));
#endif
    return ESP_OK;
}

/* ════════════════════════════════════════════════════════════════════════════
 * Panel MIPI-DSI + JD9165BA
 * ════════════════════════════════════════════════════════════════════════════*/

esp_err_t bsp_display_new_with_handles(const bsp_display_config_t *config,
                                       bsp_lcd_handles_t          *ret_handles)
{
    esp_err_t ret = ESP_OK;

    ESP_RETURN_ON_ERROR(bsp_display_brightness_init(), TAG, "brightness_init");
    /* Alimentacion del PHY del MIPI-DSI (LDO interno). El comentario decia
     * "Test backlight al 100%" y ahi no se toca el backlight: lo puso la
     * auditoria del 13-nov. El brillo lo fija main.c con bsp_display_brightness_set. */
    ESP_RETURN_ON_ERROR(bsp_enable_dsi_phy_power(),    TAG, "dsi_phy_power");

    /* ── 1. Bus MIPI-DSI ─────────────────────────────────────────────────── */
    ESP_LOGI(TAG, "Init MIPI-DSI bus (%d lanes @ %u Mbps/lane)",
             BSP_LCD_MIPI_DSI_LANE_NUM, BSP_LCD_MIPI_DSI_LANE_BITRATE_MBPS);

    const esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id             = 0,
        .num_data_lanes     = BSP_LCD_MIPI_DSI_LANE_NUM,
        /* 0 = que el driver elija el reloj según la revisión:
         * rev<3.0 -> PLL_F20M; rev>=3.0 -> XTAL. Pasar el macro legacy
         * MIPI_DSI_PHY_CLK_SRC_DEFAULT en una P4 rev3 provoca abort() en
         * _mipi_dsi_ll_set_phy_pllref_clock_source (no admite PLL_F20M). */
        .phy_clk_src        = 0,
        .lane_bit_rate_mbps = BSP_LCD_MIPI_DSI_LANE_BITRATE_MBPS,
    };
    esp_lcd_dsi_bus_handle_t mipi_dsi_bus;
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &mipi_dsi_bus),
                        TAG, "esp_lcd_new_dsi_bus");

    /* ── 2. IO DBI (canal de comandos/parámetros) ────────────────────────── */
    /* Init a NULL antes de cualquier `goto err`: si el io_dbi de abajo falla,
     * el salto se lleva por delante la inicializacion de disp_panel y la ruta
     * de error usaria punteros basura. */
    esp_lcd_panel_io_handle_t io         = NULL;
    esp_lcd_panel_handle_t    disp_panel = NULL;
    const esp_lcd_dbi_io_config_t dbi_cfg = {
        .virtual_channel = 0,
        .lcd_cmd_bits    = 8,
        .lcd_param_bits  = 8,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_dbi(mipi_dsi_bus, &dbi_cfg, &io),
                      err, TAG, "esp_lcd_new_panel_io_dbi");

    /* WORKAROUND BTA hang en panel JD9165.
     *
     * esp_lcd_new_panel_io_dbi() activa cmd_ack=true por defecto: cada cmd
     * que mandamos al panel espera Bus Turn Around (ACK) del display. Si el
     * panel no soporta/responde BTA, los comandos se acumulan en el TX FIFO
     * (capacidad ~17) y el cmd 18 hace busy-wait sin timeout en
     * mipi_dsi_host_ll_gen_is_cmd_fifo_full -> WDT IDLE0 a los 5 s. Lo
     * deshabilitamos accediendo al hal por la copia local de la struct
     * privada del bus DSI (ver typedef arriba). */
    {
        bsp_priv_dsi_bus_t *priv = (bsp_priv_dsi_bus_t *)mipi_dsi_bus;
        mipi_dsi_host_ll_enable_cmd_ack(priv->hal.host, false);
        ESP_LOGI(TAG, "DBI cmd_ack disabled (workaround JD9165 sin BTA)");
    }

    /* ── 3. Configuración DPI (timing de vídeo) ──────────────────────────── */
    /*
     * Timings en display.h (los que se pasan abajo). Panel original:
     *   hsync_pulse=24  hbp=160  hfp=160
     *   vsync_pulse=10  vbp=21   vfp=12
     *   dotclk=51 MHz
     * OJO con el panel original: con 52 MHz se quedaba 5 s colgado en el init.
     * Panel V2 (CONFIG_JOINT_PANEL_LCD_V2), lote 2026:
     *   hsync_pulse=24  hbp=136  hfp=160
     *   vsync_pulse=2   vbp=21   vfp=12
     *   dotclk=52 MHz
     * Con los timings/init del panel original, el V2 muestra bandas verticales.
     */
    esp_lcd_dpi_panel_config_t dpi_cfg = {
        .dpi_clk_src        = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = BSP_LCD_MIPI_DPI_CLK_MHZ,
        .virtual_channel    = 0,
        .pixel_format       = LCD_COLOR_PIXEL_FORMAT_RGB565,
        .num_fbs            = BSP_LCD_DPI_BUFFER_NUMS,
        .video_timing = {
            .h_size            = BSP_LCD_H_RES,
            .v_size            = BSP_LCD_V_RES,
            .hsync_pulse_width = BSP_LCD_MIPI_HSYNC_PULSE_WIDTH,
            .hsync_back_porch  = BSP_LCD_MIPI_HSYNC_BACK_PORCH,
            .hsync_front_porch = BSP_LCD_MIPI_HSYNC_FRONT_PORCH,
            .vsync_pulse_width = BSP_LCD_MIPI_VSYNC_PULSE_WIDTH,
            .vsync_back_porch  = BSP_LCD_MIPI_VSYNC_BACK_PORCH,
            .vsync_front_porch = BSP_LCD_MIPI_VSYNC_FRONT_PORCH,
        },
        .flags.use_dma2d = true,
    };

    /* ── 4. Panel JD9165BA ───────────────────────────────────────────────── */
#if CONFIG_JOINT_PANEL_LCD_V2
    ESP_LOGI(TAG, "Install JD9165BA panel V2 (%dx%d @ %d MHz, hbp=%d, vsync=%d)",
             BSP_LCD_H_RES, BSP_LCD_V_RES, BSP_LCD_MIPI_DPI_CLK_MHZ,
             BSP_LCD_MIPI_HSYNC_BACK_PORCH, BSP_LCD_MIPI_VSYNC_PULSE_WIDTH);
#else
    ESP_LOGI(TAG, "Install JD9165BA panel original (%dx%d @ %d MHz, hbp=%d, vsync=%d)",
             BSP_LCD_H_RES, BSP_LCD_V_RES, BSP_LCD_MIPI_DPI_CLK_MHZ,
             BSP_LCD_MIPI_HSYNC_BACK_PORCH, BSP_LCD_MIPI_VSYNC_PULSE_WIDTH);
#endif

    jd9165_vendor_config_t vendor_cfg = {
        .init_cmds      = BSP_LCD_INIT_CMDS,
        .init_cmds_size = sizeof(BSP_LCD_INIT_CMDS) / sizeof(jd9165_lcd_init_cmd_t),
        .mipi_config = {
            .dsi_bus    = mipi_dsi_bus,
            .dpi_config = &dpi_cfg,
        },
    };
    const esp_lcd_panel_dev_config_t panel_dev_cfg = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order  = BSP_LCD_COLOR_SPACE,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
        .vendor_config  = &vendor_cfg,
    };

    /* Enviar init sequence ANTES del DPI panel (bus en modo LP/comando) */
    

    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_jd9165(io, &panel_dev_cfg, &disp_panel),
                      err, TAG, "esp_lcd_new_panel_jd9165");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_reset(disp_panel), err, TAG, "Panel reset");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_init(disp_panel),  err, TAG, "Panel init");

    /* ── 5. Devolver handles ─────────────────────────────────────────────── */
    ret_handles->mipi_dsi_bus = mipi_dsi_bus;
    ret_handles->io           = io;
    ret_handles->panel        = disp_panel;
    s_lcd_handles             = *ret_handles;

    ESP_LOGI(TAG, "Display OK");
    return ret;

err:
    if (disp_panel)   esp_lcd_panel_del(disp_panel);
    if (io)           esp_lcd_panel_io_del(io);
    if (mipi_dsi_bus) esp_lcd_del_dsi_bus(mipi_dsi_bus);
    return ret;
}

/* ════════════════════════════════════════════════════════════════════════════
 * Touch — GT911 (I2C)
 * ════════════════════════════════════════════════════════════════════════════*/

static esp_err_t bsp_touch_new(void)
{
    /* EL BUS I2C YA NO SE CREA AQUI (auditoria del 29-nov-2026, H-47 resto):
     * bsp_i2c_init() iba al principio de esta funcion, o sea que el bus entero
     * (RTC, audio, camara) dependia del camino del tactil: si el display o el
     * tactil fallaban, se perdia el bus de paso. Lo inicializa main.c junto al
     * display (init_display_ui), antes de llamar a bsp_display_start_with_
     * config(), con su mismo esp_restart si falla. Aqui solo se usa el handle. */

    /* El driver GT911 solo hace la seleccion de direccion I2C (INT bajo
     * durante el reset -> 0x5D) si recibe driver_data. Antes no se pasaba, asi
     * que usaba la direccion por defecto sin pulsar RST/INT: tras un reinicio
     * por WDT el chip podia quedar en 0x14 y el tactil no arrancaba hasta
     * apagar y encender. Con esto se le da siempre un reset limpio. */
    static esp_lcd_touch_io_gt911_config_t s_gt911_cfg = {
        .dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS,
    };
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max        = BSP_LCD_H_RES,
        .y_max        = BSP_LCD_V_RES,
        .rst_gpio_num = BSP_LCD_TOUCH_RST,
        .int_gpio_num = BSP_LCD_TOUCH_INT,
        .levels = { .reset = 0, .interrupt = 0 },
        .flags  = { .swap_xy = 0, .mirror_x = 0, .mirror_y = 0 },
        .driver_data = &s_gt911_cfg,
    };
    esp_lcd_panel_io_i2c_config_t tp_io_cfg =
        ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    /* Sin plazo finito (0 = esperar siempre), un SDA atascado en el bus tras
     * un reinicio deja colgada la tarea main y salta el Task WDT a los 10 s.
     * 100 ms es de sobra para una lectura de 3 bytes a 100 kHz. */
    tp_io_cfg.transaction_timeout_ms = 100;

    for (int intento = 0; intento < 3; intento++) {
        if (intento > 0) {
            ESP_LOGW(TAG, "touch: reintento %d; reseteo el bus I2C", intento + 1);
            i2c_master_bus_reset(s_i2c_handle);
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        esp_err_t err = esp_lcd_new_panel_io_i2c(s_i2c_handle, &tp_io_cfg, &s_tp_io);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "touch IO i2c: %s", esp_err_to_name(err));
            s_tp_io = NULL;
            continue;
        }
        s_touch = NULL;
        err = esp_lcd_touch_new_i2c_gt911(s_tp_io, &tp_cfg, &s_touch);
        if (err == ESP_OK) return ESP_OK;
        ESP_LOGW(TAG, "gt911 init: %s (intento %d)", esp_err_to_name(err), intento + 1);
        esp_lcd_panel_io_del(s_tp_io);
        s_tp_io = NULL;
    }
    return ESP_FAIL;
}

/* ════════════════════════════════════════════════════════════════════════════
 * LVGL — pantalla DSI + touch
 * ════════════════════════════════════════════════════════════════════════════*/

#if LVGL_VERSION_MAJOR >= 9
static lv_display_t *bsp_display_lcd_init(const bsp_display_cfg_t *cfg)
#else
static lv_disp_t    *bsp_display_lcd_init(const bsp_display_cfg_t *cfg)
#endif
{
    assert(cfg != NULL);

    bsp_lcd_handles_t lcd = {0};
    if (bsp_display_new_with_handles(NULL, &lcd) != ESP_OK) return NULL;

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle      = lcd.io,
        .panel_handle   = lcd.panel,
        .control_handle = NULL,
        /* Buffer parcial (no pantalla completa): acota el tamano de cada
         * esp_cache_msync en el flush DSI, para no bloquear interrupciones
         * el tiempo suficiente como para disparar el INT WDT (avoid_tearing
         * ya esta desactivado, BSP_LCD_DPI_BUFFER_NUMS=1). cfg->buffer_size
         * se IGNORA a proposito -- ver el comentario junto al campo en
         * esp_bsp.h. */
        .buffer_size    = BSP_LCD_DRAW_BUFF_SIZE,
        .double_buffer  = cfg->double_buffer,
        .hres           = BSP_LCD_H_RES,
        .vres           = BSP_LCD_V_RES,
        .monochrome     = false,
        /* El panel es landscape nativo (1024x600), sin rotacion HW.
         * cfg->rotate se IGNORA a proposito: solo existe por compatibilidad
         * de API (ver esp_bsp.h), main.c lo calcula pero nunca ha tenido
         * efecto. NO "arreglar" esto poniendo aqui cfg->rotate sin mas:
         * el tactil GT911 reporta coordenadas en la orientacion NATIVA del
         * panel (1024x600 apaisado), y hoy el framebuffer coincide con esa
         * orientacion -> el mapeo es 1:1 y funciona porque no hay rotacion
         * de verdad. Si algun dia se activa (aqui o via cfg->flags.sw_rotate,
         * que ese SI se aplica, ver mas abajo), el contenido giraria pero
         * el dedo seguiria en el espacio del panel: input desalineado (tocar
         * arriba = actuar abajo). El transform del touch (swap x/y + mirror,
         * en el driver GT911) tiene que implementarse A LA VEZ que la
         * rotacion, no como cambio suelto, y probarse en placa. Confirmado
         * por el usuario el 09-sep-2026 (auditoria de capa media, punto 40). */
        .rotation = { .swap_xy = false, .mirror_x = false, .mirror_y = false },
#if LVGL_VERSION_MAJOR >= 9
        .color_format = LV_COLOR_FORMAT_RGB565,
#endif
        .flags = {
            .buff_dma    = cfg->flags.buff_dma,
            .buff_spiram = cfg->flags.buff_spiram,
#if LVGL_VERSION_MAJOR >= 9
            .swap_bytes  = false,   /* BSP_LCD_BIGENDIAN = 0 */
#endif
            .sw_rotate   = cfg->flags.sw_rotate,
        },
    };

    const lvgl_port_display_dsi_cfg_t dsi_cfg = {
        .flags.avoid_tearing = (BSP_LCD_DPI_BUFFER_NUMS > 1),
    };

#if LVGL_VERSION_MAJOR >= 9
    lv_display_t *disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
#else
    lv_disp_t *disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
    /* El asignador decide con MALLOC_CAP_DEFAULT si el buffer cae en interna o
     * en PSRAM (no se le fija .buff_dma/.buff_spiram a proposito hasta medir).
     * La auditoria de LVGL del 12-dic-2026 pedia saber DONDE cae: se canta una
     * vez aqui, con tamano y si es DMA-capaz. Ver tambien display.h. */
    if (disp && disp->driver && disp->driver->draw_buf && disp->driver->draw_buf->buf1) {
        const void *p = disp->driver->draw_buf->buf1;
        const char *donde = esp_ptr_internal(p) ? "RAM interna"
                          : esp_ptr_external_ram(p) ? "PSRAM" : "desconocida";
        /* En P4 el DMA2D del panel puede leer PSRAM (SOC_PSRAM_DMA_CAPABLE y
         * esp_lvgl_port lo permiten), asi que "sin MALLOC_CAP_DMA" no es un
         * problema: lo medido el 14-dic es que cae en PSRAM y los flush van a
         * ~484 us de media. */
        ESP_LOGI(TAG, "buffer de dibujo LVGL: %u px = %u B en %s%s",
                 (unsigned)disp->driver->draw_buf->size,
                 (unsigned)(disp->driver->draw_buf->size * sizeof(lv_color_t)),
                 donde,
                 esp_ptr_dma_capable(p) ? " (con MALLOC_CAP_DMA)"
                                        : " (sin MALLOC_CAP_DMA; el DMA2D del P4 lee PSRAM)");
    }
#endif
    return disp;
}

#if LVGL_VERSION_MAJOR >= 9
static lv_indev_t *bsp_display_indev_init(lv_display_t *disp)
#else
static lv_indev_t *bsp_display_indev_init(lv_disp_t *disp)
#endif
{
    if (bsp_touch_new() != ESP_OK) {
        ESP_LOGW(TAG, "Touch init failed — sin input device");
        return NULL;
    }
    const lvgl_port_touch_cfg_t tcfg = { .disp = disp, .handle = s_touch };
    return lvgl_port_add_touch(&tcfg);
}

/* ════════════════════════════════════════════════════════════════════════════
 * API pública
 * ════════════════════════════════════════════════════════════════════════════*/

#if LVGL_VERSION_MAJOR >= 9
lv_display_t *bsp_display_start_with_config(const bsp_display_cfg_t *cfg)
#else
lv_disp_t    *bsp_display_start_with_config(const bsp_display_cfg_t *cfg)
#endif
{
    assert(cfg != NULL);

    if (lvgl_port_init(&cfg->lvgl_port_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "lvgl_port_init failed");
        return NULL;
    }

    s_disp = bsp_display_lcd_init(cfg);
    if (!s_disp) { ESP_LOGE(TAG, "LCD init failed"); return NULL; }

    /* Cronometro del volcado de LVGL (09-nov-2026): se envuelve el flush_cb del
     * puerto para saber cuanto cuesta pintar cada bloque. Solo mide; el
     * original se llama igual. Se ve en /api/perf y en el log cada 10 min. */
    perf_envuelve_flush(s_disp);

    s_disp_indev = bsp_display_indev_init(s_disp);

    return s_disp;
}

lv_indev_t *bsp_display_get_input_dev(void) { return s_disp_indev; }
bool         bsp_display_lock(uint32_t ms)   { return lvgl_port_lock(ms); }
void         bsp_display_unlock(void)        { lvgl_port_unlock(); }

