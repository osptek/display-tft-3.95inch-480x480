#include "app_init.h"
#include "lv_demos.h"
#include "esp_log.h"
#include "lvgl.h"
#include "lvgl_port.h"
#include "misc/lv_async.h"
#include "widgets/lv_demo_widgets.h"
#include "project_config.h"

static const char *TAG = "main";

static void run_demo_async(void *user_data)
{
    (void)user_data;
    lv_demo_widgets();
}

void app_main(void)
{
    app_init();
    ESP_LOGI(TAG, "LVGL demo start");
    if (lvgl_port_lock(-1)) {
        lv_result_t result = lv_async_call(run_demo_async, NULL);
        lvgl_port_unlock();
        if (result != LV_RESULT_OK) {
            ESP_LOGE(TAG, "Failed to schedule LVGL demo");
        }
    }
}
