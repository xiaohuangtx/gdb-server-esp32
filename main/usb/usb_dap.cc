#include "usb_dap.h"
#include "cmsis_dap.h"
#include "application.h"

#include <esp_log.h>
#include <esp_mac.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <tinyusb.h>
#include <tinyusb_default_config.h>
#include <class/vendor/vendor_device.h>
#if CONFIG_USB_SERIAL_ENABLE
#include <tinyusb_cdc_acm.h>
#include "uart_bridge.h"
#endif

#include <cstring>
#include <string>

#define TAG "UsbDap"

static constexpr int kTaskStackSize = 4096;
static constexpr int kTaskPriority = 5;
static constexpr int kQueueLength = 8;  // > the packet count CmsisDap reports
// Waiting for the host to pick up the previous response: in slices, to
// notice a detach. A host busy elsewhere (stopped in a debugger, a slow UI)
// may take a while; dropping the response would shift every later one.
static constexpr TickType_t kTxTimeout = pdMS_TO_TICKS(100);
static constexpr int kTxMaxWaits = 50;  // 5 s: the host is gone (it times out sooner)

static constexpr uint8_t kVendorRequestMicrosoft = 1;
static constexpr uint8_t kEpOut = 0x01;
static constexpr uint8_t kEpIn = 0x81;

// Interface 0 is CMSIS-DAP, with or without the serial port
enum {
    kItfDap,
#if CONFIG_USB_SERIAL_ENABLE
    kItfCdc,      // CDC control
    kItfCdcData,  // CDC data
#endif
    kItfCount,
};

#if CONFIG_USB_SERIAL_ENABLE
static constexpr uint8_t kEpCdcNotify = 0x82;
static constexpr uint8_t kEpCdcOut = 0x03;
static constexpr uint8_t kEpCdcIn = 0x83;
static constexpr uint16_t kCdcPacketSize = 64;
static constexpr tinyusb_cdcacm_itf_t kCdcPort = TINYUSB_CDC_ACM_0;
#endif

enum {
    kStringLangId,
    kStringManufacturer,
    kStringProduct,
    kStringSerial,
    kStringInterface,
#if CONFIG_USB_SERIAL_ENABLE
    kStringCdcInterface,
#endif
    kStringCount,
};

#if CONFIG_USB_SERIAL_ENABLE
// Composite, functions grouped by interface association descriptors
static constexpr uint8_t kDeviceClass = TUSB_CLASS_MISC;
static constexpr uint8_t kDeviceSubClass = MISC_SUBCLASS_COMMON;
static constexpr uint8_t kDeviceProtocol = MISC_PROTOCOL_IAD;
#else
static constexpr uint8_t kDeviceClass = 0x00;
static constexpr uint8_t kDeviceSubClass = 0x00;
static constexpr uint8_t kDeviceProtocol = 0x00;
#endif

static const tusb_desc_device_t kDeviceDescriptor = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0210,  // 2.1: has a BOS descriptor
    .bDeviceClass = kDeviceClass,
    .bDeviceSubClass = kDeviceSubClass,
    .bDeviceProtocol = kDeviceProtocol,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = CONFIG_USB_DAP_VID,
    .idProduct = CONFIG_USB_DAP_PID,
    // Windows keeps what it learned about a device by VID, PID and this
    // revision: the composite device gets a revision of its own
#if CONFIG_USB_SERIAL_ENABLE
    .bcdDevice = 0x0200,
#else
    .bcdDevice = 0x0100,
#endif
    .iManufacturer = kStringManufacturer,
    .iProduct = kStringProduct,
    .iSerialNumber = kStringSerial,
    .bNumConfigurations = 1,
};

#if CONFIG_USB_SERIAL_ENABLE
static constexpr int kConfigTotalLength = TUD_CONFIG_DESC_LEN + TUD_VENDOR_DESC_LEN + TUD_CDC_DESC_LEN;
#else
static constexpr int kConfigTotalLength = TUD_CONFIG_DESC_LEN + TUD_VENDOR_DESC_LEN;
#endif
static const uint8_t kConfigDescriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, kItfCount, 0, kConfigTotalLength, 0x00, 100),
    // CMSIS-DAP v2: OUT endpoint first, then IN
    TUD_VENDOR_DESCRIPTOR(kItfDap, kStringInterface, kEpOut, kEpIn, CmsisDap::kUsbPacketSize),
