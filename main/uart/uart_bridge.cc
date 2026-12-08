#include "uart_bridge.h"
#include "settings.h"
#include "tcp_listener.h"
#include "access_control.h"
#include "wifi_service.h"
#if CONFIG_USB_SERIAL_ENABLE
#include "usb_dap.h"
#endif

#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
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
// The RX interrupt comes when the 128-byte hardware FIFO holds this many
// bytes. The driver's default (120) leaves 8 bytes, 40 us at 2 Mbaud: Wi-Fi
// interrupts delay the UART one more than that and the FIFO overflows (seen
// from 460800 baud on). 32 leaves 1 ms at 921600, which in a loopback test
// lost nothing; at 2 Mbaud and more a few bytes still go missing, the same
// with 64 or with the interrupt on core 1.
static constexpr int kRxFullThreshold = 32;
// How often the UART is read while nothing arrives on the network
static constexpr int kPollIntervalMs = 5;
// A client that takes no data for this long is dropped
static constexpr int64_t kSendTimeoutUs = 5000 * 1000;
// Data for the client that the network has not taken yet: with Wi-Fi pauses
// of a few hundred ms at 921600 baud (90 KB/s), PSRAM when there is some
static constexpr size_t kClientQueuePsramSize = 64 * 1024;
static constexpr size_t kClientQueueInternalSize = 8 * 1024;
static constexpr int64_t kDropLogIntervalUs = 5000 * 1000;
// What the target sent, kept for the admin page
static constexpr size_t kLogPsramSize = 32 * 1024;
static constexpr size_t kLogInternalSize = 4 * 1024;
// Pauses before data from the target, kept for the page: as many as there
// can be in the log with packets of 8 bytes, fewer without PSRAM
static constexpr size_t kGapsPsramCount = kLogPsramSize / 8;
static constexpr size_t kGapsInternalCount = 128;
// When the data came in, for the page's times: one per read of the UART
static constexpr size_t kTimesPsramCount = kLogPsramSize / 16;
static constexpr size_t kTimesInternalCount = 64;
// What was sent to the target, kept for the page
static constexpr size_t kSentPsramSize = 8 * 1024;
static constexpr size_t kSentInternalSize = 1024;
static constexpr size_t kSentPsramCount = 256;
static constexpr size_t kSentInternalCount = 32;

static_assert(CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_UART_BRIDGE_RX_GPIO, "UART bridge TX and RX on the same GPIO");
static_assert(CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_SWD_SWCLK_GPIO && CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_SWD_SWDIO_GPIO &&
                  CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_SWD_NRST_GPIO && CONFIG_UART_BRIDGE_TX_GPIO != CONFIG_BOOT_BUTTON_GPIO,
              "UART bridge TX GPIO used by SWD or the boot button");
static_assert(CONFIG_UART_BRIDGE_RX_GPIO != CONFIG_SWD_SWCLK_GPIO && CONFIG_UART_BRIDGE_RX_GPIO != CONFIG_SWD_SWDIO_GPIO &&
                  CONFIG_UART_BRIDGE_RX_GPIO != CONFIG_SWD_NRST_GPIO && CONFIG_UART_BRIDGE_RX_GPIO != CONFIG_BOOT_BUTTON_GPIO,
              "UART bridge RX GPIO used by SWD or the boot button");

// e.g. "8N1", "7E2", "8N1.5"
static std::string FormatText(int data_bits, char parity, int stop_bits) {
    char text[32];
    if (stop_bits % 10) {
        snprintf(text, sizeof(text), "%d%c%d.%d", data_bits, parity, stop_bits / 10, stop_bits % 10);
    } else {
        snprintf(text, sizeof(text), "%d%c%d", data_bits, parity, stop_bits / 10);
    }
    return text;
}

static uart_word_length_t WordLength(int data_bits) {
    return static_cast<uart_word_length_t>(UART_DATA_5_BITS + (data_bits - 5));
}

static uart_parity_t Parity(char parity) {
    return parity == 'O' ? UART_PARITY_ODD : parity == 'E' ? UART_PARITY_EVEN : UART_PARITY_DISABLE;
}

