#include "gdb_server.h"
#include "probe.h"
#include "fault_analyzer.h"
#include "fault_monitor.h"
#include "rtt_server.h"
#include "encoding.h"
#include "settings.h"
#include "tcp_listener.h"
#include "access_control.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <fcntl.h>

#include <array>
#include <cstring>

#define TAG "GdbServer"

static constexpr int kTaskStackSize = 8192;
static constexpr int kTaskPriority = 5;
// How often a running target is checked for a halt
static constexpr int kPollIntervalMs = 10;
// Read-only sessions besides the primary one. A further one replaces the
// oldest (e.g. one left over after Wi-Fi dropped it).
static constexpr size_t kMaxWatchSessions = 2;
// A client whose connection stopped taking data (Wi-Fi gone, laptop asleep)
// for this long is dropped: replies are often sent with the probe locked, so
// a blocked send() would hold up RTT, the web page and USB with it
static constexpr int kSendTimeoutS = 10;
// Memory read per piece for qCRC
static constexpr uint32_t kCrcChunk = 1024;

// Register numbers in target.xml / g packet. 0-18 are also the core register
// selectors (r0-r12, sp, lr, pc, xpsr, msp, psp).
static constexpr int kGdbXpsr = 16;
static constexpr int kGdbPsp = 18;
static constexpr int kGdbPrimask = 19;
static constexpr int kGdbControl = 22;
static constexpr int kGdbD0 = 23;
static constexpr int kGdbD15 = 38;
static constexpr int kGdbFpscr = 39;
static constexpr int kCoreRegisterCount = 23;
static constexpr int kFpuRegisterCount = 40;

static constexpr uint16_t kBkptInstruction = 0xBE00;

static constexpr int kSigInt = 2;
static constexpr int kSigTrap = 5;
static constexpr int kSigSegv = 11;
// DHCSR.S_LOCKUP
static constexpr uint32_t kSLockup = 1 << 19;
// Console output per "O" packet
static constexpr size_t kOutputChunk = 512;

static std::string Hex32(uint32_t value) {
    return HexEncode(reinterpret_cast<const uint8_t*>(&value), 4);
}

static uint32_t ParseHex(const char*& p) {
    uint32_t value = 0;
    while (HexDigit(*p) >= 0) {
        value = (value << 4) | HexDigit(*p++);
    }
    return value;
}

// "addr,length" followed by "end" (':' or '\0'). Returns the position after it.
static const char* ParseAddressLength(const char* p, uint32_t* addr, uint32_t* length) {
    *addr = ParseHex(p);
    if (*p != ',') {
        return nullptr;
    }
    p++;
    *length = ParseHex(p);
    return p;
}

void GdbServer::Start() {
    Settings settings("gdb");
    incremental_ = settings.GetBool("incremental", true);
    fault_catch_ = settings.GetBool("faultcatch", true);
    // Away from Wi-Fi (core 0) on dual-core chips: steadier SWD timing
    xTaskCreatePinnedToCore([](void* arg) {
        static_cast<GdbServer*>(arg)->Run();
    }, "gdb_server", kTaskStackSize, this, kTaskPriority, nullptr, portNUM_PROCESSORS - 1);
}

GdbServer::Status GdbServer::GetStatus() {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_;
}

void GdbServer::Run() {
    listen_fd_ = OpenTcpListener(CONFIG_GDB_SERVER_PORT);
    if (listen_fd_ < 0) {
        ESP_LOGE(TAG, "Cannot listen on port %d, errno %d", CONFIG_GDB_SERVER_PORT, errno);
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(TAG, "Listening on port %d", CONFIG_GDB_SERVER_PORT);

    std::string packet;
    packet.reserve(GdbConnection::kMaxPacketSize + 64);
    int64_t last_poll = 0;
    while (true) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_fd_, &fds);
        int max_fd = listen_fd_;
        bool buffered = false;
        for (auto& session : sessions_) {
            int fd = session->connection.GetFd();
            FD_SET(fd, &fds);
            max_fd = std::max(max_fd, fd);
            buffered = buffered || session->connection.HasBufferedData();
        }
        // A running target is checked for a halt every kPollIntervalMs;
        // otherwise once a second, for changes of the access settings
        struct timeval tv = {.tv_sec = 0, .tv_usec = buffered ? 0 : kPollIntervalMs * 1000};
        if (!buffered && !running_) {
            tv = {.tv_sec = 1, .tv_usec = 0};
        }
        int ready = select(max_fd + 1, &fds, nullptr, nullptr, &tv);
        if (ready < 0) {
            ESP_LOGW(TAG, "select failed, errno %d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        // Sessions with data, taken before AcceptClients may close one
        std::vector<Session*> readable;
        for (auto& session : sessions_) {
            if ((ready > 0 && FD_ISSET(session->connection.GetFd(), &fds)) || session->connection.HasBufferedData()) {
                readable.push_back(session.get());
            }
        }
        if (ready > 0 && FD_ISSET(listen_fd_, &fds)) {
            AcceptClients();
        }
        for (Session* session : readable) {
            // A session handled before may have closed it, by taking over
            if (HasSession(session) && !ServeSession(*session, packet)) {
                CloseSession(session);
            }
        }

        CheckAccess();

        int64_t now = esp_timer_get_time();
        if (running_ && now - last_poll >= kPollIntervalMs * 1000) {
            last_poll = now;
            connection_ = &primary_->connection;
            PollTarget();
        }
        UpdateStatus();
    }
}

void GdbServer::AcceptClients() {
    while (true) {
        std::string client;
        int fd = AcceptTcpClient(listen_fd_, &client);
        if (fd < 0) {
            return;
        }
        if (!AccessControl::GetInstance().Admit(AccessControl::Service::kGdb, client)) {
            close(fd);
            continue;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        // Notice a client that went away without closing (Wi-Fi lost)
        int idle = 10, interval = 5, count = 3;
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
        struct timeval send_timeout = {.tv_sec = kSendTimeoutS, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));

        sessions_.push_back(std::make_unique<Session>(fd, client));
        Session& session = *sessions_.back();
        // Its first packet decides (ServeSession): a watch request makes it a
        // watch session, anything else halts the target and takes control if
        // nobody has it, else leaves it read-only
        session.pending = true;
        if (primary_ == nullptr) {
            ESP_LOGI(TAG, "GDB connected from %s", client.c_str());
        } else {
            ESP_LOGI(TAG, "GDB connected from %s, read-only while %s has control", client.c_str(),
                     primary_->client.c_str());
        }
        size_t watchers = sessions_.size() - (primary_ != nullptr ? 1 : 0);
        if (watchers > kMaxWatchSessions) {
            for (auto& other : sessions_) {
                if (!other->primary) {
                    ESP_LOGW(TAG, "Too many GDB connections, closing the one from %s", other->client.c_str());
                    CloseSession(other.get());
                    break;
                }
            }
        }
    }
}

void GdbServer::StartPrimary(Session& session) {
    if (primary_ != nullptr) {
        ESP_LOGW(TAG, "GDB from %s takes over from %s", session.client.c_str(), primary_->client.c_str());
        CloseSession(primary_);
    }
    session.primary = true;
    primary_ = &session;
    running_ = false;
    interrupted_ = false;
    in_fault_ = false;
    sw_breakpoints_.clear();

    // GDB reads the registers right after connecting: the core must be halted
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    has_fpu_ = false;
    if (probe.Attach()) {
        if (!probe.GetCore().Halt()) {
            probe.OnError();
        }
        has_fpu_ = probe.GetCore().HasFpu();
    }
    // Under the mutex: the admin page cannot start it again meanwhile
    FaultMonitor::GetInstance().OnGdbConnected();
    probe.SetFaultCatch(fault_catch_);
}

void GdbServer::EndPrimary() {
    auto& probe = Probe::GetInstance();
    {
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        if (probe.Attach()) {
            for (auto& [addr, original] : sw_breakpoints_) {
                RestoreSwBreakpoint(addr, original);
            }
            FlashAbort();
        }
        // Also turns fault catch off while not connected
        probe.Detach();
    }
    ResetFlashLoader();
    sw_breakpoints_.clear();
    running_ = false;
    primary_ = nullptr;
}

void GdbServer::CloseSession(Session* session) {
    if (session == primary_) {
        EndPrimary();
    }
    if (current_ == session) {
        current_ = nullptr;
    }
    ESP_LOGI(TAG, "GDB from %s disconnected", session->client.c_str());
    if (connection_ == &session->connection) {
        connection_ = nullptr;
    }
    close(session->connection.GetFd());
    for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
        if (it->get() == session) {
            sessions_.erase(it);
            break;
        }
    }
}

