#ifndef USB_DAP_H
#define USB_DAP_H

/**
 * USB device on the native USB port (GPIO19 / GPIO20 on the ESP32-S3):
 * CMSIS-DAP v2, i.e. a vendor interface named "CMSIS-DAP v2" with a bulk OUT
 * and a bulk IN endpoint, one 64-byte packet per command. Hosts (OpenOCD,
 * pyOCD, probe-rs, Keil) find it by that name; on Windows an MS OS 2.0
 * descriptor binds WinUSB without a driver.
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
};

#endif // USB_DAP_H
