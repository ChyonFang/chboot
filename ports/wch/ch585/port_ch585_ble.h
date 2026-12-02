#ifndef PORT_CH585_BLE_H
#define PORT_CH585_BLE_H

#include "chboot_transport.h"

#define CHBOOT_CH585_BLE_SERVICE_UUID 0xFE58U
#define CHBOOT_CH585_BLE_RX_UUID      0xFE59U
#define CHBOOT_CH585_BLE_TX_UUID      0xFE5AU
/* ATT write and notification value limit for an ATT MTU of 247. */
#define CHBOOT_CH585_BLE_MTU         244U

void ch585_ble_process(void);
bool ch585_ble_is_active(void);

#endif