void GdbServer::CheckAccess() {
    auto& access = AccessControl::GetInstance();
    uint32_t generation = access.GetGeneration();
    if (generation == access_generation_) {
        return;
    }
    access_generation_ = generation;
    std::vector<Session*> refused;
    for (auto& session : sessions_) {
        if (!access.IsAllowed(AccessControl::Service::kGdb, session->client)) {
            refused.push_back(session.get());
        }
    }
    for (Session* session : refused) {
        ESP_LOGW(TAG, "GDB from %s no longer allowed, closing", session->client.c_str());
        CloseSession(session);
    }
}

bool GdbServer::HasSession(const Session* session) const {
    for (auto& other : sessions_) {
        if (other.get() == session) {
            return true;
        }
    }
    return false;
}

void GdbServer::UpdateStatus() {
    Status status;
    status.connected = primary_ != nullptr;
    status.client = primary_ != nullptr ? primary_->client : "";
    status.running = running_;
    status.watchers = sessions_.size() - (primary_ != nullptr ? 1 : 0);
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_ = status;
}

// Monitor commands that only show something: a watch session may send them
static bool IsReadOnlyMonitor(const std::string& packet) {
    std::string hex = packet.substr(strlen("qRcmd,"));
    std::string command(hex.size() / 2, '\0');
    command.resize(HexDecode(hex.data(), hex.size(), reinterpret_cast<uint8_t*>(command.data()), command.size()));
    return command == "help" || command == "info" || command == "rtt" || command == "speed" ||
           command == "incremental" || command == "faultcatch";
}

// First packet of a client asking to watch: qSupported with "gdbs-watch+"
static bool IsWatchRequest(const std::string& packet) {
    if (packet.rfind("qSupported", 0) != 0) {
        return false;
    }
    size_t pos = packet.find("gdbs-watch+");
    if (pos == std::string::npos) {
        return false;
    }
    char before = packet[pos - 1];
    size_t end = pos + strlen("gdbs-watch+");
    return (before == ':' || before == ';') && (end == packet.size() || packet[end] == ';');
}

// What only the primary session may do: a watch session sending it takes over
static bool IsControlPacket(const std::string& packet) {
    switch (packet.empty() ? '\0' : packet[0]) {
        case 'c':
        case 'C':
        case 's':
        case 'S':
        case 'Z':
        case 'z':
        case 'G':
        case 'P':
        case 'R':
            return true;
        case 'v':
            return packet.rfind("vCont;", 0) == 0 || packet.rfind("vFlash", 0) == 0;
        case 'q':
            return packet.rfind("qRcmd,", 0) == 0 && !IsReadOnlyMonitor(packet);
        default:
            return false;
    }
}

bool GdbServer::ServeSession(Session& session, std::string& packet) {
    connection_ = &session.connection;
    current_ = &session;
    GdbConnection::Event event = session.connection.Read(packet, 0);
    if (event == GdbConnection::Event::kClosed) {
        return false;
    }
    if (event == GdbConnection::Event::kTimeout) {
        return true;
    }
    if (session.pending) {
        session.pending = false;
        session.watch = event == GdbConnection::Event::kPacket && IsWatchRequest(packet);
        if (session.watch) {
            ESP_LOGI(TAG, "GDB from %s watches, the target keeps running", session.client.c_str());
        } else if (primary_ == nullptr) {
            StartPrimary(session);
            connection_ = &session.connection;
        } else {
            ESP_LOGI(TAG, "GDB from %s is read-only while %s has control", session.client.c_str(),
                     primary_->client.c_str());
        }
    }
    switch (event) {
        case GdbConnection::Event::kClosed:
        case GdbConnection::Event::kTimeout:
            return true;
        case GdbConnection::Event::kInterrupt:
            // A watch session's GDB believes the target is stopped: it has
            // nothing to interrupt
            if (session.primary && running_) {
                auto& probe = Probe::GetInstance();
                bool halted;
                {
                    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
                    halted = probe.Attach() && probe.GetCore().Halt();
                    if (!halted) {
                        probe.OnError();
                    }
                }
                if (!halted) {
                    // No stop reply: GDB would take the target as halted.
                    // It still runs; GDB may interrupt again.
                    ESP_LOGW(TAG, "Halting the target failed");
                    Output("Halting the target failed\n");
                    return true;
                }
                running_ = false;
                interrupted_ = true;
                SendStopReply(true);
            }
            return true;
        case GdbConnection::Event::kPacket:
            break;
    }
    if (!session.primary) {
        if (!IsControlPacket(packet)) {
            return HandleWatchPacket(packet);
        }
        StartPrimary(session);
        connection_ = &session.connection;
    }
    if (running_) {
        // Only the interrupt is expected while running
        ESP_LOGW(TAG, "Ignoring packet while running: %.16s", packet.c_str());
        return true;
    }
    return HandlePacket(packet);
}

