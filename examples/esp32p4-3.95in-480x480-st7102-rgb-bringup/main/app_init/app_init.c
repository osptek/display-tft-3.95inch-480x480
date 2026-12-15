#include "esp_log.h"
#include "esp_ldo_regulator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_io_i2c.h"
#include "esp_lcd_panel_io_additions.h"
#include "esp_lcd_touch_st7123.h"
#include "esp_lcd_st7102.h"
#include "lvgl_port.h"
#include "project_config.h"
#include "app_init.h"

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//////////////////// P4mini 点屏转接板引脚（3.95" 480x480 RGB ST7102）///////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
#define EXAMPLE_LCD_H_RES (480)
#define EXAMPLE_LCD_V_RES (480)
#define EXAMPLE_LCD_PCLK_HZ PROJECT_LCD_PCLK_HZ
#define EXAMPLE_LCD_BIT_PER_PIXEL (PROJECT_LCD_PANEL_BPP)
#define EXAMPLE_RGB_DATA_WIDTH (16)
#define EXAMPLE_RGB_BOUNCE_BUFFER_SIZE (EXAMPLE_LCD_H_RES * PROJECT_LCD_RGB_BOUNCE_BUFFER_HEIGHT)


/* ===== 方案 1：ESP32P4 点屏板（docs/ESP32P4点屏板3.95寸480x480_RGB.pdf）===== */

/* 3-wire SPI（RS=GPIO52 为 4-wire 的 D/C，本驱动不用）；CS=GPIO49，板上 R14 10K 下拉 */
#define EXAMPLE_LCD_IO_SPI_SDA (GPIO_NUM_51)   /* LCD-MOSI */
#define EXAMPLE_LCD_IO_SPI_SCL (GPIO_NUM_50)   /* LCD-SCL  */
#define EXAMPLE_LCD_IO_SPI_CS_STUB (GPIO_NUM_49) /* LCD-CS */

#define EXAMPLE_LCD_IO_RGB_DISP (-1)
#define EXAMPLE_LCD_IO_RGB_VSYNC (GPIO_NUM_46) /* LCD-VSYNC */
#define EXAMPLE_LCD_IO_RGB_HSYNC (GPIO_NUM_38) /* LCD-HSYNC */
#define EXAMPLE_LCD_IO_RGB_DE    (GPIO_NUM_47) /* LCD-DE    */
#define EXAMPLE_LCD_IO_RGB_PCLK  (GPIO_NUM_48) /* LCD-PCLK  */

#define EXAMPLE_LCD_IO_RGB_DATA0  (GPIO_NUM_37)  /* DB0 */
#define EXAMPLE_LCD_IO_RGB_DATA1  (GPIO_NUM_36)  /* DB1 */
#define EXAMPLE_LCD_IO_RGB_DATA2  (GPIO_NUM_35)  /* DB2 */
#define EXAMPLE_LCD_IO_RGB_DATA3  (GPIO_NUM_34)  /* DB3 */
#define EXAMPLE_LCD_IO_RGB_DATA4  (GPIO_NUM_33)  /* DB4 */
#define EXAMPLE_LCD_IO_RGB_DATA5  (GPIO_NUM_32)  /* DB5 */
#define EXAMPLE_LCD_IO_RGB_DATA6  (GPIO_NUM_31)  /* DB6 */
#define EXAMPLE_LCD_IO_RGB_DATA7  (GPIO_NUM_30)  /* DB7 */
#define EXAMPLE_LCD_IO_RGB_DATA8  (GPIO_NUM_29)  /* DB8 */
#define EXAMPLE_LCD_IO_RGB_DATA9  (GPIO_NUM_28)  /* DB9 */
#define EXAMPLE_LCD_IO_RGB_DATA10 (GPIO_NUM_27)  /* DB10 */
#define EXAMPLE_LCD_IO_RGB_DATA11 (GPIO_NUM_26)  /* DB11 */
#define EXAMPLE_LCD_IO_RGB_DATA12 (GPIO_NUM_1)   /* DB12 */
#define EXAMPLE_LCD_IO_RGB_DATA13 (GPIO_NUM_2)   /* DB13 */
#define EXAMPLE_LCD_IO_RGB_DATA14 (GPIO_NUM_3)   /* DB14 */
#define EXAMPLE_LCD_IO_RGB_DATA15 (GPIO_NUM_4)   /* DB15 */
#define EXAMPLE_LCD_IO_RGB_DATA16 (GPIO_NUM_5)   /* DB16 */
#define EXAMPLE_LCD_IO_RGB_DATA17 (GPIO_NUM_6)   /* DB17 */

