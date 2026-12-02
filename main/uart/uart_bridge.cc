#include "uart_bridge.h"
#include "settings.h"
#include "tcp_listener.h"

#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <cstring>

#define TAG "UartBridge"

// The console stays on UART 0
static constexpr uart_port_t kPort = UART_NUM_1;
static constexpr int kTaskStackSize = 4096;
static constexpr int kTaskPriority = 5;
// Driver buffers. At 921600 baud (about 90 KB/s) the RX buffer holds some 90 ms.
static constexpr int kRxBufferSize = 8192;
static constexpr int kTxBufferSize = 2048;
// How often the UART is read while nothing arrives on the network
static constexpr int kPollIntervalMs = 5;
// A client that takes no data for this long is dropped, so the UART is not held up
static constexpr int kSendTimeoutMs = 5000;
// What the target sent, kept for the admin page
static constexpr size_t kLogPsramSize = 32 * 1024;
static constexpr size_t kLogInternalSize = 4 * 1024;

static_assert(CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_UART_BRIDGE_RX_GPIO, "UART bridge TX and RX on the same GPIO");
static_assert(CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_SWD_SWCLK_GPIO && CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_SWD_SWDIO_GPIO &&
                  CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_SWD_NRST_GPIO && CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_BOOT_BUTTON_GPIO,
              "UART bridge TX GPIO used by SWD or the boot button");
static_assert(CONFIG_UART_BRIDGE_RX_GPIO != CONFIG_SWD_SWCLK_GPIO && CONFIG_UART_BRIDGE_RX_GPIO != CONFIG_SWD_SWDIO_GPIO &&
                  CONFIG_UART_BRIDGE_RX_GPIO != CONFIG_SWD_NRST_GPIO && CONFIG_UART_BRIDGE_RX_GPIO != CONFIG_BOOT_BUTTON_GPIO,
              "UART bridge RX GPIO used by SWD or the boot button");

void UartBridge::Start() {
    log_.Init(kLogPsramSize, kLogInternalSize);
    uint32_t baud = Settings("uart").GetInt("baud", CONFIG_UART_BRIDGE_BAUD);
    if (baud < kMinBaudRate || baud > kMaxBaudRate) {
        baud = CONFIG_UART_BRIDGE_BAUD;
    }
    uart_config_t config = {};
    config.baud_rate = (int)baud;
    config.data_bits = UART_DATA_8_BITS;
    config.parity = UART_PARITY_DISABLE;
    config.stop_bits = UART_STOP_BITS_1;
    config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;
    esp_err_t err = uart_driver_install(kPort, kRxBufferSize, kTxBufferSize, 0, nullptr, 0);
    if (err == ESP_OK) {
        err = uart_param_config(kPort, &config);
    }
    if (err == ESP_OK) {
        err = uart_set_pin(kPort, CONFIG_UART_BRIDGE_TX_GPIO, CONFIG_UART_BRIDGE_RX_GPIO, UART_PIN_NO_CHANGE,
                           UART_PIN_NO_CHANGE);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART setup failed: %s", esp_err_to_name(err));
        return;
    }
    // Idle (high) while nothing is connected, instead of picking up noise
    gpio_pullup_en(static_cast<gpio_num_t>(CONFIG_UART_BRIDGE_RX_GPIO));
    uart_get_baudrate(kPort, &baud);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.baud = baud;
    }
    ESP_LOGI(TAG, "TX GPIO%d, RX GPIO%d, %lu baud 8N1", CONFIG_UART_BRIDGE_TX_GPIO, CONFIG_UART_BRIDGE_RX_GPIO,
             (unsigned long)baud);
    // Core 0: core 1 is kept for the SWD timing (GDB, RTT)
    xTaskCreatePinnedToCore([](void* arg) {
        static_cast<UartBridge*>(arg)->Run();
    }, "uart_bridge", kTaskStackSize, this, kTaskPriority, nullptr, 0);
}

void UartBridge::SetBaudRate(uint32_t baud) {
    baud = std::clamp(baud, kMinBaudRate, kMaxBaudRate);
    Settings("uart", true).SetInt("baud", baud);
    pending_baud_ = baud;
}