bool GdbServer::HandleWatchPacket(std::string& packet) {
    switch (packet.empty() ? '\0' : packet[0]) {
        case '?':
            // Its GDB reads memory only while it believes the target stopped
            connection_->Send("S05");
            return true;
        case 'g':
            connection_->Send(ReadWatchRegisters());
            return true;
        case 'p': {
            const char* p = packet.c_str() + 1;
            int number = ParseHex(p);
            if (number >= GetRegisterCount()) {
                connection_->Send("E01");
                return true;
            }
            size_t offset = GetRegisterOffset(number);
            connection_->Send(ReadWatchRegisters().substr(offset, GetRegisterOffset(number + 1) - offset));
            return true;
        }
        default:
            // Memory and queries are served as for the primary session
            return HandlePacket(packet);
    }
}

void GdbServer::Fail() {
    Probe::GetInstance().OnError();
    connection_->Send("E01");
}

void GdbServer::Output(const std::string& text) {
    for (size_t pos = 0; pos < text.size(); pos += kOutputChunk) {
        size_t length = std::min(kOutputChunk, text.size() - pos);
        connection_->Send("O" + HexEncode(reinterpret_cast<const uint8_t*>(text.data() + pos), length));
    }
}

bool GdbServer::HandlePacket(std::string& packet) {
    auto& probe = Probe::GetInstance();
    const char* p = packet.c_str();
    switch (packet.empty() ? '\0' : packet[0]) {
        case '?':
            SendStopReply();
            return true;

        case 'g': {
            std::string registers = ReadAllRegisters();
            if (registers.empty()) {
                Fail();
            } else {
                connection_->Send(registers);
            }
            return true;
        }
        case 'G':
            if (WriteAllRegisters(packet.substr(1))) {
                connection_->Send("OK");
            } else {
                Fail();
            }
            return true;
        case 'p': {
            p++;
            std::string value = ReadOneRegister(ParseHex(p));
            if (value.empty()) {
                connection_->Send("E01");
            } else {
                connection_->Send(value);
            }
            return true;
        }
        case 'P': {
            p++;
            int number = ParseHex(p);
            if (*p != '=') {
                connection_->Send("E01");
            } else if (WriteOneRegister(number, p + 1)) {
                connection_->Send("OK");
            } else {
                Fail();
            }
            return true;
        }

        case 'm': {
            uint32_t addr, length;
            if (ParseAddressLength(p + 1, &addr, &length) == nullptr) {
                connection_->Send("E01");
                return true;
            }
            length = std::min<uint32_t>(length, (GdbConnection::kMaxPacketSize - 4) / 2);
            std::vector<uint8_t> data(length);
            std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
            if (!probe.Attach() || !probe.GetDap().ReadMemory(addr, data.data(), length)) {
                Fail();
            } else {
                HideSwBreakpoints(addr, data.data(), length);
                connection_->Send(HexEncode(data.data(), length));
            }
            return true;
        }
        case 'M':
        case 'X': {
            uint32_t addr, length;
            const char* end = ParseAddressLength(p + 1, &addr, &length);
            if (end == nullptr || *end != ':') {
                connection_->Send("E01");
                return true;
            }
            size_t data_start = end + 1 - packet.c_str();
            // The packet holds at least a character per byte: a larger length
            // is a broken packet, and allocating it could exhaust the heap
            if (length > packet.size() - data_start) {
                connection_->Send("E01");
                return true;
            }
            std::vector<uint8_t> data(length);
            if (packet[0] == 'M') {
                if (HexDecode(packet.c_str() + data_start, packet.size() - data_start, data.data(), length) != length) {
                    connection_->Send("E01");
                    return true;
                }
            } else {
                GdbConnection::Unescape(packet, data_start);
                if (packet.size() - data_start != length) {
                    connection_->Send("E01");
                    return true;
                }
                memcpy(data.data(), packet.data() + data_start, length);
            }
            if (length == 0) {
                connection_->Send("OK");  // GDB probing for X support
                return true;
            }
            std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
            KeepSwBreakpoints(addr, data.data(), length);
            if (!probe.Attach() || !probe.GetDap().WriteMemory(addr, data.data(), length)) {
                Fail();
            } else {
                connection_->Send("OK");
            }
            return true;
        }

        case 'c':
        case 's':
            Continue(packet[0] == 's', packet.size() > 1 ? p + 1 : nullptr);
            return true;
        case 'C':
        case 'S': {
            // Signal ignored; optional ";addr" after it
            const char* address = strchr(p, ';');
            Continue(packet[0] == 'S', address ? address + 1 : nullptr);
            return true;
        }

        case 'Z':
        case 'z':
            HandleBreakpoint(packet);
            return true;

        case 'q':
        case 'Q':
            return HandleQuery(packet);
        case 'v':
            return HandleV(packet);

        case 'H':
        case 'T':
        case '!':
            connection_->Send("OK");
            return true;
        case 'D':
            connection_->Send("OK");
            return false;
        case 'k':
            return false;
        case 'R': {
            std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
            probe.Reset(true);
            return true;
        }
        default:
            connection_->Send("");
            return true;
    }
}

