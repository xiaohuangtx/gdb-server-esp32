#include "rtt_server.h"
#include "probe.h"
#include "tcp_listener.h"
#include "access_control.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <cstring>

#define TAG "RttServer"

static constexpr int kTaskStackSize = 6144;
static constexpr int kTaskPriority = 4;

// "SEGGER RTT" padded with zeros to 16 bytes
static constexpr char kRttId[] = "SEGGER RTT";
static constexpr size_t kIdLength = 16;
static constexpr uint32_t kHeaderSize = 24;      // ID, MaxNumUpBuffers, MaxNumDownBuffers
static constexpr uint32_t kDescriptorSize = 24;  // sName, pBuffer, SizeOfBuffer, WrOff, RdOff, Flags
static constexpr uint32_t kWrOff = 12;
static constexpr uint32_t kRdOff = 16;
static constexpr uint32_t kMaxBuffers = 32;
static constexpr uint32_t kMaxBufferSize = 1024 * 1024;

static constexpr uint32_t kSearchChunk = 1024;
static constexpr int64_t kSearchPauseUs = 1000 * 1000;
static constexpr int64_t kCheckIntervalUs = 1000 * 1000;
static constexpr int kAttachRetryMs = 500;
// Per poll, so the probe is released regularly
static constexpr uint32_t kMaxUpRead = 2048;
static constexpr size_t kMaxDownPending = 4096;
// Up buffer 0 output kept for the admin page
static constexpr size_t kLogPsramSize = 32 * 1024;
static constexpr size_t kLogInternalSize = 4 * 1024;
// The page asks at least every few seconds while it shows the RTT output
static constexpr int64_t kWatchTimeoutUs = 15 * 1000 * 1000;
// Without a client: how soon the page starting to watch is noticed
static constexpr int kIdleWaitMs = 200;

void RttServer::Start() {
    log_.Init(kLogPsramSize, kLogInternalSize);
    // Away from Wi-Fi (core 0) on dual-core chips: steadier SWD timing
    xTaskCreatePinnedToCore([](void* arg) {
        static_cast<RttServer*>(arg)->Run();
    }, "rtt_server", kTaskStackSize, this, kTaskPriority, nullptr, portNUM_PROCESSORS - 1);
}

void RttServer::SetSearchRange(uint32_t start, uint32_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    search_start_ = start;
    search_size_ = size;
    search_changed_ = true;
    ESP_LOGI(TAG, "Search range 0x%08lx, 0x%lx bytes", (unsigned long)start, (unsigned long)size);
}

RttServer::Status RttServer::GetStatus() {
    std::lock_guard<std::mutex> lock(mutex_);
    Status status = status_;
    status.search_start = search_start_;
    status.search_size = search_size_;
    return status;
}

void RttServer::Watch() {
    watch_until_us_ = esp_timer_get_time() + kWatchTimeoutUs;
}

bool RttServer::Send(const uint8_t* data, size_t length, std::string& error) {
    Watch();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!status_.found) {
        error = "还没找到目标的 RTT 控制块";
        return false;
    }
    if (status_.down_size == 0) {
        error = "目标没有 RTT 下行缓冲区";
        return false;
    }
    if (page_pending_.size() + length > kMaxDownPending) {
        error = "目标没有读取 RTT 下行缓冲区，待发送的数据已满";
        return false;
    }
    page_pending_.insert(page_pending_.end(), data, data + length);
    return true;
}

bool RttServer::IsWatched() const {
    return esp_timer_get_time() < watch_until_us_;
}

