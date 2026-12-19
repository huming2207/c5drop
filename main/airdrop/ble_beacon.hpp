#pragma once

#include <esp_err.h>

class ble_beacon
{
public:
    static ble_beacon *instance();

    /** Initialize NimBLE and start broadcasting Apple Continuity AirDrop wake beacon. */
    esp_err_t init();

private:
    static void host_task(void *param);
    static void on_sync();
    static void on_reset(int reason);
    static void start_adv();

    static constexpr char TAG[] = "ble_beacon";
};