bool GdbServer::HandleQuery(const std::string& packet) {
    if (packet.rfind("qSupported", 0) == 0) {
        char size[16];
        snprintf(size, sizeof(size), "%x", (unsigned)GdbConnection::kMaxPacketSize);
        std::string features = std::string("PacketSize=") + size +
                               ";QStartNoAckMode+;qXfer:features:read+;vContSupported+";
        std::lock_guard<std::recursive_mutex> lock(Probe::GetInstance().GetMutex());
        if (Probe::GetInstance().GetFlash() != nullptr) {
            features += ";qXfer:memory-map:read+";
        }
        if (current_ != nullptr && current_->watch) {
            features += primary_ != nullptr ? ";gdbs-watch+;gdbs-control=1" : ";gdbs-watch+;gdbs-control=0";
        }
        connection_->Send(features);
    } else if (packet == "QStartNoAckMode") {
        connection_->Send("OK");
        connection_->SetNoAck(true);
    } else if (packet.rfind("qXfer:features:read:target.xml:", 0) == 0) {
        SendXfer(TargetXml(), packet.substr(strlen("qXfer:features:read:target.xml:")));
    } else if (packet.rfind("qXfer:memory-map:read::", 0) == 0) {
        SendXfer(MemoryMapXml(), packet.substr(strlen("qXfer:memory-map:read::")));
    } else if (packet.rfind("qRcmd,", 0) == 0) {
        std::string hex = packet.substr(6);
        std::string command(hex.size() / 2, '\0');
        command.resize(HexDecode(hex.data(), hex.size(), reinterpret_cast<uint8_t*>(command.data()), command.size()));
        HandleMonitor(command);
    } else if (packet.rfind("qCRC:", 0) == 0) {
        uint32_t addr, length, crc;
        if (ParseAddressLength(packet.c_str() + strlen("qCRC:"), &addr, &length) == nullptr) {
            connection_->Send("E01");
        } else if (!ReadMemoryCrc(addr, length, &crc)) {
            Fail();
        } else {
            char reply[16];
            snprintf(reply, sizeof(reply), "C%08lx", (unsigned long)crc);
            connection_->Send(reply);
        }
    } else if (packet == "qAttached") {
        connection_->Send("1");
    } else if (packet.rfind("qSymbol", 0) == 0) {
        connection_->Send("OK");
    } else {
        connection_->Send("");
    }
    return true;
}

bool GdbServer::HandleV(std::string& packet) {
    if (packet == "vCont?") {
        connection_->Send("vCont;c;C;s;S;t");
    } else if (packet.rfind("vCont;", 0) == 0) {
        // All-stop with one thread: the first action applies
        char action = packet.size() > 6 ? packet[6] : 'c';
        if (action == 's' || action == 'S') {
            Continue(true, nullptr);
        } else if (action == 'c' || action == 'C') {
            Continue(false, nullptr);
        } else {
            connection_->Send("OK");
        }
    } else if (packet.rfind("vFlashErase:", 0) == 0) {
        uint32_t addr, length;
        if (ParseAddressLength(packet.c_str() + strlen("vFlashErase:"), &addr, &length) == nullptr) {
            connection_->Send("E01");
        } else {
            connection_->Send(FlashErase(addr, length) ? "OK" : "E01");
        }
    } else if (packet.rfind("vFlashWrite:", 0) == 0) {
        const char* p = packet.c_str() + strlen("vFlashWrite:");
        uint32_t addr = ParseHex(p);
        if (*p != ':') {
            connection_->Send("E01");
            return true;
        }
        size_t data_start = p + 1 - packet.c_str();
        GdbConnection::Unescape(packet, data_start);
        bool ok = FlashWrite(addr, reinterpret_cast<const uint8_t*>(packet.data()) + data_start,
                             packet.size() - data_start);
        connection_->Send(ok ? "OK" : "E01");
    } else if (packet == "vFlashDone") {
        connection_->Send(FlashDone() ? "OK" : "E01");
    } else if (packet.rfind("vKill", 0) == 0) {
        connection_->Send("OK");
    } else {
        connection_->Send("");
    }
    return true;
}

void GdbServer::HandleBreakpoint(const std::string& packet) {
    bool insert = packet[0] == 'Z';
    const char* p = packet.c_str() + 1;
    int type = ParseHex(p);
    if (*p != ',') {
        connection_->Send("E01");
        return;
    }
    uint32_t addr, kind;
    if (ParseAddressLength(p + 1, &addr, &kind) == nullptr) {
        connection_->Send("E01");
        return;
    }

    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    if (!probe.Attach()) {
        Fail();
        return;
    }
    auto& core = probe.GetCore();
    bool ok = false;
    switch (type) {
        case 0:  // Software: hardware when possible, BKPT in RAM otherwise
        case 1: {
            auto sw = sw_breakpoints_.find(addr);
            if (!insert) {
                if (sw != sw_breakpoints_.end()) {
                    ok = RestoreSwBreakpoint(addr, sw->second);
                    sw_breakpoints_.erase(sw);
                } else {
                    ok = core.ClearBreakpoint(addr);
                }
                break;
            }
            if (sw != sw_breakpoints_.end()) {
                // Inserted again: reading the original now would read the BKPT
                ok = true;
                break;
            }
            if (core.SetBreakpoint(addr)) {
                ok = true;
                break;
            }
            auto* flash = probe.GetFlash();
            bool in_flash = flash != nullptr && addr >= flash->GetStart() && addr < flash->GetStart() + flash->GetSize();
            if (type == 0 && !in_flash && addr >= 0x20000000) {
                uint16_t original = 0;
                uint16_t bkpt = kBkptInstruction;
                uint16_t check = 0;
                // Read back: fails in ROM or flash not known to us
                if (probe.GetDap().ReadMemory(addr, reinterpret_cast<uint8_t*>(&original), 2) &&
                    probe.GetDap().WriteMemory(addr, reinterpret_cast<const uint8_t*>(&bkpt), 2) &&
                    probe.GetDap().ReadMemory(addr, reinterpret_cast<uint8_t*>(&check), 2) && check == bkpt) {
                    sw_breakpoints_[addr] = original;
                    ok = true;
                }
            }
            if (!ok) {
                ESP_LOGW(TAG, "No breakpoint for 0x%08lx (%d hardware breakpoints in use)", (unsigned long)addr,
                         core.GetBreakpointCount());
                connection_->Send("E0E");
                return;
            }
            break;
        }
        case 2:
        case 3:
        case 4: {
            WatchType watch = type == 2 ? WatchType::kWrite : type == 3 ? WatchType::kRead : WatchType::kAccess;
            ok = insert ? core.SetWatchpoint(addr, kind, watch) : core.ClearWatchpoint(addr, kind, watch);
            if (!ok && insert) {
                connection_->Send("E0E");
                return;
            }
            break;
        }
        default:
            connection_->Send("");
            return;
    }
    if (ok) {
        connection_->Send("OK");
    } else {
        Fail();
    }
}

