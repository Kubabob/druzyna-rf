#include <stdio.h>
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void app_main(void)
{
    gpio_config_t conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .pin_bit_mask = (2 << 1ULL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
    };
    gpio_config(&conf);

    while(1)
    {
        gpio_set_level(2, 1);
        vTaskDelay(pdMS_TO_TICKS(500));
        gpio_set_level(2, 0);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}