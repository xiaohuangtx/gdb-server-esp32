#ifndef USB_DAP_H
#define USB_DAP_H

#include <sdkconfig.h>

#include <cstddef>
#include <cstdint>

/**
 * USB device on the native USB port (GPIO19 / GPIO20 on the ESP32-S3):
 * CMSIS-DAP v2, i.e. a vendor interface named "CMSIS-DAP v2" with a bulk OUT
 * and a bulk IN endpoint, one 64-byte packet per command. Hosts (OpenOCD,
 * pyOCD, probe-rs, Keil) find it by that name; on Windows an MS OS 2.0
 * descriptor binds WinUSB without a driver.
 *
 * With CONFIG_USB_SERIAL_ENABLE the device is composite: a CDC ACM serial
 * port next to CMSIS-DAP, bridged to the target UART by UartBridge. Both
 * work at the same time, the serial port does not touch SWD. The host's
 * line coding (baud rate, data bits, parity, stop bits) goes to UartBridge.
 *
 * Packets are handled in a task of their own: DAP_TransferAbort right away,
 * everything else in order by CmsisDap.
 *
 * Taking over the USB PHY disconnects the USB-Serial-JTAG: flash and monitor
 * through the UART port of the board (or hold BOOT while resetting).
 */
class UsbDap {
public:
    static void Start();
    static bool IsMounted();

#if CONFIG_USB_SERIAL_ENABLE
    // Serial port data from the host; 0 if there is none
    static size_t SerialRead(uint8_t* data, size_t length);
    // To the host. Never waits: what does not fit is dropped (while no
    // terminal has the port open, the oldest data is dropped instead).
    static void SerialWrite(const uint8_t* data, size_t length);
    // A terminal has the port open (DTR set)
    static bool IsSerialOpen();
#endif
};

#endif // USB_DAP_H