void GdbServer::HideSwBreakpoints(uint32_t addr, uint8_t* data, size_t length) const {
    uint64_t end = (uint64_t)addr + length;
    for (const auto& [bp, original] : sw_breakpoints_) {
        for (int i = 0; i < 2; i++) {
            if (bp + i >= addr && bp + i < end) {
                data[bp + i - addr] = static_cast<uint8_t>(original >> (8 * i));
            }
        }
    }
}

void GdbServer::KeepSwBreakpoints(uint32_t addr, uint8_t* data, size_t length) {
    uint64_t end = (uint64_t)addr + length;
    for (auto& [bp, original] : sw_breakpoints_) {
        for (int i = 0; i < 2; i++) {
            if (bp + i >= addr && bp + i < end) {
                uint8_t& byte = data[bp + i - addr];
                original = (original & ~(0xFF << (8 * i))) | (byte << (8 * i));
                byte = static_cast<uint8_t>(kBkptInstruction >> (8 * i));
            }
        }
    }
}

bool GdbServer::RestoreSwBreakpoint(uint32_t addr, uint16_t original) {
    auto& dap = Probe::GetInstance().GetDap();
    uint16_t now = 0;
    if (!dap.ReadMemory(addr, reinterpret_cast<uint8_t*>(&now), 2)) {
        return false;
    }
    if (now != kBkptInstruction) {
        ESP_LOGI(TAG, "Breakpoint at 0x%08lx was overwritten by the target, left as it is", (unsigned long)addr);
        return true;
    }
    return dap.WriteMemory(addr, reinterpret_cast<const uint8_t*>(&original), 2);
}

int GdbServer::GetRegisterCount() const {
    return has_fpu_ ? kFpuRegisterCount : kCoreRegisterCount;
}

size_t GdbServer::GetRegisterOffset(int number) const {
    size_t offset = 0;
    for (int i = 0; i < number; i++) {
        offset += i >= kGdbD0 && i <= kGdbD15 ? 16 : 8;
    }
    return offset;
}

std::string GdbServer::ReadWatchRegisters() {
    // Core registers can be read only while the core is halted
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    bool halted = false;
    if (probe.Attach() && probe.GetCore().IsHalted(&halted) && halted) {
        std::string registers = ReadAllRegisters();
        if (!registers.empty()) {
            return registers;
        }
    }
    size_t length = GetRegisterOffset(GetRegisterCount());
    return registers_cache_.size() == length ? registers_cache_ : std::string(length, '0');
}

std::string GdbServer::ReadOneRegister(int number) {
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    if (number >= GetRegisterCount() || !probe.Attach()) {
        return "";
    }
    auto& core = probe.GetCore();
    uint32_t value = 0;
    if (number <= kGdbPsp) {
        return core.ReadRegister(number, &value) ? Hex32(value) : "";
    }
    if (number <= kGdbControl) {
        if (!core.ReadRegister(kRegSpecial, &value)) {
            return "";
        }
        return Hex32((value >> ((number - kGdbPrimask) * 8)) & 0xFF);
    }
    if (number <= kGdbD15) {
        int d = number - kGdbD0;
        uint32_t low = 0, high = 0;
        if (!core.ReadRegister(kRegS0 + d * 2, &low) || !core.ReadRegister(kRegS0 + d * 2 + 1, &high)) {
            return "";
        }
        return Hex32(low) + Hex32(high);
    }
    return core.ReadRegister(kRegFpscr, &value) ? Hex32(value) : "";
}

std::string GdbServer::ReadAllRegisters() {
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    std::string out;
    out.reserve(GetRegisterCount() * 8 + 16 * 8);
    for (int i = 0; i < GetRegisterCount(); i++) {
        if (i > kGdbPrimask && i <= kGdbControl) {
            continue;  // Read along with PRIMASK
        }
        if (i == kGdbPrimask) {
            // PRIMASK, BASEPRI, FAULTMASK and CONTROL share one core register
            uint32_t special = 0;
            if (!probe.Attach() || !probe.GetCore().ReadRegister(kRegSpecial, &special)) {
                return "";
            }
            for (int shift = 0; shift < 32; shift += 8) {
                out += Hex32((special >> shift) & 0xFF);
            }
            continue;
        }
        std::string value = ReadOneRegister(i);
        if (value.empty()) {
            return "";
        }
        out += value;
    }
    registers_cache_ = out;
    return out;
}

bool GdbServer::WriteOneRegister(int number, const std::string& hex) {
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    if (number >= GetRegisterCount() || !probe.Attach()) {
        return false;
    }
    auto& core = probe.GetCore();
    uint32_t value[2] = {0, 0};
    size_t size = number >= kGdbD0 && number <= kGdbD15 ? 8 : 4;
    if (HexDecode(hex.data(), hex.size(), reinterpret_cast<uint8_t*>(value), size) != size) {
        return false;
    }
    if (number <= kGdbPsp) {
        return core.WriteRegister(number, value[0]);
    }
    if (number <= kGdbControl) {
        uint32_t special = 0;
        int shift = (number - kGdbPrimask) * 8;
        return core.ReadRegister(kRegSpecial, &special) &&
               core.WriteRegister(kRegSpecial, (special & ~(0xFFu << shift)) | ((value[0] & 0xFF) << shift));
    }
    if (number <= kGdbD15) {
        int d = number - kGdbD0;
        return core.WriteRegister(kRegS0 + d * 2, value[0]) && core.WriteRegister(kRegS0 + d * 2 + 1, value[1]);
    }
    return core.WriteRegister(kRegFpscr, value[0]);
}

bool GdbServer::WriteAllRegisters(const std::string& hex) {
    size_t pos = 0;
    for (int i = 0; i < GetRegisterCount() && pos < hex.size(); i++) {
        size_t length = i >= kGdbD0 && i <= kGdbD15 ? 16 : 8;
        if (!WriteOneRegister(i, hex.substr(pos, length))) {
            return false;
        }
        pos += length;
    }
    return true;
}

