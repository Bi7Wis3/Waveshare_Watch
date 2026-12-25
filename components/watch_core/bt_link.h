/* Between bt_service.c (the radio) and phone_link.c (what the phone and the watch say to each other). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* bt_service.c: sends text to the phone over the serial service; false when no phone listens. */
bool bt_serial_send(const char *text);

/* phone_link.c, called on the Bluetooth task. */
void phone_link_rx(const uint8_t *data, size_t len);
void phone_link_ready(bool ready); /* a phone listens on the serial service, or stopped listening */