void RttServer::Run() {
    listen_fd_ = OpenTcpListener(CONFIG_RTT_SERVER_PORT);
    if (listen_fd_ < 0) {
        ESP_LOGE(TAG, "Cannot listen on port %d, errno %d", CONFIG_RTT_SERVER_PORT, errno);
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(TAG, "Listening on port %d", CONFIG_RTT_SERVER_PORT);

    while (true) {
        // The target is left alone until a client connects or the page watches
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_fd_, &fds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = kIdleWaitMs * 1000};
        int fd = -1;
        std::string client;
        if (select(listen_fd_ + 1, &fds, nullptr, nullptr, &tv) > 0) {
            fd = AcceptTcpClient(listen_fd_, &client);
            if (fd >= 0 && !AccessControl::GetInstance().Admit(AccessControl::Service::kRtt, client)) {
                close(fd);
                fd = -1;
            }
        }
        if (fd >= 0 || IsWatched()) {
            Serve(fd, client);
        }
    }
}

void RttServer::Connected(int fd, const std::string& client) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int idle = 10, interval = 5, count = 3;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
    ESP_LOGI(TAG, "Client connected from %s", client.c_str());
    down_pending_.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    status_.connected = true;
    status_.client = client;
}

void RttServer::Disconnected(int& fd) {
    close(fd);
    fd = -1;
    down_pending_.clear();
    ESP_LOGI(TAG, "Client disconnected");
    std::lock_guard<std::mutex> lock(mutex_);
    status_.connected = false;
    status_.client.clear();
}

void RttServer::Serve(int fd, std::string client) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_ = Status();
        status_.active = true;
        search_changed_ = true;  // Start from the beginning
        page_pending_.clear();
    }
    found_ = false;
    next_search_us_ = 0;
    down_pending_.clear();
    if (fd >= 0) {
        Connected(fd, client);
    }

    auto& probe = Probe::GetInstance();
    int64_t last_check = 0;
    std::string up_data;
    // Until the client is gone and the page has stopped watching
    while (fd >= 0 || IsWatched()) {
        // Data from the client, or a new client, or the next poll
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_fd_, &fds);
        if (fd >= 0) {
            FD_SET(fd, &fds);
        }
        struct timeval tv = {.tv_sec = 0, .tv_usec = CONFIG_RTT_POLL_INTERVAL_MS * 1000};
        int ready = select(std::max(fd, listen_fd_) + 1, &fds, nullptr, nullptr, &tv);
        if (ready > 0 && fd >= 0 && FD_ISSET(fd, &fds)) {
            uint8_t buffer[256];
            int n = recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                Disconnected(fd);
            } else {
                // Dropped if the target does not read its down buffer
                size_t room = kMaxDownPending - std::min(kMaxDownPending, down_pending_.size());
                down_pending_.insert(down_pending_.end(), buffer, buffer + std::min<size_t>(n, room));
            }
        }
        if (ready > 0 && FD_ISSET(listen_fd_, &fds)) {
            std::string new_client;
            int new_fd = AcceptTcpClient(listen_fd_, &new_client);
            if (new_fd >= 0 && !AccessControl::GetInstance().Admit(AccessControl::Service::kRtt, new_client)) {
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

        // From the admin page, after what the client sent; the rest waits
        {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t room = kMaxDownPending - std::min(kMaxDownPending, down_pending_.size());
            size_t n = std::min(room, page_pending_.size());
            down_pending_.insert(down_pending_.end(), page_pending_.begin(), page_pending_.begin() + n);
            page_pending_.erase(page_pending_.begin(), page_pending_.begin() + n);
        }

        // After a change of the access settings
        auto& access = AccessControl::GetInstance();
        if (access.GetGeneration() != access_generation_) {
            access_generation_ = access.GetGeneration();
            if (fd >= 0 && !access.IsAllowed(AccessControl::Service::kRtt, client)) {
                ESP_LOGW(TAG, "Client %s no longer allowed, closing", client.c_str());
                Disconnected(fd);
            }
        }

        bool attached = true;
        up_data.clear();
        {
            std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
            {
                std::lock_guard<std::mutex> status_lock(mutex_);
                if (search_changed_) {
                    search_changed_ = false;
                    found_ = false;
                    search_pos_ = search_start_;
                    next_search_us_ = 0;
                    status_.found = false;
                }
            }
            if (!probe.Attach()) {
                attached = false;
            } else if (!found_) {
                if (!Search()) {
                    continue;
                }
            } else {
                int64_t now = esp_timer_get_time();
                bool ok = true;
                if (now - last_check > kCheckIntervalUs) {
                    last_check = now;
                    if (!CheckControlBlock()) {
                        ok = false;
                    }
                }
                ok = ok && PollUp(up_data) && PollDown();
                if (!ok) {
                    Lost();
                }
            }
        }
        if (!attached) {
            vTaskDelay(pdMS_TO_TICKS(kAttachRetryMs));
            continue;
        }
        if (up_data.empty()) {
            continue;
        }
        Log(up_data.data(), up_data.size());
        // Outside the probe lock: a slow client must not hold up GDB
        const char* p = up_data.data();
        size_t left = fd >= 0 ? up_data.size() : 0;
        while (left > 0) {
            int n = send(fd, p, left, 0);
            if (n <= 0) {
                Disconnected(fd);
                break;
            }
            p += n;
            left -= n;
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_ = Status();
    }
    found_ = false;
}

void RttServer::Log(const char* data, size_t length) {
    if (length == 0) {
        return;
    }
    log_.Append(data, length);
    log_line_start_ = data[length - 1] == '\n';
    if (output_callback_) {
        output_callback_();
    }
}

bool RttServer::Search() {
    int64_t now = esp_timer_get_time();
    if (now < next_search_us_) {
        return false;
    }
    uint32_t start, size;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        start = search_start_;
        size = search_size_;
    }
    uint32_t end = start + size;
    if (search_pos_ < start || search_pos_ >= end) {
        search_pos_ = start;
    }
    // Overlaps the next chunk by the ID length, for an ID across the boundary
    uint32_t length = std::min<uint32_t>(kSearchChunk + kIdLength, end - search_pos_);
    uint8_t chunk[kSearchChunk + kIdLength];
    auto& probe = Probe::GetInstance();
    if (!probe.GetDap().ReadMemory(search_pos_, chunk, length)) {
        if (!probe.GetDap().LastFailedWithFault()) {
            probe.OnError();
            return false;
        }
        // No memory there (range larger than the RAM): skip the chunk
        length = 0;
    }
    for (uint32_t i = 0; i + kIdLength <= length; i++) {
        if (chunk[i] == 'S' && memcmp(chunk + i, kRttId, sizeof(kRttId)) == 0 &&
            ReadControlBlock(search_pos_ + i)) {
            return true;
        }
    }
    search_pos_ += kSearchChunk;
    if (search_pos_ >= end) {
        search_pos_ = start;
        next_search_us_ = now + kSearchPauseUs;
    }
    return false;
}