// Time of one character: start bit, data bits, parity, stop bits
static int64_t CharNs(uint32_t baud, int data_bits, char parity, int stop_bits) {
    int tenths = 10 * (1 + data_bits + (parity == 'N' ? 0 : 1)) + stop_bits;
    return (int64_t)tenths * 100000000LL / baud;
}

static uart_stop_bits_t StopBits(int stop_bits) {
    return stop_bits == 15 ? UART_STOP_BITS_1_5 : stop_bits == 20 ? UART_STOP_BITS_2 : UART_STOP_BITS_1;
}

UartBridge::LineCoding UartBridge::Normalize(uint32_t baud, int data_bits, char parity, int stop_bits) {
    LineCoding coding;
    coding.baud = std::clamp(baud, kMinBaudRate, kMaxBaudRate);
    coding.data_bits = data_bits >= 5 && data_bits <= 8 ? data_bits : 8;
    coding.parity = parity == 'O' || parity == 'E' ? parity : 'N';
    coding.stop_bits = stop_bits == 15 || stop_bits == 20 ? stop_bits : 10;
    return coding;
}

void UartBridge::SetStatus(const LineCoding& coding) {
    status_.baud = coding.baud;
    status_.data_bits = coding.data_bits;
    status_.parity = coding.parity;
    status_.stop_bits = coding.stop_bits;
    status_.format = FormatText(coding.data_bits, coding.parity, coding.stop_bits);
}

