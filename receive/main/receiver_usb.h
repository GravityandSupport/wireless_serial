#pragma once

#include "esp_err.h"

/* Call once at boot. Native USB: GPIO19 D-, GPIO20 D+. */
esp_err_t receiver_usb_init(void);