bool RttServer::ReadControlBlock(uint32_t address) {
    auto& dap = Probe::GetInstance().GetDap();
    uint32_t header[kHeaderSize / 4];
    if (!dap.ReadBlock32(address, header, kHeaderSize / 4)) {
        return false;
    }
    uint32_t max_up = header[4];
    uint32_t max_down = header[5];
    if (max_up == 0 || max_up > kMaxBuffers || max_down > kMaxBuffers) {
        return false;
    }
    uint32_t descriptor[kDescriptorSize / 4];
    up_ = Channel();
    up_.descriptor = address + kHeaderSize;
    if (!dap.ReadBlock32(up_.descriptor, descriptor, kDescriptorSize / 4)) {
        return false;
    }
    up_.buffer = descriptor[1];
    up_.size = descriptor[2];
    if (up_.buffer == 0 || up_.size == 0 || up_.size > kMaxBufferSize) {
        return false;
    }
    down_ = Channel();
    if (max_down > 0) {
        down_.descriptor = address + kHeaderSize + max_up * kDescriptorSize;
        if (!dap.ReadBlock32(down_.descriptor, descriptor, kDescriptorSize / 4)) {
            return false;
        }
        if (descriptor[1] != 0 && descriptor[2] != 0 && descriptor[2] <= kMaxBufferSize) {
            down_.buffer = descriptor[1];
            down_.size = descriptor[2];
        }
    }
    found_ = true;
    address_ = address;
    if (address != noted_address_) {
        // Marks where the output of this control block starts on the page
        noted_address_ = address;
        char note[64];
        int n = snprintf(note, sizeof(note), "%s--- RTT control block at 0x%08lx ---\n",
                         log_line_start_ ? "" : "\n", (unsigned long)address);
        Log(note, n);
    }
    ESP_LOGI(TAG, "Control block at 0x%08lx: up 0 %lu bytes, down 0 %lu bytes", (unsigned long)address,
             (unsigned long)up_.size, (unsigned long)down_.size);
    std::lock_guard<std::mutex> lock(mutex_);
    status_.found = true;
    status_.address = address;
    status_.up_size = up_.size;
    status_.down_size = down_.size;
    return true;
}