#if CONFIG_USB_SERIAL_ENABLE
    // Serial port: interface association, control and data interfaces
    TUD_CDC_DESCRIPTOR(kItfCdc, kStringCdcInterface, kEpCdcNotify, 8, kEpCdcOut, kEpCdcIn, kCdcPacketSize),
#endif
};

#if TUD_OPT_HIGH_SPEED
// High-speed port (ESP32-S31): bulk endpoints must be 512 bytes there. The
// CMSIS-DAP packets stay 64 bytes (the size DAP_Info reports), sent as short
// packets, so the rest of the code is the same at both speeds.
static constexpr uint16_t kHsBulkPacketSize = 512;
static const uint8_t kHsConfigDescriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, kItfCount, 0, kConfigTotalLength, 0x00, 100),
    TUD_VENDOR_DESCRIPTOR(kItfDap, kStringInterface, kEpOut, kEpIn, kHsBulkPacketSize),
#if CONFIG_USB_SERIAL_ENABLE
    TUD_CDC_DESCRIPTOR(kItfCdc, kStringCdcInterface, kEpCdcNotify, 8, kEpCdcOut, kEpCdcIn, kHsBulkPacketSize),
#endif
};
static_assert(sizeof(kHsConfigDescriptor) == kConfigTotalLength, "High-speed configuration descriptor length");

static const tusb_desc_device_qualifier_t kQualifierDescriptor = {
    .bLength = sizeof(tusb_desc_device_qualifier_t),
    .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB = 0x0210,
    .bDeviceClass = kDeviceClass,
    .bDeviceSubClass = kDeviceSubClass,
    .bDeviceProtocol = kDeviceProtocol,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .bNumConfigurations = 1,
    .bReserved = 0,
};
#endif

// MS OS 2.0 descriptor set: WinUSB, with the interface GUID the CMSIS-DAP v2
// spec asks for. On a composite device it must only apply to the CMSIS-DAP
// function (configuration and function subset headers), so that Windows
// still loads its own serial driver (usbser.sys) for the CDC interfaces.
static constexpr int kMsOs20FeaturesLength = 0x14 + 0x84;  // Compatible ID + registry property
#if CONFIG_USB_SERIAL_ENABLE
static constexpr int kMsOs20Length = 0x0A + 0x08 + 0x08 + kMsOs20FeaturesLength;
#else
static constexpr int kMsOs20Length = 0x0A + kMsOs20FeaturesLength;
#endif
static const uint8_t kMsOs20Descriptor[] = {
    // Set header
    U16_TO_U8S_LE(0x000A), U16_TO_U8S_LE(MS_OS_20_SET_HEADER_DESCRIPTOR), U32_TO_U8S_LE(0x06030000),
    U16_TO_U8S_LE(kMsOs20Length),
#if CONFIG_USB_SERIAL_ENABLE
    // Configuration subset header: the first (only) configuration, by index
    U16_TO_U8S_LE(0x0008), U16_TO_U8S_LE(MS_OS_20_SUBSET_HEADER_CONFIGURATION), 0, 0,
    U16_TO_U8S_LE(kMsOs20Length - 0x0A),
    // Function subset header: the function starting at the CMSIS-DAP interface
    U16_TO_U8S_LE(0x0008), U16_TO_U8S_LE(MS_OS_20_SUBSET_HEADER_FUNCTION), kItfDap, 0,
    U16_TO_U8S_LE(0x08 + kMsOs20FeaturesLength),
#endif
    // Compatible ID
    U16_TO_U8S_LE(0x0014), U16_TO_U8S_LE(MS_OS_20_FEATURE_COMPATBLE_ID),
    'W', 'I', 'N', 'U', 'S', 'B', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // Registry property DeviceInterfaceGUIDs (REG_MULTI_SZ)
    U16_TO_U8S_LE(0x0084), U16_TO_U8S_LE(MS_OS_20_FEATURE_REG_PROPERTY), U16_TO_U8S_LE(0x0007),
    U16_TO_U8S_LE(0x002A),
    'D', 0, 'e', 0, 'v', 0, 'i', 0, 'c', 0, 'e', 0, 'I', 0, 'n', 0, 't', 0, 'e', 0, 'r', 0, 'f', 0, 'a', 0,
    'c', 0, 'e', 0, 'G', 0, 'U', 0, 'I', 0, 'D', 0, 's', 0, 0, 0,
    U16_TO_U8S_LE(0x0050),
    '{', 0, 'C', 0, 'D', 0, 'B', 0, '3', 0, 'B', 0, '5', 0, 'A', 0, 'D', 0, '-', 0, '2', 0, '9', 0, '3', 0,
    'B', 0, '-', 0, '4', 0, '6', 0, '6', 0, '3', 0, '-', 0, 'A', 0, 'A', 0, '3', 0, '6', 0, '-', 0, '1', 0,
    'A', 0, 'A', 0, 'E', 0, '4', 0, '6', 0, '4', 0, '6', 0, '3', 0, '7', 0, '7', 0, '6', 0, '}', 0, 0, 0,
    0, 0,
};
static_assert(sizeof(kMsOs20Descriptor) == kMsOs20Length, "MS OS 2.0 descriptor length");
static_assert(sizeof(kConfigDescriptor) == kConfigTotalLength, "Configuration descriptor length");