size_t UartBridge::Send(const uint8_t* data, size_t length) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!status_.running) {
            return 0;
        }
    }
    int n = uart_write_bytes(kPort, data, length);
    if (n <= 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    status_.tx_bytes += n;
    return n;
}

UartBridge::Status UartBridge::GetStatus() {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void UartBridge::ApplyBaudRate() {
    uint32_t baud = pending_baud_.exchange(0);
    if (baud == 0) {
        return;
    }
    uart_set_baudrate(kPort, baud);
    uart_get_baudrate(kPort, &baud);
    ESP_LOGI(TAG, "%lu baud", (unsigned long)baud);
    // Marks where output at the new rate starts on the page
    char note[48];
    int n = snprintf(note, sizeof(note), "%s--- %lu baud ---\n", log_line_start_ ? "" : "\n", (unsigned long)baud);
    Log(note, n);
    std::lock_guard<std::mutex> lock(mutex_);
    status_.baud = baud;
}

void UartBridge::Connected(int fd, const std::string& client) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    // Notice a client that went away without closing (Wi-Fi lost)
    int idle = 10, interval = 5, count = 3;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
    struct timeval timeout = {.tv_sec = kSendTimeoutMs / 1000, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    ESP_LOGI(TAG, "Client connected from %s", client.c_str());
    std::lock_guard<std::mutex> lock(mutex_);
    status_.connected = true;
    status_.client = client;
}

void UartBridge::Disconnected(int& fd) {
    close(fd);
    fd = -1;
    ESP_LOGI(TAG, "Client disconnected");
    std::lock_guard<std::mutex> lock(mutex_);
    status_.connected = false;
    status_.client.clear();
}

void UartBridge::Log(const char* data, size_t length) {
    if (length == 0) {
        return;
    }
    log_.Append(data, length);
    log_line_start_ = data[length - 1] == '\n';
    if (output_callback_) {
        output_callback_();
    }
}

void UartBridge::Run() {
    listen_fd_ = OpenTcpListener(CONFIG_UART_BRIDGE_PORT);
    if (listen_fd_ < 0) {
        ESP_LOGE(TAG, "Cannot listen on port %d, errno %d", CONFIG_UART_BRIDGE_PORT, errno);
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(TAG, "Listening on port %d", CONFIG_UART_BRIDGE_PORT);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.running = true;
    }

    int fd = -1;
    std::string client;
    uint8_t buffer[1024];
    while (true) {
        ApplyBaudRate();

        // Data from the client, or a new client, or the next look at the UART
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_fd_, &fds);
        if (fd >= 0) {
            FD_SET(fd, &fds);
        }
        struct timeval tv = {.tv_sec = 0, .tv_usec = kPollIntervalMs * 1000};
        int ready = select(std::max(fd, listen_fd_) + 1, &fds, nullptr, nullptr, &tv);
        if (ready > 0 && fd >= 0 && FD_ISSET(fd, &fds)) {
            int n = recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                Disconnected(fd);
            } else {
                Send(buffer, n);
            }
        }
        if (ready > 0 && FD_ISSET(listen_fd_, &fds)) {
            std::string new_client;
            int new_fd = AcceptTcpClient(listen_fd_, &new_client);
            if (new_fd >= 0) {
                if (fd >= 0) {
                    ESP_LOGW(TAG, "New client %s replaces %s", new_client.c_str(), client.c_str());
                    Disconnected(fd);
                }
                fd = new_fd;
                client = new_client;
                Connected(fd, client);
            }
        }

        // From the target
        while (true) {
            size_t available = 0;
            if (uart_get_buffered_data_len(kPort, &available) != ESP_OK || available == 0) {
                break;
            }
            int n = uart_read_bytes(kPort, buffer, std::min(available, sizeof(buffer)), 0);
            if (n <= 0) {
                break;
            }
            Log(reinterpret_cast<const char*>(buffer), n);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                status_.rx_bytes += n;
            }
            const uint8_t* p = buffer;
            size_t left = fd >= 0 ? n : 0;
            while (left > 0) {
                int sent = send(fd, p, left, 0);
                if (sent <= 0) {
                    ESP_LOGW(TAG, "Sending to %s failed, errno %d", client.c_str(), errno);
                    Disconnected(fd);
                    break;
                }
                p += sent;
                left -= sent;
            }
        }
    }
}
