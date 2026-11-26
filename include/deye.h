#pragma once

#include <stdint.h>
#include "esp_err.h"

typedef struct {
    int   soc;          // %
    float voltage;      // V
    float current;      // A, + discharging, - charging
    int   power;        // W, + discharging, - charging
    float temperature;  // °C
} deye_battery_t;

/* Read battery registers from the inverter through the Solarman V5 Wi-Fi logger
 * (DONGLE_IP / DONGLE_SERIAL from secrets.h). Keeps the TCP connection open between
 * calls and reconnects automatically after an error. */
esp_err_t deye_read_battery(deye_battery_t *out);