static constexpr int kBosTotalLength = TUD_BOS_DESC_LEN + TUD_BOS_MICROSOFT_OS_DESC_LEN;
static const uint8_t kBosDescriptor[] = {
    TUD_BOS_DESCRIPTOR(kBosTotalLength, 1),
    TUD_BOS_MS_OS_20_DESCRIPTOR(kMsOs20Length, kVendorRequestMicrosoft),
};

struct Packet {
    uint8_t length;
    uint8_t data[CmsisDap::kUsbPacketSize];
};

static QueueHandle_t s_rx_queue = nullptr;
static SemaphoreHandle_t s_tx_done = nullptr;
static volatile bool s_mounted = false;

// Kept alive for the string descriptor callback
static std::string s_product;
static std::string s_serial;
static const char* s_strings[kStringCount];

extern "C" {

uint8_t const* tud_descriptor_bos_cb(void) {
    return kBosDescriptor;
}

bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request) {
    if (stage != CONTROL_STAGE_SETUP) {
        return true;
    }
    if (request->bmRequestType_bit.type == TUSB_REQ_TYPE_VENDOR && request->bRequest == kVendorRequestMicrosoft &&
        request->wIndex == 7) {
        return tud_control_xfer(rhport, request, (void*)kMsOs20Descriptor, sizeof(kMsOs20Descriptor));
    }
    return false;
}