void UartBridge::Start() {
    log_.Init(kLogPsramSize, kLogInternalSize);
    log_.InitTimes(kTimesPsramCount, kTimesInternalCount);
    sent_.Init(kSentPsramSize, kSentInternalSize, kSentPsramCount, kSentInternalCount);
    queue_ = static_cast<uint8_t*>(heap_caps_malloc(kClientQueuePsramSize, MALLOC_CAP_SPIRAM));
    queue_size_ = kClientQueuePsramSize;
    if (queue_ == nullptr) {
        queue_ = static_cast<uint8_t*>(heap_caps_malloc(kClientQueueInternalSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        queue_size_ = queue_ != nullptr ? kClientQueueInternalSize : 0;
        if (queue_ == nullptr) {
            ESP_LOGE(TAG, "No memory for the client queue: the TCP client gets nothing");
        }
    }
    gaps_ = static_cast<Gap*>(heap_caps_malloc(kGapsPsramCount * sizeof(Gap), MALLOC_CAP_SPIRAM));
    gaps_size_ = kGapsPsramCount;
    if (gaps_ == nullptr) {
        gaps_ = static_cast<Gap*>(heap_caps_malloc(kGapsInternalCount * sizeof(Gap), MALLOC_CAP_INTERNAL));
        gaps_size_ = gaps_ != nullptr ? kGapsInternalCount : 0;
    }
    Settings settings("uart");
    break_ms_ = std::min<uint32_t>(settings.GetInt("break_ms", kDefaultBreakMs), kMaxBreakMs);
    LineCoding coding = Normalize(settings.GetInt("baud", CONFIG_UART_BRIDGE_BAUD), settings.GetInt("data_bits", 8),
                                  (char)settings.GetInt("parity", 'N'), settings.GetInt("stop_bits", 10));
    uart_config_t config = {};
    config.baud_rate = (int)coding.baud;
    config.data_bits = WordLength(coding.data_bits);
    config.parity = Parity(coding.parity);
    config.stop_bits = StopBits(coding.stop_bits);
    config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;
    esp_err_t err = uart_driver_install(kPort, kRxBufferSize, kTxBufferSize, 0, nullptr, 0);
    if (err == ESP_OK) {
        err = uart_param_config(kPort, &config);
    }
    if (err == ESP_OK) {
        err = uart_set_rx_full_threshold(kPort, kRxFullThreshold);
    }
    // Idle (high) while nothing is connected, instead of picking up noise.
    // Before the pin goes to the UART: a floating RX pin that reads low until
    // the pull-up is on comes in as a byte (0xF0 at 115200 baud).
    gpio_pullup_en(static_cast<gpio_num_t>(CONFIG_UART_BRIDGE_RX_GPIO));
    if (err == ESP_OK) {
        err = uart_set_pin(kPort, CONFIG_UART_BRIDGE_TX_GPIO, CONFIG_UART_BRIDGE_RX_GPIO, UART_PIN_NO_CHANGE,
                           UART_PIN_NO_CHANGE);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART setup failed: %s", esp_err_to_name(err));
        return;
    }
    // Nothing from before the pins were set up
    uart_flush_input(kPort);
    std::string format = FormatText(coding.data_bits, coding.parity, coding.stop_bits);
    char_ns_ = CharNs(coding.baud, coding.data_bits, coding.parity, coding.stop_bits);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        coding_ = coding;
        SetStatus(coding);
    }
    ESP_LOGI(TAG, "TX GPIO%d, RX GPIO%d, %lu baud %s", CONFIG_UART_BRIDGE_TX_GPIO, CONFIG_UART_BRIDGE_RX_GPIO,
             (unsigned long)coding.baud, format.c_str());
    // Core 0: core 1 is kept for the SWD timing (GDB, RTT)
    xTaskCreatePinnedToCore([](void* arg) {
        static_cast<UartBridge*>(arg)->Run();
    }, "uart_bridge", kTaskStackSize, this, kTaskPriority, nullptr, 0);
}

void UartBridge::SetLineCoding(uint32_t baud, int data_bits, char parity, int stop_bits, bool store) {
    if (baud == 0) {
        return;  // "Hang up" (B0 on Linux), not a rate
    }
    LineCoding coding = Normalize(baud, data_bits, parity, stop_bits);
    if (parity != coding.parity || data_bits != coding.data_bits) {
        ESP_LOGW(TAG, "Asked for %d data bits, parity %c: using %d%c", data_bits, parity, coding.data_bits,
                 coding.parity);
    }
    if (store) {
        Settings settings("uart", true);
        settings.SetInt("baud", coding.baud);
        settings.SetInt("data_bits", coding.data_bits);
        settings.SetInt("parity", coding.parity);
        settings.SetInt("stop_bits", coding.stop_bits);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    pending_coding_ = coding;
    coding_pending_ = true;
}

size_t UartBridge::Send(const uint8_t* data, size_t length, SentLog::Source source, bool hex) {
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
    uint32_t join_ms;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.tx_bytes += n;
        join_ms = break_ms_;
    }
    sent_.Add(log_.GetPosition(), source, hex, data, n, join_ms);
    // The USB serial port does not need Wi-Fi
    if (source != SentLog::kUsb) {
        WifiService::GetInstance().NoteActivity();
    }
    if (output_callback_) {
        output_callback_();
    }
    return n;
}

UartBridge::Status UartBridge::GetStatus() {
    std::lock_guard<std::mutex> lock(mutex_);
    Status status = status_;
#if CONFIG_USB_SERIAL_ENABLE
    status.usb_open = UsbDap::IsSerialOpen();
#endif
    return status;
}

void UartBridge::ApplyLineCoding() {
    LineCoding coding;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!coding_pending_) {
            return;
        }
        coding_pending_ = false;
        if (pending_coding_ == coding_) {
            return;  // e.g. a terminal opening the port with the same settings
        }
        coding = pending_coding_;
    }
    uart_set_baudrate(kPort, coding.baud);
    uart_set_word_length(kPort, WordLength(coding.data_bits));
    uart_set_parity(kPort, Parity(coding.parity));
    uart_set_stop_bits(kPort, StopBits(coding.stop_bits));
    char_ns_ = CharNs(coding.baud, coding.data_bits, coding.parity, coding.stop_bits);
    std::string format = FormatText(coding.data_bits, coding.parity, coding.stop_bits);
    ESP_LOGI(TAG, "%lu baud %s", (unsigned long)coding.baud, format.c_str());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        coding_ = coding;
        SetStatus(coding);
        // Where output with the new settings starts, for the page. Not in
        // log_ itself: that holds exactly the bytes from the target.
        notes_.push_back({log_.GetPosition(), std::to_string(coding.baud) + " " + format});
        if (notes_.size() > kMaxNotes) {
            notes_.erase(notes_.begin());
        }
    }
    if (output_callback_) {
        output_callback_();
    }
}