bool RttServer::CheckControlBlock() {
    uint8_t id[kIdLength];
    if (!Probe::GetInstance().GetDap().ReadMemory(address_, id, sizeof(id))) {
        Probe::GetInstance().OnError();
        return false;
    }
    return memcmp(id, kRttId, sizeof(kRttId)) == 0;
}

void RttServer::Lost() {
    if (found_) {
        ESP_LOGI(TAG, "Control block gone, searching again");
    }
    found_ = false;
    next_search_us_ = 0;
    noted_address_ = 0;  // Probably a target reset: note it again when found
    std::lock_guard<std::mutex> lock(mutex_);
    search_pos_ = search_start_;
    status_.found = false;
}

bool RttServer::PollUp(std::string& data) {
    auto& probe = Probe::GetInstance();
    auto& dap = probe.GetDap();
    uint32_t offsets[2];  // WrOff, RdOff
    if (!dap.ReadBlock32(up_.descriptor + kWrOff, offsets, 2)) {
        probe.OnError();
        return false;
    }
    uint32_t write = offsets[0];
    uint32_t read = offsets[1];
    if (write >= up_.size || read >= up_.size) {
        return false;  // Not a control block (any more)
    }
    if (write == read) {
        return true;
    }
    // Up to the end of the buffer first, the wrapped part on the next poll
    uint32_t available = write > read ? write - read : up_.size - read;
    uint32_t length = std::min(available, kMaxUpRead);
    data.resize(length);
    if (!dap.ReadMemory(up_.buffer + read, reinterpret_cast<uint8_t*>(data.data()), length)) {
        probe.OnError();
        return false;
    }
    read = (read + length) % up_.size;
    if (!dap.Write32(up_.descriptor + kRdOff, read)) {
        probe.OnError();
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    status_.up_bytes += length;
    return true;
}

bool RttServer::PollDown() {
    if (down_pending_.empty() || down_.size == 0) {
        return true;
    }
    auto& probe = Probe::GetInstance();
    auto& dap = probe.GetDap();
    uint32_t offsets[2];  // WrOff, RdOff
    if (!dap.ReadBlock32(down_.descriptor + kWrOff, offsets, 2)) {
        probe.OnError();
        return false;
    }
    uint32_t write = offsets[0];
    uint32_t read = offsets[1];
    if (write >= down_.size || read >= down_.size) {
        return false;
    }
    // One byte stays free so that full and empty differ
    uint32_t free_space = read > write ? read - write - 1 : down_.size - write + read - 1;
    uint32_t length = std::min<uint32_t>(free_space, down_pending_.size());
    uint32_t done = 0;
    while (done < length) {
        uint32_t n = std::min(length - done, down_.size - write);
        if (!dap.WriteMemory(down_.buffer + write, down_pending_.data() + done, n)) {
            probe.OnError();
            return false;
        }
        write = (write + n) % down_.size;
        done += n;
    }
    if (done > 0) {
        if (!dap.Write32(down_.descriptor + kWrOff, write)) {
            probe.OnError();
            return false;
        }
        down_pending_.erase(down_pending_.begin(), down_pending_.begin() + done);
        std::lock_guard<std::mutex> lock(mutex_);
        status_.down_bytes += done;
    }
    return true;
}