void GdbServer::Continue(bool step, const char* address) {
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    if (!probe.Attach()) {
        Fail();
        return;
    }
    auto& core = probe.GetCore();
    if (address != nullptr && *address != '\0') {
        const char* p = address;
        if (!core.WriteRegister(kRegPc, ParseHex(p))) {
            Fail();
            return;
        }
    }
    interrupted_ = false;
    if (step) {
        if (!core.Step()) {
            Fail();
            return;
        }
        SendStopReply(true);
        return;
    }
    if (!core.Resume()) {
        Fail();
        return;
    }
    running_ = true;
}

bool GdbServer::PollTarget() {
    auto& probe = Probe::GetInstance();
    bool halted = false;
    bool lockup = false;
    {
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        // Lost targets are reconnected here, e.g. after a power cycle
        if (!probe.Attach()) {
            return false;
        }
        auto& core = probe.GetCore();
        if (!core.IsHalted(&halted)) {
            probe.OnError();
            return false;
        }
        // A locked up core runs no more: stop it for GDB
        lockup = !halted && (core.GetLastDhcsr() & kSLockup);
        if (lockup) {
            if (!core.Halt()) {
                probe.OnError();
                return false;
            }
            halted = true;
        }
    }
    if (halted) {
        running_ = false;
        SendStopReply(true, lockup);
    }
    return true;
}

bool GdbServer::ReportFault(bool caught, bool lockup) {
    auto& probe = Probe::GetInstance();
    uint32_t xpsr = 0;
    if (!probe.GetCore().ReadRegister(kRegXpsr, &xpsr)) {
        probe.OnError();
        return false;
    }
    // Not again for every step through a fault handler
    bool fault = lockup || FaultAnalyzer::IsFault(xpsr & 0x1FF);
    bool report = fault && (caught || lockup || !in_fault_);
    in_fault_ = fault;
    if (!report) {
        return false;
    }
    FaultReport fault_report;
    fault_report.lockup = lockup;
    if (!FaultAnalyzer::GetInstance().Analyze("gdb", &fault_report)) {
        probe.OnError();
        return false;
    }
    ESP_LOGW(TAG, "%s%s, faulting pc 0x%08lx", FaultAnalyzer::GetExceptionName(fault_report.exception).c_str(),
             fault_report.lockup ? " (lockup)" : "", (unsigned long)fault_report.stacked[6]);
    Output(FaultAnalyzer::Format(fault_report));
    return true;
}

void GdbServer::SendStopReply(bool check_fault, bool lockup) {
    int signal = interrupted_ ? kSigInt : kSigTrap;
    char reply[48];
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    HaltReason reason;
    bool known = probe.IsAttached() && probe.GetCore().GetHaltReason(&reason);
    if (check_fault && probe.IsAttached() && ReportFault(known && reason.vector_catch, lockup)) {
        snprintf(reply, sizeof(reply), "T%02x", kSigSegv);
    } else if (known && reason.watchpoint) {
        const char* kind = reason.watch_type == WatchType::kWrite  ? "watch"
                           : reason.watch_type == WatchType::kRead ? "rwatch"
                                                                   : "awatch";
        snprintf(reply, sizeof(reply), "T%02x%s:%lx;", signal, kind, (unsigned long)reason.watch_address);
    } else {
        snprintf(reply, sizeof(reply), "T%02x", signal);
    }
    connection_->Send(reply);
}

std::string GdbServer::TargetXml() {
    std::string xml =
        "<?xml version=\"1.0\"?>"
        "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">"
        "<target version=\"1.0\"><architecture>arm</architecture>"
        "<feature name=\"org.gnu.gdb.arm.m-profile\">";
    for (int i = 0; i <= 12; i++) {
        xml += "<reg name=\"r" + std::to_string(i) + "\" bitsize=\"32\"/>";
    }
    xml +=
        "<reg name=\"sp\" bitsize=\"32\" type=\"data_ptr\"/>"
        "<reg name=\"lr\" bitsize=\"32\"/>"
        "<reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\"/>"
        "<reg name=\"xpsr\" bitsize=\"32\"/>"
        "</feature>"
        "<feature name=\"org.gnu.gdb.arm.m-system\">"
        "<reg name=\"msp\" bitsize=\"32\" type=\"data_ptr\"/>"
        "<reg name=\"psp\" bitsize=\"32\" type=\"data_ptr\"/>"
        "</feature>"
        "<feature name=\"gdb-server-esp32.special\">"
        "<reg name=\"primask\" bitsize=\"32\" group=\"system\"/>"
        "<reg name=\"basepri\" bitsize=\"32\" group=\"system\"/>"
        "<reg name=\"faultmask\" bitsize=\"32\" group=\"system\"/>"
        "<reg name=\"control\" bitsize=\"32\" group=\"system\"/>"
        "</feature>";
    if (has_fpu_) {
        xml += "<feature name=\"org.gnu.gdb.arm.vfp\">";
        for (int i = 0; i <= 15; i++) {
            xml += "<reg name=\"d" + std::to_string(i) + "\" bitsize=\"64\" type=\"ieee_double\"/>";
        }
        xml += "<reg name=\"fpscr\" bitsize=\"32\" group=\"float\"/></feature>";
    }
    xml += "</target>";
    static_assert(kGdbXpsr == 16 && kGdbFpscr == 39, "register numbers must match target.xml");
    return xml;
}

std::string GdbServer::MemoryMapXml() {
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    auto* flash = probe.GetFlash();
    std::string xml =
        "<?xml version=\"1.0\"?>"
        "<!DOCTYPE memory-map PUBLIC \"+//IDN gnu.org//DTD GDB Memory Map V1.0//EN\" "
        "\"http://sourceware.org/gdb/gdb-memory-map.dtd\">"
        "<memory-map>";
    char region[160];
    uint64_t start = flash ? flash->GetStart() : 0;
    uint64_t end = flash ? start + flash->GetSize() : 0;
    // Everything else is RAM to GDB, or it would refuse to touch peripherals
    if (flash != nullptr) {
        if (start > 0) {
            snprintf(region, sizeof(region), "<memory type=\"ram\" start=\"0x0\" length=\"0x%llx\"/>",
                     (unsigned long long)start);
            xml += region;
        }
        // One region per sector size: GDB erases whole sectors
        for (const auto& part : flash->GetRegions()) {
            snprintf(region, sizeof(region),
                     "<memory type=\"flash\" start=\"0x%lx\" length=\"0x%lx\">"
                     "<property name=\"blocksize\">0x%lx</property></memory>",
                     (unsigned long)part.start, (unsigned long)part.size, (unsigned long)part.sector_size);
            xml += region;
        }
    }
    snprintf(region, sizeof(region), "<memory type=\"ram\" start=\"0x%llx\" length=\"0x%llx\"/>",
             (unsigned long long)end, (unsigned long long)(0x100000000ULL - end));
    xml += region;
    xml += "</memory-map>";
    return xml;
}