// In the TinyUSB task: queue the packet, except the abort, which must reach
// the transfer it is meant for while that is still running
#if CFG_TUD_API_V0_19_COMPAT
void tud_vendor_rx_cb(uint8_t idx, const uint8_t* buffer, uint16_t bufsize) {
#else
void tud_vendor_rx_cb(uint8_t idx, const uint8_t* buffer, uint32_t bufsize) {
#endif
    if (buffer == nullptr || bufsize == 0) {
        return;
    }
    if (buffer[0] == 0x07) {  // DAP_TransferAbort
        CmsisDap::Usb().Abort();
        return;
    }
    Packet packet;
    packet.length = bufsize > sizeof(packet.data) ? sizeof(packet.data) : bufsize;
    memcpy(packet.data, buffer, packet.length);
    if (xQueueSend(s_rx_queue, &packet, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Packet dropped, queue full");
    }
}

void tud_vendor_tx_cb(uint8_t idx, uint32_t sent_bytes) {
    xSemaphoreGive(s_tx_done);
}

}  // extern "C"

#if CONFIG_USB_SERIAL_ENABLE
// In the TinyUSB task: the host's terminal settings go to the target UART
static void OnLineCoding(int itf, cdcacm_event_t* event) {
    const cdc_line_coding_t* coding = event->line_coding_changed_data.p_line_coding;
    static const char kParity[] = {'N', 'O', 'E', 'M', 'S'};
    static const int kStopBits[] = {10, 15, 20};
    UartBridge::GetInstance().SetLineCoding(coding->bit_rate, coding->data_bits,
                                            coding->parity < sizeof(kParity) ? kParity[coding->parity] : 'N',
                                            coding->stop_bits < 3 ? kStopBits[coding->stop_bits] : 10, false);
}
#endif

static void OnUsbEvent(tinyusb_event_t* event, void* arg) {
    if (event->id == TINYUSB_EVENT_ATTACHED) {
        s_mounted = true;
        ESP_LOGI(TAG, "Attached to a USB host");
    } else if (event->id == TINYUSB_EVENT_DETACHED) {
        s_mounted = false;
        ESP_LOGI(TAG, "Detached from the USB host");
        // A transfer in flight never completes now
        xSemaphoreGive(s_tx_done);
        xQueueReset(s_rx_queue);
        CmsisDap::Usb().Reset();
    }
}

static void Run(void*) {
    auto& dap = CmsisDap::Usb();
    Packet packet;
    uint8_t response[CmsisDap::kUsbPacketSize];
    while (true) {
        xQueueReceive(s_rx_queue, &packet, portMAX_DELAY);
        size_t length = dap.Process(packet.data, packet.length, response);
        if (length == 0) {
            continue;
        }
        // One response at a time: wait for the previous one to be picked up
        bool taken = false;
        for (int waits = 0; !taken && s_mounted && waits < kTxMaxWaits; waits++) {
            taken = xSemaphoreTake(s_tx_done, kTxTimeout) == pdTRUE;
        }
        if (!s_mounted) {
            // Detached meanwhile: nobody takes it; ready for the next host
            if (taken) {
                xSemaphoreGive(s_tx_done);
            }
            continue;
        }
        if (tud_vendor_n_write(0, response, length) == 0) {
            ESP_LOGW(TAG, "Response not sent");
            xSemaphoreGive(s_tx_done);
        }
    }
}

void UsbDap::Start() {
    s_rx_queue = xQueueCreate(kQueueLength, sizeof(Packet));
    s_tx_done = xSemaphoreCreateBinary();
    xSemaphoreGive(s_tx_done);

    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    char serial[13];
    snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    s_serial = serial;
    // Hosts look for "CMSIS-DAP" in the product and interface names
    s_product = Application::GetInstance().GetDeviceName() + " CMSIS-DAP";
    s_strings[kStringLangId] = "\x09\x04";
    s_strings[kStringManufacturer] = "gdb-server-esp32";
    s_strings[kStringProduct] = s_product.c_str();
    s_strings[kStringSerial] = s_serial.c_str();
    s_strings[kStringInterface] = "CMSIS-DAP v2";
#if CONFIG_USB_SERIAL_ENABLE
    s_strings[kStringCdcInterface] = "Target UART";
#endif

    xTaskCreatePinnedToCore(Run, "usb_dap", kTaskStackSize, nullptr, kTaskPriority, nullptr, portNUM_PROCESSORS - 1);

    tinyusb_config_t config = TINYUSB_DEFAULT_CONFIG(OnUsbEvent, nullptr);
    config.descriptor.device = &kDeviceDescriptor;
    config.descriptor.string = s_strings;
    config.descriptor.string_count = kStringCount;
    config.descriptor.full_speed_config = kConfigDescriptor;
#if TUD_OPT_HIGH_SPEED
    config.descriptor.high_speed_config = kHsConfigDescriptor;
    config.descriptor.qualifier = &kQualifierDescriptor;
#endif
    esp_err_t err = tinyusb_driver_install(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB install failed: %s", esp_err_to_name(err));
        return;
    }
#if CONFIG_USB_SERIAL_ENABLE
    tinyusb_config_cdcacm_t cdc_config = {};
    cdc_config.cdc_port = kCdcPort;
    cdc_config.callback_line_coding_changed = OnLineCoding;
    err = tinyusb_cdcacm_init(&cdc_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB serial port init failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "CMSIS-DAP v2 and serial port on USB (VID 0x%04x, PID 0x%04x, serial %s)", CONFIG_USB_DAP_VID,
             CONFIG_USB_DAP_PID, serial);
#else
    ESP_LOGI(TAG, "CMSIS-DAP v2 on USB (VID 0x%04x, PID 0x%04x, serial %s)", CONFIG_USB_DAP_VID, CONFIG_USB_DAP_PID,
             serial);
#endif
}

bool UsbDap::IsMounted() {
    return s_mounted;
}

#if CONFIG_USB_SERIAL_ENABLE
size_t UsbDap::SerialRead(uint8_t* data, size_t length) {
    size_t n = 0;
    if (!tinyusb_cdcacm_initialized(kCdcPort) || tinyusb_cdcacm_read(kCdcPort, data, length, &n) != ESP_OK) {
        return 0;
    }
    return n;
}

void UsbDap::SerialWrite(const uint8_t* data, size_t length) {
    if (!s_mounted || !tinyusb_cdcacm_initialized(kCdcPort)) {
        return;
    }
    // Not tinyusb_cdcacm_write_queue: it only writes what fits, which while
    // no terminal has the port open would keep the oldest data instead of
    // overwriting it with the newest. Neither waits.
    tud_cdc_n_write(kCdcPort, data, length);
    tud_cdc_n_write_flush(kCdcPort);
}

bool UsbDap::IsSerialOpen() {
    return s_mounted && tud_cdc_n_connected(kCdcPort);
}
#endif
