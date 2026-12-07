#pragma once
#include <stdbool.h>
#include <stdint.h>

// USB host for the Logitech receiver (Unifying, 046d:c52b) through a MAX3421E board on SPI (xiao_spi).
// Runs its own thread: waits for a full-speed device, enumerates it once, then polls its interrupt endpoints.
void usbhost_start(void);
bool usbhost_up(void);

// Unifying pairing through the receiver (HID++ register 0xB2). usbhost_pair(true) opens the pairing lock for 60 s: switch the keyboard or
// mouse off and on (or hold its Easy-Switch key) and the receiver binds it. usbhost_unpair(0) unpairs all six slots.
void usbhost_pair(bool open);
void usbhost_unpair(int idx);
void usbhost_set_mac(void);                  // switch the paired keyboard to macOS layout (same setting as Fn+O)
void usbhost_state(uint8_t out[4]);          // receiver up, lock open, last error, devices joined since the lock opened

// Implemented in main.c. ep 1 = keyboard (8-byte boot report), ep 2 = report id + data (2 mouse, 3 media keys, 4 system keys).
// ep 0 with n 0 = the receiver went away (release everything).
void usb_input(uint8_t ep, const uint8_t *d, int n);
