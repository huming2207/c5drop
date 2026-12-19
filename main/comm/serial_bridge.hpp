#pragma once

#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class serial_bridge
{
public:
    static serial_bridge *instance();

    esp_err_t init();

private:
    TaskHandle_t task_handle = nullptr;

    static void task_entry(void *arg);
    void run();
    void handle_line(char *line);
    void cmd_ls();
    void cmd_get(int slot);
    void cmd_info();

    static constexpr char TAG[] = "serial_bridge";
};