#define EXAMPLE_LCD_IO_RST (GPIO_NUM_53)       /* LCD-RST */
/* 背光升压 U1(SY7200) EN，R8 10K 下拉，高电平点亮 */
#define EXAMPLE_PIN_NUM_BK_LIGHT (GPIO_NUM_0)

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//////////////////// 触摸：TP-INT=IO7, TP-SDA=IO8, TP-SCL=IO9, TP-RST=IO10 //////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
#define EXAMPLE_PIN_NUM_I2C_SCL (GPIO_NUM_9)
#define EXAMPLE_PIN_NUM_I2C_SDA (GPIO_NUM_8)
#define EXAMPLE_PIN_NUM_TOUCH_RST (GPIO_NUM_10)
#define EXAMPLE_PIN_NUM_TOUCH_INT (-1)         /* INT=IO7 已接出，当前轮询模式不用 */


#define EXAMPLE_LCD_BK_LIGHT_ON_LEVEL PROJECT_LCD_BK_LIGHT_ON_LEVEL
#define EXAMPLE_LCD_BK_LIGHT_OFF_LEVEL (!EXAMPLE_LCD_BK_LIGHT_ON_LEVEL)
#define EXAMPLE_I2C_PORT (I2C_NUM_0)

static const char *TAG = "app_init";
static i2c_master_bus_handle_t s_i2c_bus = NULL;

static void app_lcd_bk_light_set(bool on)
{
    const int level = on ? EXAMPLE_LCD_BK_LIGHT_ON_LEVEL : EXAMPLE_LCD_BK_LIGHT_OFF_LEVEL;
    ESP_ERROR_CHECK(gpio_set_level(EXAMPLE_PIN_NUM_BK_LIGHT, level));
}

typedef struct {
    int chan_id;
    int voltage_mv;
    const char *name;
} app_ldo_chan_desc_t;

/* VO1/VO2 启动阶段可能已由 IDF 申请，同电压再次 acquire 仅增加引用计数 */
static void app_enable_all_ldo_channels(void)
{
    static const app_ldo_chan_desc_t channels[] = {
        {1, PROJECT_LDO_VO1_VOLTAGE_MV, "VO1/VDDO_FLASH"},
        {2, PROJECT_LDO_VO2_VOLTAGE_MV, "VO2/VDDO_PSRAM"},
        /* VO3 在 P4 参考设计里常接 VDD_MIPI_DPHY（绝对最大 2.75V），RGB 屏用不到，不要开到 3.3V */
        {4, PROJECT_LDO_VO4_VOLTAGE_MV, "VO4/VDDO_4"},
    };

    for (int i = 0; i < (int)(sizeof(channels) / sizeof(channels[0])); i++) {
        esp_ldo_channel_handle_t handle = NULL;
        const esp_ldo_channel_config_t cfg = {
            .chan_id = channels[i].chan_id,
            .voltage_mv = channels[i].voltage_mv,
        };
        ESP_ERROR_CHECK(esp_ldo_acquire_channel(&cfg, &handle));
        ESP_LOGI(TAG, "LDO %s enabled %dmV (chan_id=%d)", channels[i].name, channels[i].voltage_mv,
                 channels[i].chan_id);
    }
}