void GdbServer::SendXfer(const std::string& data, const std::string& annex) {
    const char* p = annex.c_str();
    uint32_t offset, length;
    if (ParseAddressLength(p, &offset, &length) == nullptr) {
        connection_->Send("E01");
        return;
    }
    if (offset >= data.size()) {
        connection_->Send("l");
        return;
    }
    // Escaping may double the size: leave room for it
    length = std::min<uint32_t>(length, GdbConnection::kMaxPacketSize / 2);
    size_t n = std::min<size_t>(length, data.size() - offset);
    bool last = offset + n >= data.size();
    connection_->Send((last ? "l" : "m") + GdbConnection::Escape(data.data() + offset, n));
}

// CRC-32 the way GDB computes it for qCRC (libiberty's xcrc32): polynomial
// 0x04C11DB7, most significant bit first, no final inversion
static uint32_t GdbCrc32(uint32_t crc, const uint8_t* data, size_t length) {
    static const auto table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i << 24;
            for (int bit = 0; bit < 8; bit++) {
                c = (c & 0x80000000) ? (c << 1) ^ 0x04C11DB7 : c << 1;
            }
            t[i] = c;
        }
        return t;
    }();
    while (length-- > 0) {
        crc = (crc << 8) ^ table[((crc >> 24) ^ *data++) & 0xFF];
    }
    return crc;
}

bool GdbServer::ReadMemoryCrc(uint32_t addr, uint32_t length, uint32_t* crc) {
    auto& probe = Probe::GetInstance();
    std::vector<uint8_t> chunk(std::min(length, kCrcChunk));
    *crc = 0xFFFFFFFF;
    while (length > 0) {
        uint32_t n = std::min(length, kCrcChunk);
        // Released between pieces, so RTT keeps going during a long one
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        if (!probe.Attach() || !probe.GetDap().ReadMemory(addr, chunk.data(), n)) {
            return false;
        }
        HideSwBreakpoints(addr, chunk.data(), n);
        *crc = GdbCrc32(*crc, chunk.data(), n);
        addr += n;
        length -= n;
    }
    return true;
}

// Called with the probe locked
FlashLoader* GdbServer::GetFlashLoader() {
    auto& probe = Probe::GetInstance();
    if (!probe.Attach() || probe.GetFlash() == nullptr) {
        if (flash_loader_ != nullptr) {
            // Target gone mid-load (power, a USB host took it): the load fails,
            // and must not stay open, pausing RTT until GDB disconnects
            ESP_LOGE(TAG, "Target lost during the load, it fails");
            ResetFlashLoader();
        }
        return nullptr;
    }
    if (flash_loader_ != nullptr) {
        if (probe.GetFlashGeneration() == flash_generation_) {
            return flash_loader_.get();
        }
        // The old driver is gone, and with it what it had going on the target
        ESP_LOGE(TAG, "Target reconnected during the load, it fails");
        ResetFlashLoader();
        return nullptr;
    }
    // First block of a "load": nothing must run from the flash meanwhile
    bool halted = false;
    if (!probe.GetCore().IsHalted(&halted) || (!halted && !probe.GetCore().Halt())) {
        probe.OnError();
        return nullptr;
    }
    flash_generation_ = probe.GetFlashGeneration();
    flash_loader_ = std::make_unique<FlashLoader>(*probe.GetFlash(), probe.GetDap(), incremental_);
    probe.SetFlashing(true);
    flash_start_us_ = esp_timer_get_time();
    return flash_loader_.get();
}

bool GdbServer::FlashErase(uint32_t addr, uint32_t length) {
    std::lock_guard<std::recursive_mutex> lock(Probe::GetInstance().GetMutex());
    FlashLoader* loader = GetFlashLoader();
    if (loader == nullptr) {
        return false;
    }
    if (!loader->Erase(addr, length)) {
        // GDB gives up the load: put the target back now, not at the next one
        FlashAbort();
        return false;
    }
    return true;
}

bool GdbServer::FlashWrite(uint32_t addr, const uint8_t* data, size_t length) {
    std::lock_guard<std::recursive_mutex> lock(Probe::GetInstance().GetMutex());
    FlashLoader* loader = GetFlashLoader();
    if (loader == nullptr) {
        return false;
    }
    if (!loader->Write(addr, data, length)) {
        FlashAbort();
        return false;
    }
    return true;
}

bool GdbServer::FlashDone() {
    std::lock_guard<std::recursive_mutex> lock(Probe::GetInstance().GetMutex());
    if (flash_loader_ == nullptr) {
        // Nothing written (a failed write already told GDB)
        return Probe::GetInstance().Attach() && Probe::GetInstance().GetFlash() != nullptr;
    }
    FlashLoader* loader = GetFlashLoader();
    if (loader == nullptr) {
        return false;
    }
    bool ok = loader->Finish();
    const auto& stats = loader->GetStats();
    int ms = (esp_timer_get_time() - flash_start_us_) / 1000;
    ESP_LOGI(TAG, "Flash %s: %u bytes in %d ms (%d KB/s), %u bytes programmed", ok ? "done" : "failed",
             (unsigned)stats.received, ms, ms > 0 ? (int)(stats.received * 1000ULL / 1024 / ms) : 0,
             (unsigned)stats.programmed);
    if (incremental_ && stats.sectors > 0) {
        ESP_LOGI(TAG, "%d of %d sectors unchanged, left alone", stats.unchanged, stats.sectors);
    }
    ResetFlashLoader();
    return ok;
}

void GdbServer::ResetFlashLoader() {
    flash_loader_.reset();
    Probe::GetInstance().SetFlashing(false);
}

// Called with the probe locked and attached
void GdbServer::FlashAbort() {
    if (flash_loader_ != nullptr && Probe::GetInstance().GetFlashGeneration() == flash_generation_) {
        ESP_LOGW(TAG, "Load not finished");
        flash_loader_->Abort();
    }
    ResetFlashLoader();
}

