#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "calib.h"
#include "csi_node.h"
#include "gateway.h"
#include "mesh_discovery.h"
#include "sounder.h"
#include "store.h"
#include "tee.h"
#include "uplink.h"

void app_main(void)
{
    /* Before any task is created, so every task prints through it. */
    ESP_ERROR_CHECK(tee_init());

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    bool is_gateway = store_gateway_get();

    /* DSP buffers first, while the heap is still unfragmented. */
    ESP_ERROR_CHECK(csi_node_init());
    ESP_ERROR_CHECK(calib_init());
    ESP_ERROR_CHECK(gateway_init(is_gateway));
    ESP_ERROR_CHECK(sounder_init());
    ESP_ERROR_CHECK(mesh_discovery_start(is_gateway));
    ESP_ERROR_CHECK(csi_node_start());
    ESP_ERROR_CHECK(gateway_start());
    ESP_ERROR_CHECK(uplink_start(is_gateway));
}
