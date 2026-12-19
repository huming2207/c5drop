#include "ble_beacon.hpp"

#include <cstdint>
#include <esp_log.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>

ble_beacon *ble_beacon::instance()
{
    static ble_beacon inst;
    return &inst;
}

esp_err_t ble_beacon::init()
{
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;

    nimble_port_freertos_init(host_task);
    return ESP_OK;
}

void ble_beacon::host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_beacon::on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE reset (reason=%d)", reason);
}

void ble_beacon::on_sync()
{
    start_adv();
}

void ble_beacon::start_adv()
{
    // Apple Continuity AirDrop discovery advertisement (triggers AWDL on nearby Mac/iPhone)
    // AD1: Flags (0x06 = LE General Discoverable | BR/EDR Not Supported)
    // AD2: Manufacturer Specific Data:
    //   Company ID: 0x004C (Apple)
    //   Type:       0x05 (AirDrop)
    //   Length:     0x12 (18 bytes)
    //   Zeros[8], Version(0x01), AppleID/Phone/Email/Email2 short hashes (zeros = Everyone), Zero
    static constexpr uint8_t adv_payload[] = {
        0x02, 0x01, 0x06,
        0x17, 0xFF, 0x4C, 0x00,
        0x05, 0x12,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00,
    };

    int rc = ble_gap_adv_set_data(adv_payload, sizeof(adv_payload));
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_data failed: %d", rc);
        return;
    }

    ble_gap_adv_params adv_params = {};
    adv_params.conn_mode = BLE_GAP_CONN_MODE_NON;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min = BLE_GAP_ADV_ITVL_MS(100);
    adv_params.itvl_max = BLE_GAP_ADV_ITVL_MS(150);

    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER, &adv_params, nullptr, nullptr);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_start failed: %d", rc);
        return;
    }

    ESP_LOGI(TAG, "Apple Continuity AirDrop BLE beacon active");
}
