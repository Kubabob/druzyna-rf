#include "esp_err.h"

#include "mesh_discovery.h"

void app_main(void)
{
    ESP_ERROR_CHECK(mesh_discovery_start());
}
