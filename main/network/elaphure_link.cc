#include "elaphure_link.h"
#include "cmsis_dap.h"
#include "tcp_listener.h"
#include "access_control.h"
#include "wifi_service.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

#define TAG "ElaphureLink"

static constexpr int kTaskStackSize = 6144;
static constexpr int kTaskPriority = 5;
// Handshake: identifier, command, version (u32 each)
static constexpr uint32_t kIdentifier = 0x8a656c70;
static constexpr uint32_t kCommandHandshake = 0;
static constexpr uint32_t kDapVersion = 1;
static constexpr size_t kHandshakeSize = 12;
// Received but not yet a whole command: more means the stream is broken
static constexpr size_t kMaxPending = 8192;
// Replies collected before sending: a segment full of small commands with
// large replies (block reads) would otherwise take hundreds of KB
static constexpr size_t kMaxOut = 4096;
static constexpr int kSendTimeoutS = 5;

static uint32_t GetBe32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

static void PutBe32(uint8_t* p, uint32_t value) {
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

void ElaphureLink::Start() {
    // Core 1 like the GDB server and USB CMSIS-DAP: steadier SWD timing
    xTaskCreatePinnedToCore([](void* arg) {
        static_cast<ElaphureLink*>(arg)->Run();
    }, "elaphurelink", kTaskStackSize, this, kTaskPriority, nullptr, portNUM_PROCESSORS - 1);
}

ElaphureLink::Status ElaphureLink::GetStatus() {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void ElaphureLink::Connected(int fd, const std::string& client) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    // Notice a client that went away without closing (Wi-Fi lost): the probe
    // stays taken from GDB and RTT until then
    int idle = 10, interval = 5, count = 3;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
    // Nor must a client that stops reading (process suspended, PC asleep)
    // block send() for good: keepalive does not help while data is unsent
    struct timeval send_timeout = {.tv_sec = kSendTimeoutS, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
    ESP_LOGI(TAG, "Client connected from %s", client.c_str());
}

void ElaphureLink::Disconnected(int& fd) {
    close(fd);
    fd = -1;
    // Its host session ends with the connection
    CmsisDap::Network().Reset();
    ESP_LOGI(TAG, "Client disconnected");
    std::lock_guard<std::mutex> lock(mutex_);
    status_ = Status();
}

void ElaphureLink::Run() {
    listen_fd_ = OpenTcpListener(CONFIG_ELAPHURELINK_PORT);
    if (listen_fd_ < 0) {
        ESP_LOGE(TAG, "Cannot listen on port %d, errno %d", CONFIG_ELAPHURELINK_PORT, errno);
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(TAG, "Listening on port %d", CONFIG_ELAPHURELINK_PORT);

    auto& dap = CmsisDap::Network();
    int fd = -1;
    std::string client;
    bool handshake_done = false;
    std::vector<uint8_t> pending;  // Received, not processed yet
    std::vector<uint8_t> out;      // Responses to send
    std::vector<uint8_t> response(dap.GetPacketSize());
    uint8_t buffer[1460];
    uint32_t access_generation = 0;
    while (true) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_fd_, &fds);
        if (fd >= 0) {
            FD_SET(fd, &fds);
        }
        // At least once a second, for changes of the access settings
        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        int ready = select(std::max(fd, listen_fd_) + 1, &fds, nullptr, nullptr, &tv);
        auto& access = AccessControl::GetInstance();
        if (access.GetGeneration() != access_generation) {
            access_generation = access.GetGeneration();
            if (fd >= 0 && !access.IsAllowed(AccessControl::Service::kElaphureLink, client)) {
                ESP_LOGW(TAG, "Client %s no longer allowed, closing", client.c_str());
                Disconnected(fd);
            }
        }
        if (ready < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (ready == 0) {
            continue;
        }
        if (FD_ISSET(listen_fd_, &fds)) {
            std::string new_client;
            int new_fd = AcceptTcpClient(listen_fd_, &new_client);
            if (new_fd >= 0 && !access.Admit(AccessControl::Service::kElaphureLink, new_client)) {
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
                handshake_done = false;
                pending.clear();
                Connected(fd, client);
                continue;  // Its data comes with the next select
            }
        }
        if (fd < 0 || !FD_ISSET(fd, &fds)) {
            continue;
        }

        int n = recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) {
            Disconnected(fd);
            continue;
        }
        // Each command is answered: the replies need no call of their own
        WifiService::GetInstance().NoteActivity();
        pending.insert(pending.end(), buffer, buffer + n);

        out.clear();
        size_t pos = 0;
        if (!handshake_done) {
            if (pending.size() < kHandshakeSize) {
                continue;
            }
            uint32_t identifier = GetBe32(pending.data());
            uint32_t command = GetBe32(pending.data() + 4);
            if (identifier != kIdentifier || command != kCommandHandshake) {
                ESP_LOGW(TAG, "%s: not an elaphureLink handshake (0x%08lx 0x%08lx), closing", client.c_str(),
                         (unsigned long)identifier, (unsigned long)command);
                Disconnected(fd);
                continue;
            }
            ESP_LOGI(TAG, "Handshake from %s, proxy version %lu", client.c_str(),
                     (unsigned long)GetBe32(pending.data() + 8));
            out.resize(kHandshakeSize);
            PutBe32(out.data(), kIdentifier);
            PutBe32(out.data() + 4, kCommandHandshake);
            PutBe32(out.data() + 8, kDapVersion);
            pos = kHandshakeSize;
            handshake_done = true;
            std::lock_guard<std::mutex> lock(mutex_);
            status_.connected = true;
            status_.client = client;
        }

        // Every whole command received so far, in order
        bool sent_ok = true;
        while (pos < pending.size()) {
            size_t length = CmsisDap::CommandLength(pending.data() + pos, pending.size() - pos);
            if (length == 0) {
                break;  // The rest comes with the next segment
            }
            size_t response_length = dap.Process(pending.data() + pos, length, response.data());
            out.insert(out.end(), response.begin(), response.begin() + response_length);
            pos += length;
            if (out.size() >= kMaxOut) {
                sent_ok = SendAll(fd, client, out);
                if (!sent_ok) {
                    break;
                }
            }
        }
        if (!sent_ok || !SendAll(fd, client, out)) {
            Disconnected(fd);
            continue;
        }
        pending.erase(pending.begin(), pending.begin() + pos);
        if (pending.size() > kMaxPending) {
            ESP_LOGW(TAG, "%s: %u bytes without a whole command, closing", client.c_str(), (unsigned)pending.size());
            Disconnected(fd);
            continue;
        }
    }
}

bool ElaphureLink::SendAll(int fd, const std::string& client, std::vector<uint8_t>& data) {
    const uint8_t* p = data.data();
    size_t left = data.size();
    while (left > 0) {
        int sent = send(fd, p, left, 0);
        if (sent <= 0) {
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                ESP_LOGW(TAG, "Client %s stopped reading for %d s, closing", client.c_str(), kSendTimeoutS);
            }
            return false;
        }
        p += sent;
        left -= sent;
    }
    data.clear();
    return true;
}