void GdbServer::HandleMonitor(const std::string& command) {
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    char text[256];

    if (command == "help") {
        Output(
            "reset [halt|run]     Reset the target (halt: stop at the reset vector)\n"
            "halt                 Halt the core\n"
            "speed [kHz]          Show / set the SWD clock (0 = as fast as possible)\n"
            "info                 Target information\n"
            "connect              Connect to the target again\n"
            "rtt [start size]     Show / set the RTT control block search range\n"
            "incremental [on|off] Show / set whether \"load\" skips sectors that already hold the data\n"
            "fault                Why the core is in a fault handler (HardFault...)\n"
            "faultcatch [on|off]  Show / set whether the core halts when a fault happens\n");
    } else if (command == "reset" || command == "reset run" || command == "reset halt" || command == "reset init") {
        bool halt = command == "reset halt" || command == "reset init";
        if (probe.Reset(halt)) {
            Output(halt ? "Target reset and halted\n" : "Target reset and running\n");
            // GDB still believes the core is halted: it stops being so only
            // with "continue"
            running_ = false;
        } else {
            Output("Reset failed\n");
        }
    } else if (command == "halt") {
        Output(probe.Attach() && probe.GetCore().Halt() ? "Halted\n" : "Halt failed\n");
    } else if (command.rfind("speed", 0) == 0) {
        if (command.size() > 6) {
            // A typo must not become 0 (as fast as possible), which is also saved
            char* end = nullptr;
            unsigned long khz = strtoul(command.c_str() + 6, &end, 10);
            if (end == command.c_str() + 6 || *end != '\0') {
                Output("Usage: speed [kHz], e.g. speed 2000 (0 = as fast as possible)\n");
                connection_->Send("OK");
                return;
            }
            probe.SetClock(khz, true);
        }
        snprintf(text, sizeof(text), "SWD clock: %lu kHz\n", (unsigned long)probe.GetClock());
        Output(text);
    } else if (command == "connect") {
        probe.Disconnect();
        Output(probe.Attach() ? "Connected\n" : "Connection failed\n");
    } else if (command == "info") {
        if (!probe.Attach()) {
            Output("Target not connected\n");
        } else {
            auto& core = probe.GetCore();
            auto* flash = probe.GetFlash();
            snprintf(text, sizeof(text),
                     "IDCODE:      0x%08lx\nCore:        %s%s\nBreakpoints: %d\nWatchpoints: %d\n",
                     (unsigned long)probe.GetDap().GetIdcode(), core.GetName().c_str(),
                     core.HasFpu() ? " with FPU" : "", core.GetBreakpointCount(), core.GetWatchpointCount());
            Output(text);
            if (flash != nullptr) {
                snprintf(text, sizeof(text), "Flash:       %s, %lu KB at 0x%08lx, sectors ", flash->GetName().c_str(),
                         (unsigned long)(flash->GetSize() / 1024), (unsigned long)flash->GetStart());
                Output(text + DescribeSectors(flash->GetRegions()) + "\n");
                if (flash->GetReadableSize() < flash->GetSize()) {
                    snprintf(text, sizeof(text),
                             "             readable up to 0x%08lx (%lu KB): the algorithm also covers bigger "
                             "chips\n",
                             (unsigned long)(flash->GetStart() + flash->GetReadableSize()),
                             (unsigned long)(flash->GetReadableSize() / 1024));
                    Output(text);
                }
            } else {
                Output("Flash:       no driver for this chip, \"load\" will not work.\n"
                       "             Upload its .FLM on the admin page (Flash algorithms).\n");
            }
            snprintf(text, sizeof(text), "SWD clock:   %lu kHz\n", (unsigned long)probe.GetClock());
            Output(text);
        }
    } else if (command.rfind("rtt", 0) == 0) {
        auto& rtt = RttServer::GetInstance();
        if (command.size() > 4) {
            char* end = nullptr;
            uint32_t start = strtoul(command.c_str() + 4, &end, 0);
            uint32_t size = strtoul(end, nullptr, 0);
            if (size == 0) {
                Output("Usage: rtt <start> <size>, e.g. rtt 0x20000000 0x4000\n");
                connection_->Send("OK");
                return;
            }
            rtt.SetSearchRange(start, size);
        }
        auto status = rtt.GetStatus();
        // Searched only while someone reads RTT: "not found" otherwise would
        // send people looking for a problem that is not there
        snprintf(text, sizeof(text), "RTT search range: 0x%08lx, 0x%lx bytes\nControl block: %s",
                 (unsigned long)status.search_start, (unsigned long)status.search_size,
                 status.found    ? ""
                 : status.active ? "not found\n"
                                 : "not searched (only while an RTT client or the admin RTT page is open)\n");
        Output(text);
        if (status.found) {
            snprintf(text, sizeof(text), "0x%08lx\n", (unsigned long)status.address);
            Output(text);
        }
    } else if (command.rfind("incremental", 0) == 0) {
        std::string value = command.size() > 12 ? command.substr(12) : "";
        if (value == "on" || value == "off") {
            incremental_ = value == "on";
            Settings("gdb", true).SetBool("incremental", incremental_);
        } else if (!value.empty()) {
            Output("Usage: incremental [on|off]\n");
        }
        Output(incremental_ ? "Incremental load: on, sectors that already hold the data are skipped\n"
                            : "Incremental load: off, every sector is erased and programmed\n");
    } else if (command == "fault") {
        FaultReport report;
        if (!probe.Attach() || !FaultAnalyzer::GetInstance().AnalyzeNow("gdb", &report)) {
            probe.OnError();
            Output("Target not connected\n");
        } else {
            Output(FaultAnalyzer::Format(report));
        }
    } else if (command.rfind("faultcatch", 0) == 0) {
        std::string value = command.size() > 11 ? command.substr(11) : "";
        if (value == "on" || value == "off") {
            fault_catch_ = value == "on";
            Settings("gdb", true).SetBool("faultcatch", fault_catch_);
            probe.SetFaultCatch(fault_catch_);
        } else if (!value.empty()) {
            Output("Usage: faultcatch [on|off]\n");
        }
        Output(fault_catch_ ? "Fault catch: on, the core halts when a fault happens (HardFault...)\n"
                            : "Fault catch: off\n");
    } else {
        Output("Unknown command, see \"monitor help\"\n");
    }
    connection_->Send("OK");
}