static void init_touch_i2c_bus(void)
{
    ESP_LOGI(TAG, "I2C for touch (SCL=IO%d, SDA=IO%d)", EXAMPLE_PIN_NUM_I2C_SCL, EXAMPLE_PIN_NUM_I2C_SDA);
    const i2c_master_bus_config_t bus_config = {
        .i2c_port = EXAMPLE_I2C_PORT,
        .sda_io_num = EXAMPLE_PIN_NUM_I2C_SDA,
        .scl_io_num = EXAMPLE_PIN_NUM_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &s_i2c_bus));
    vTaskDelay(pdMS_TO_TICKS(10));
}

/* ST7102 是 TDDI：触摸 RST 须在 LCD 初始化前保持释放（高），不要再脉冲复位 */
static void touch_hw_reset_release(void)
{
#if EXAMPLE_PIN_NUM_TOUCH_RST >= 0
    const gpio_config_t rst_cfg = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = 1ULL << EXAMPLE_PIN_NUM_TOUCH_RST,
    };
    ESP_ERROR_CHECK(gpio_config(&rst_cfg));
    ESP_ERROR_CHECK(gpio_set_level(EXAMPLE_PIN_NUM_TOUCH_RST, 1));
#endif
}

/* 屏厂 RGB 初始化：docs/ST7102_BOE_480480_60hz_0109_tp 3ms_GX RGB 20250414.txt */
static const st7102_lcd_init_cmd_t lcd_init_cmds[] = {
    {0x10, NULL, 0, 0},
    {0x28, NULL, 0, 0},
    {0x99, (uint8_t[]){0x71, 0x02, 0xa2}, 3, 0},
    {0x99, (uint8_t[]){0x71, 0x02, 0xa3}, 3, 0},
    {0x99, (uint8_t[]){0x71, 0x02, 0xa4}, 3, 0},
    {0xB0, (uint8_t[]){0x22, 0x61, 0x1E, 0x61, 0x2F, 0x39, 0x39}, 7, 0},
    {0xB7, (uint8_t[]){0x46, 0x46}, 2, 0},
    {0xBF, (uint8_t[]){0x50, 0x50}, 2, 0},
    {0xD7, (uint8_t[]){0x00, 0x10, 0x8C, 0x08, 0xF0, 0xF0}, 6, 0},
    {0xA3, (uint8_t[]){0x40, 0x03, 0x80, 0x00, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00,
                        0x1E, 0x01, 0x00, 0x12, 0x00, 0x45, 0x05, 0x00, 0x00, 0x00,
                        0x00, 0x1E, 0x01, 0x00, 0x12, 0x20, 0x52, 0x00, 0x05, 0x00,
                        0x00, 0xFF}, 32, 0},
    {0xA6, (uint8_t[]){0x08, 0x00, 0x24, 0x55, 0x35, 0x00, 0x76, 0x40, 0x4E, 0x4E,
                        0x00, 0x24, 0x55, 0x00, 0x00, 0x40, 0x40, 0x4E, 0x4E, 0x02,
                        0xAC, 0x51, 0x00, 0xCC, 0x40, 0x40, 0x4E, 0x4E, 0x00, 0xAC,
                        0x11, 0x00, 0x00, 0x40, 0x40, 0x4E, 0x4E, 0x00, 0x00, 0x06,
                        0x00, 0x00, 0x00, 0x00}, 44, 0},
    {0xA7, (uint8_t[]){0x19, 0x19, 0x00, 0x64, 0x40, 0x07, 0x16, 0x40, 0x00, 0x44,
                        0x43, 0x4E, 0x4E, 0x00, 0x64, 0x40, 0x25, 0x34, 0x00, 0x00,
                        0x42, 0x41, 0x4E, 0x4E, 0x00, 0x64, 0x40, 0x4B, 0x5A, 0x00,
                        0x00, 0x42, 0x41, 0x4E, 0x4E, 0x00, 0x24, 0x40, 0x69, 0x78,
                        0x00, 0x00, 0x40, 0x40, 0x4E, 0x4E, 0x00, 0x44}, 48, 0},
    {0xAC, (uint8_t[]){0x00, 0x1C, 0x04, 0x1A, 0x19, 0x1B, 0x1B, 0x18, 0x06, 0x13,
                        0x19, 0x11, 0x1B, 0x08, 0x18, 0x0A, 0x01, 0x1C, 0x04, 0x1A,
                        0x19, 0x1B, 0x1B, 0x18, 0x06, 0x12, 0x19, 0x10, 0x1B, 0x09,
                        0x18, 0x0B, 0xBF, 0xAA, 0xBF, 0xAA, 0x00}, 37, 0},
    {0xAD, (uint8_t[]){0xCC, 0x40, 0x46, 0x11, 0x04, 0x6F, 0x6F}, 7, 0},
    {0xE8, (uint8_t[]){0x30, 0x07, 0x05, 0x6A, 0x6A, 0x9C, 0x00, 0xE2, 0x04, 0x00,
                        0x00, 0x00, 0x00, 0xEF}, 14, 0},
    {0x75, (uint8_t[]){0x03, 0x04}, 2, 0},
    {0xE7, (uint8_t[]){0x8B, 0x3C, 0x00, 0x0C, 0xF0, 0x5D, 0x00, 0x5D, 0x00, 0x5D,
                        0x00, 0x5D, 0x00, 0xFF, 0x00, 0x08, 0x7B, 0x00, 0x00, 0xC8,
                        0x6A, 0x5A, 0x08, 0x1A, 0x3C, 0x00, 0xA1, 0x01, 0x8C, 0x01,
                        0x7F, 0xF0, 0x22}, 33, 0},
    {0xE9, (uint8_t[]){0x3C, 0x7F, 0x08, 0x10, 0x1A, 0x7A, 0x22, 0x1A, 0x33}, 9, 0},
    {0xC8, (uint8_t[]){0x00, 0x00, 0x15, 0x26, 0x44, 0x00, 0x78, 0x03, 0xBE, 0x06,
                        0x11, 0x1C, 0x09, 0x8A, 0x03, 0x21, 0xD4, 0x01, 0x11, 0x0F,
                        0x22, 0x4A, 0x0F, 0x8F, 0x0A, 0x32, 0xF0, 0x0A, 0x41, 0x0D,
                        0xF3, 0x80, 0x0D, 0xAE, 0xC5, 0x03, 0xC4}, 37, 0},
    {0xC9, (uint8_t[]){0x00, 0x00, 0x15, 0x26, 0x44, 0x00, 0x78, 0x03, 0xBE, 0x06,
                        0x11, 0x1C, 0x09, 0x8A, 0x03, 0x21, 0xD4, 0x01, 0x11, 0x0F,
                        0x22, 0x4A, 0x0F, 0x8F, 0x0A, 0x32, 0xF0, 0x0A, 0x41, 0x0D,
                        0xF3, 0x80, 0x0D, 0xAE, 0xC5, 0x03, 0xC4}, 37, 0},
    {0x62, (uint8_t[]){0x00}, 1, 0},
    {0x11, (uint8_t[]){0x00}, 1, 120},
    {0x29, (uint8_t[]){0x00}, 1, 20},
    {0x36, (uint8_t[]){0x00}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
};

static void hold_unused_rgb_db_pins(void)
{
    /* 该模组按每组 DB[4] 为最低位试配；RGB565 的红蓝各少一位。 */
    const gpio_config_t cfg = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << EXAMPLE_LCD_IO_RGB_DATA4) | (1ULL << EXAMPLE_LCD_IO_RGB_DATA16),
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    ESP_ERROR_CHECK(gpio_set_level(EXAMPLE_LCD_IO_RGB_DATA4, 0));
    ESP_ERROR_CHECK(gpio_set_level(EXAMPLE_LCD_IO_RGB_DATA16, 0));
    ESP_LOGI(TAG, "Hold unused DB4=IO%d, DB16=IO%d low",
             EXAMPLE_LCD_IO_RGB_DATA4, EXAMPLE_LCD_IO_RGB_DATA16);
}

