// Minimal boot-protocol HID keyboard, nothing else: no WiFi, no NVS, no web.
// Isolates whether the hand-rolled TinyUSB interface is what breaks boot.
// Build with: pio run -e hidtest -t upload
#include <Arduino.h>
#include <USB.h>
#include "esp32-hal-tinyusb.h"

static const uint8_t kbdReportDesc[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x03,
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,
    0x95, 0x01, 0x75, 0x03, 0x91, 0x03,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,
    0xC0};

extern "C" uint16_t bootKbdDescriptor(uint8_t *dst, uint8_t *itf) {
  uint8_t str = tinyusb_add_string_descriptor("enter-bot keyboard");
  uint8_t ep = tinyusb_get_free_in_endpoint();
  if (!ep) return 0;
  uint8_t d[TUD_HID_DESC_LEN] = {TUD_HID_DESCRIPTOR(*itf, str, HID_ITF_PROTOCOL_KEYBOARD,
                                                    sizeof(kbdReportDesc),
                                                    (uint8_t)(0x80 | ep), 8, 10)};
  *itf += 1;
  memcpy(dst, d, TUD_HID_DESC_LEN);
  return TUD_HID_DESC_LEN;
}

extern "C" uint8_t const *tud_hid_descriptor_report_cb(uint8_t) { return kbdReportDesc; }
extern "C" uint16_t tud_hid_get_report_cb(uint8_t, uint8_t, hid_report_type_t, uint8_t *, uint16_t) {
  return 0;
}
extern "C" void tud_hid_set_report_cb(uint8_t, uint8_t, hid_report_type_t, uint8_t const *, uint16_t) {}

#define LED 48

void setup() {
  neopixelWrite(LED, 0, 0, 40);  // blue = alive, reached setup
  tinyusb_enable_interface(USB_INTERFACE_HID, TUD_HID_DESC_LEN, bootKbdDescriptor);
  // Look like a plain keyboard, not an IAD composite device: class 0 at the
  // device level, single HID interface. BIOS enumerators are fussy about this.
  USB.usbClass(TUSB_CLASS_UNSPECIFIED);
  USB.usbSubClass(0);
  USB.usbProtocol(0);
  USB.manufacturerName("Generic");
  USB.productName("USB Keyboard");
  USB.begin();
  neopixelWrite(LED, 40, 0, 40);  // magenta = USB.begin() returned
}

void loop() {
  if (tud_hid_ready()) {
    uint8_t r[8] = {0};
    r[2] = 0x28;  // Enter
    tud_hid_report(0, r, 8);
    neopixelWrite(LED, 0, 40, 0);  // green = HID ready and reporting
    delay(30);
    memset(r, 0, 8);
    tud_hid_report(0, r, 8);
    neopixelWrite(LED, 0, 0, 0);
    delay(500);
  } else {
    neopixelWrite(LED, 40, 0, 0);  // red = running but HID never came up
    delay(200);
    neopixelWrite(LED, 0, 0, 0);
    delay(200);
  }
}
