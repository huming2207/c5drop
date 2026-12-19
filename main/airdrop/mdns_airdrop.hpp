#pragma once

#include <cstdint>
#include <esp_err.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class mdns_airdrop
{
public:
    static constexpr uint16_t AIRDROP_PORT = 8770;
    static constexpr const char *HOST_LABEL = "c5drop";

    static mdns_airdrop *instance();

    esp_err_t init(esp_netif_t *awdl_netif, const uint8_t mac[6]);

private:
    esp_netif_t *netif = nullptr;
    int sock = -1;
    int if_index = 0;
    char instance_id[13] = {};
    TaskHandle_t task_handle = nullptr;

    static void task_entry(void *arg);
    void run();
    void send_announcement();
    size_t build_response(uint8_t *buf, size_t max_len, const esp_ip6_addr_t &ip6);

    static constexpr char TAG[] = "mdns_airdrop";
};