void app_init(void)
{
    touch_hw_reset_release();
    if (EXAMPLE_PIN_NUM_BK_LIGHT >= 0) {
        const gpio_config_t bk_gpio_config = {
            .mode = GPIO_MODE_OUTPUT,
            .pin_bit_mask = 1ULL << EXAMPLE_PIN_NUM_BK_LIGHT,
        };
        ESP_ERROR_CHECK(gpio_config(&bk_gpio_config));
        ESP_ERROR_CHECK(gpio_set_drive_capability(EXAMPLE_PIN_NUM_BK_LIGHT, GPIO_DRIVE_CAP_3));
        app_lcd_bk_light_set(false);
    }

    ESP_LOGI(TAG, "Install 3-wire SPI panel IO (MOSI/SCL/CS see pin defs)");
    spi_line_config_t line_config = {
        .cs_io_type = IO_TYPE_GPIO,
        .cs_gpio_num = EXAMPLE_LCD_IO_SPI_CS_STUB,
        .scl_io_type = IO_TYPE_GPIO,
        .scl_gpio_num = EXAMPLE_LCD_IO_SPI_SCL,
        .sda_io_type = IO_TYPE_GPIO,
        .sda_gpio_num = EXAMPLE_LCD_IO_SPI_SDA,
        .io_expander = NULL,
    };
    esp_lcd_panel_io_3wire_spi_config_t io_config = ST7102_PANEL_IO_3WIRE_SPI_CONFIG(line_config, 0);
    esp_lcd_panel_io_handle_t io_handle = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_3wire_spi(&io_config, &io_handle));

    hold_unused_rgb_db_pins();
    app_enable_all_ldo_channels();

    ESP_LOGI(TAG, "Install ST7102 panel driver");
    esp_lcd_panel_handle_t lcd_handle = NULL;
    esp_lcd_rgb_panel_config_t rgb_config = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .dma_burst_size = 64,
        .data_width = EXAMPLE_RGB_DATA_WIDTH,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        .de_gpio_num = EXAMPLE_LCD_IO_RGB_DE,
        .pclk_gpio_num = EXAMPLE_LCD_IO_RGB_PCLK,
        .vsync_gpio_num = EXAMPLE_LCD_IO_RGB_VSYNC,
        .hsync_gpio_num = EXAMPLE_LCD_IO_RGB_HSYNC,
        .disp_gpio_num = EXAMPLE_LCD_IO_RGB_DISP,
        .data_gpio_nums = {
            /* YDP395BET011-V1：实拍 RGBW 为 BGRW，三通道色阶均回绕四次。
             * 按组内位权从低到高为 DB[4,5,0,1,2,3] 试配，不改帧缓冲像素格式。 */
            /* B0..4 */
            EXAMPLE_LCD_IO_RGB_DATA17,
            EXAMPLE_LCD_IO_RGB_DATA12,
            EXAMPLE_LCD_IO_RGB_DATA13,
            EXAMPLE_LCD_IO_RGB_DATA14,
            EXAMPLE_LCD_IO_RGB_DATA15,
            /* G0..5 */
            EXAMPLE_LCD_IO_RGB_DATA10,
            EXAMPLE_LCD_IO_RGB_DATA11,
            EXAMPLE_LCD_IO_RGB_DATA6,
            EXAMPLE_LCD_IO_RGB_DATA7,
            EXAMPLE_LCD_IO_RGB_DATA8,
            EXAMPLE_LCD_IO_RGB_DATA9,
            /* R0..4 */
            EXAMPLE_LCD_IO_RGB_DATA5,
            EXAMPLE_LCD_IO_RGB_DATA0,
            EXAMPLE_LCD_IO_RGB_DATA1,
            EXAMPLE_LCD_IO_RGB_DATA2,
            EXAMPLE_LCD_IO_RGB_DATA3,
        },
        .timings = ST7102_480_480_PANEL_60HZ_RGB_TIMING(),
        .flags.fb_in_psram = true,
        .num_fbs = LVGL_PORT_LCD_RGB_BUFFER_NUMS,
        .bounce_buffer_size_px = EXAMPLE_RGB_BOUNCE_BUFFER_SIZE,
    };
    rgb_config.timings.pclk_hz = EXAMPLE_LCD_PCLK_HZ;
    rgb_config.timings.flags.pclk_active_neg = PROJECT_LCD_PCLK_ACTIVE_NEG;
    rgb_config.timings.hsync_pulse_width = PROJECT_LCD_HSW;
    rgb_config.timings.hsync_back_porch = PROJECT_LCD_HBP;
    rgb_config.timings.hsync_front_porch = PROJECT_LCD_HFP;
    rgb_config.timings.vsync_pulse_width = PROJECT_LCD_VSW;
    rgb_config.timings.vsync_back_porch = PROJECT_LCD_VBP;
    rgb_config.timings.vsync_front_porch = PROJECT_LCD_VFP;
    rgb_config.timings.h_res = EXAMPLE_LCD_H_RES;
    rgb_config.timings.v_res = EXAMPLE_LCD_V_RES;
    st7102_vendor_config_t vendor_config = {
        .rgb_config = &rgb_config,
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags = {
            .use_rgb_interface = 1,
            .auto_del_panel_io = 0,
            .mirror_by_cmd = 0,
        },
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = EXAMPLE_LCD_IO_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = EXAMPLE_LCD_BIT_PER_PIXEL,
        .vendor_config = &vendor_config,
    };
    ESP_LOGI(TAG, "ST7102 480x480 pclk=%d kHz neg=%d H=%d/%d/%d V=%d/%d/%d",
             EXAMPLE_LCD_PCLK_HZ / 1000, rgb_config.timings.flags.pclk_active_neg,
             PROJECT_LCD_HSW, PROJECT_LCD_HBP, PROJECT_LCD_HFP, PROJECT_LCD_VSW, PROJECT_LCD_VBP, PROJECT_LCD_VFP);
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7102(io_handle, &panel_config, &lcd_handle));
    {   /* RGB 信号驱动能力 */
        const int sync_pins[] = {
            rgb_config.pclk_gpio_num, rgb_config.de_gpio_num, rgb_config.vsync_gpio_num, rgb_config.hsync_gpio_num,
        };
        for (size_t i = 0; i < sizeof(sync_pins) / sizeof(sync_pins[0]); i++) {
            ESP_ERROR_CHECK(gpio_set_drive_capability(sync_pins[i], GPIO_DRIVE_CAP_3));
        }
        for (size_t i = 0; i < rgb_config.data_width; i++) {
            ESP_ERROR_CHECK(gpio_set_drive_capability(rgb_config.data_gpio_nums[i], GPIO_DRIVE_CAP_3));
        }
    }
    ESP_ERROR_CHECK(esp_lcd_panel_reset(lcd_handle));
        ESP_ERROR_CHECK(esp_lcd_panel_init(lcd_handle));
    ESP_LOGI(TAG, "Turn on LCD backlight (IO%d=%d)", EXAMPLE_PIN_NUM_BK_LIGHT, EXAMPLE_LCD_BK_LIGHT_ON_LEVEL);
    app_lcd_bk_light_set(true);

    init_touch_i2c_bus();
    vTaskDelay(pdMS_TO_TICKS(100));

    esp_lcd_touch_handle_t tp_handle = NULL;
    esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    /* ST7102 为 TDDI，触摸为 Sitronix ST7123 系，I2C 地址 0x55（扫描结果）*/
    const esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_ST7123_CONFIG();

    ESP_LOGI(TAG, "Initialize I2C panel IO (ST7123)");
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(s_i2c_bus, &tp_io_config, &tp_io_handle));

    ESP_LOGI(TAG, "Initialize ST7123 touch controller");
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = EXAMPLE_LCD_H_RES,
        .y_max = EXAMPLE_LCD_V_RES,
        /* RST 已在 app_init 开头释放 */
        .rst_gpio_num = -1,
        .int_gpio_num = EXAMPLE_PIN_NUM_TOUCH_INT,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
    };
    esp_err_t err = esp_lcd_touch_new_i2c_st7123(tp_io_handle, &tp_cfg, &tp_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ST7123 touch unavailable (%s), continue without touch", esp_err_to_name(err));
        tp_handle = NULL;
    }

    ESP_ERROR_CHECK(lvgl_port_init(lcd_handle, tp_handle));
}
