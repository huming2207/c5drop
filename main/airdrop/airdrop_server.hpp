#pragma once

#include <cstdint>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class airdrop_server
{
public:
    static constexpr uint16_t PORT = 8770;
    static constexpr const char *COMPUTER_NAME = "ESP32-C5";
    static constexpr const char *MODEL_NAME = "MacBookPro18,1";

    static airdrop_server *instance();

    esp_err_t init();

private:
    int listen_sock = -1;
    TaskHandle_t task_handle = nullptr;

    static void task_entry(void *arg);
    void run();
    void handle_client(int client_fd);

    static constexpr char TAG[] = "airdrop_srv";
};
