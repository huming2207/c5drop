#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include "airdrop_server.hpp"
#include "awdl_link.hpp"
#include "ble_beacon.hpp"
#include "mdns_airdrop.hpp"
#include "psram_store.hpp"
#include "serial_bridge.hpp"

extern "C" void app_main(void)
{
    static constexpr char TAG[] = "main";
    ESP_LOGI(TAG, "c5drop starting on ESP32-C5");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_ERROR_CHECK(psram_store::instance()->init());
    ESP_ERROR_CHECK(serial_bridge::instance()->init());

    // Bring up 5 GHz AWDL L2 + IPv6 link-local netif
    auto *awdl = awdl_link::instance();
    ESP_ERROR_CHECK(awdl->init(awdl_link::DEFAULT_CHANNEL));

    // Advertise _airdrop._tcp.local over IPv6 mDNS on AWDL
    ESP_ERROR_CHECK(mdns_airdrop::instance()->init(awdl->get_netif(), awdl->get_mac()));

    // Start AirDrop HTTPS server (/Discover, /Ask, /Upload) on [::]:8770
    ESP_ERROR_CHECK(airdrop_server::instance()->init());

    // Broadcast Apple Continuity BLE AirDrop wake beacon
    ESP_ERROR_CHECK(ble_beacon::instance()->init());

    ESP_LOGI(TAG, "c5drop ready — open AirDrop on Mac/iPhone (Everyone)");
    vTaskDelay(portMAX_DELAY);
}