void UartBridge::Clear() {
    sent_.Clear();
    log_.Clear();
    if (output_callback_) {
        output_callback_();
    }
}

std::vector<UartBridge::Note> UartBridge::GetNotes() {
    std::lock_guard<std::mutex> lock(mutex_);
    return notes_;
}

int64_t UartBridge::NoteGap(size_t length) {
    int64_t now = esp_timer_get_time();
    // Since the last data the line was busy with these bytes for a while:
    // a steady stream comes in pieces, with no pause between them
    int64_t busy_us = (int64_t)length * char_ns_ / 1000;
    int64_t idle_us = last_rx_us_ == 0 ? now : now - last_rx_us_ - busy_us;
    // The first byte: after the last read took what was there
    int64_t first_us = last_rx_us_ == 0 ? now - busy_us : std::max(now - busy_us, last_rx_us_);
    last_rx_us_ = now;
    if (idle_us < kMinGapMs * 1000LL || gaps_size_ == 0) {
        return first_us;
    }
    Gap gap = {log_.GetPosition(), (uint32_t)std::min<int64_t>(idle_us / 1000, UINT32_MAX)};
    std::lock_guard<std::mutex> lock(mutex_);
    if (gaps_count_ == gaps_size_) {
        gaps_head_ = (gaps_head_ + 1) % gaps_size_;
        gaps_count_--;
    }
    gaps_[(gaps_head_ + gaps_count_) % gaps_size_] = gap;
    gaps_count_++;
    return first_us;
}

std::vector<UartBridge::Gap> UartBridge::GetGaps(uint64_t since) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Gap> gaps;
    for (size_t i = 0; i < gaps_count_; i++) {
        const Gap& gap = gaps_[(gaps_head_ + i) % gaps_size_];
        if (gap.position >= since) {
            gaps.push_back(gap);
        }
    }
    return gaps;
}

uint32_t UartBridge::GetBreakMs() {
    std::lock_guard<std::mutex> lock(mutex_);
    return break_ms_;
}

void UartBridge::SetBreakMs(uint32_t ms) {
    ms = std::min(ms, kMaxBreakMs);
    Settings("uart", true).SetInt("break_ms", ms);
    std::lock_guard<std::mutex> lock(mutex_);
    break_ms_ = ms;
}

void UartBridge::Forward(int& fd, const std::string& client, const uint8_t* data, size_t length, int64_t time_us) {
    Log(reinterpret_cast<const char*>(data), length, time_us);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.rx_bytes += length;
    }
#if CONFIG_USB_SERIAL_ENABLE
    UsbDap::SerialWrite(data, length);
#endif
    if (fd >= 0) {
        WifiService::GetInstance().NoteActivity();
        Queue(data, length);
        Flush(fd, client);
    }
}

void UartBridge::Queue(const uint8_t* data, size_t length) {
    size_t room = queue_size_ - queue_length_;
    size_t n = std::min(length, room);
    for (size_t i = 0; i < n; i++) {
        queue_[(queue_head_ + queue_length_ + i) % queue_size_] = data[i];
    }
    queue_length_ += n;
    if (n < length) {
        dropped_ += length - n;
        int64_t now = esp_timer_get_time();
        if (now - drop_logged_ >= kDropLogIntervalUs) {
            ESP_LOGW(TAG, "Client too slow: %llu bytes dropped for it", (unsigned long long)dropped_);
            dropped_ = 0;
            drop_logged_ = now;
        }
    }
}

void UartBridge::Flush(int& fd, const std::string& client) {
    while (fd >= 0 && queue_length_ > 0) {
        size_t chunk = std::min(queue_length_, queue_size_ - queue_head_);
        int sent = send(fd, queue_ + queue_head_, chunk, MSG_DONTWAIT);
        if (sent > 0) {
            queue_head_ = (queue_head_ + sent) % queue_size_;
            queue_length_ -= sent;
            stalled_since_ = 0;
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int64_t now = esp_timer_get_time();
            if (stalled_since_ == 0) {
                stalled_since_ = now;
            } else if (now - stalled_since_ >= kSendTimeoutUs) {
                ESP_LOGW(TAG, "%s took no data for %lld s, closing", client.c_str(),
                         (long long)(kSendTimeoutUs / 1000000));
                Disconnected(fd);
            }
            return;
        }
        ESP_LOGW(TAG, "Sending to %s failed, errno %d", client.c_str(), errno);
        Disconnected(fd);
    }
    if (queue_length_ == 0) {
        stalled_since_ = 0;
    }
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
    ESP_LOGI(TAG, "Client connected from %s", client.c_str());
    std::lock_guard<std::mutex> lock(mutex_);
    status_.connected = true;
    status_.client = client;
}

