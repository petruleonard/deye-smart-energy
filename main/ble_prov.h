#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start NimBLE GATT provisioning service ("Deye-BLE") if not already active.
 */
esp_err_t ble_prov_start(void);

/**
 * @brief Stop BLE advertising (keeps controller initialized for fast restart).
 */
void ble_prov_stop(void);

/**
 * @brief Returns true if BLE provisioning is currently advertising/active.
 */
bool ble_prov_is_active(void);

#ifdef __cplusplus
}
#endif