void UartBridge::Disconnected(int& fd) {
    close(fd);
    fd = -1;
    // What the old client did not take is not for the next one
    queue_head_ = 0;
    queue_length_ = 0;
    stalled_since_ = 0;
    ESP_LOGI(TAG, "Client disconnected");
    std::lock_guard<std::mutex> lock(mutex_);
    status_.connected = false;
    status_.client.clear();
}

void UartBridge::Log(const char* data, size_t length, int64_t time_us) {
    if (length == 0) {
        return;
    }
    log_.Append(data, length, time_us);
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
    uint32_t access_generation = 0;
    while (true) {
        ApplyLineCoding();
        // After a change of the access settings
        auto& access = AccessControl::GetInstance();
        if (access.GetGeneration() != access_generation) {
            access_generation = access.GetGeneration();
            if (fd >= 0 && !access.IsAllowed(AccessControl::Service::kUart, client)) {
                ESP_LOGW(TAG, "Client %s no longer allowed, closing", client.c_str());
                Disconnected(fd);
            }
        }

        // Data from the client, or a new client, or room for queued data, or
        // the next look at the UART
        fd_set fds;
        fd_set write_fds;
        FD_ZERO(&fds);
        FD_ZERO(&write_fds);
        FD_SET(listen_fd_, &fds);
        if (fd >= 0) {
            FD_SET(fd, &fds);
            if (queue_length_ > 0) {
                FD_SET(fd, &write_fds);
            }
        }
        struct timeval tv = {.tv_sec = 0, .tv_usec = kPollIntervalMs * 1000};
        int ready = select(std::max(fd, listen_fd_) + 1, &fds, &write_fds, nullptr, &tv);
        // Also notices a client that has taken nothing for too long
        Flush(fd, client);
        if (ready > 0 && fd >= 0 && FD_ISSET(fd, &fds)) {
            int n = recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                Disconnected(fd);
            } else {
                Send(buffer, n, SentLog::kTcp);
            }
        }
        if (ready > 0 && FD_ISSET(listen_fd_, &fds)) {
            std::string new_client;
            int new_fd = AcceptTcpClient(listen_fd_, &new_client);
            if (new_fd >= 0 && !AccessControl::GetInstance().Admit(AccessControl::Service::kUart, new_client)) {
                close(new_fd);
                new_fd = -1;
            }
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

#if CONFIG_USB_SERIAL_ENABLE
        // From the USB serial port: one piece per round, so that a UART slower
        // than the host does not keep the other direction waiting. The host is
        // held back by USB flow control meanwhile.
        size_t usb_length = UsbDap::SerialRead(buffer, sizeof(buffer));
        if (usb_length > 0) {
            Send(buffer, usb_length, SentLog::kUsb);
        }
#endif

        // From the target. When each piece came in: from the first byte of
        // what waits now on, a character time per byte
        bool first = true;
        int64_t first_us = 0;
        size_t offset = 0;
        while (true) {
            size_t available = 0;
            if (uart_get_buffered_data_len(kPort, &available) != ESP_OK || available == 0) {
                break;
            }
            if (first) {
                // All that waits, also what the next reads take: the task
                // may have been held up (writing to a slow UART) meanwhile
                first_us = NoteGap(available);
                first = false;
            }
            int n = uart_read_bytes(kPort, buffer, std::min(available, sizeof(buffer)), 0);
            if (n <= 0) {
                break;
            }
            int64_t time_us = std::min(first_us + (int64_t)offset * char_ns_ / 1000, esp_timer_get_time());
            offset += n;
            Forward(fd, client, buffer, n, time_us);
        }
    }
}
