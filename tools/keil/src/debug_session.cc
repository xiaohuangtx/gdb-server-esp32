#include "debug_session.h"
#include "i18n.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Erasing and programming are done by the debugger; a chip-wide erase or a
// slow flash can take a while
constexpr int kFlashTimeoutMs = 120000;
constexpr int kCrcTimeoutMs = 60000;
// Verified per qCRC
constexpr uint32_t kCrcBlock = 64 * 1024;

std::string Hex32(uint32_t value) {
    char text[16];
    snprintf(text, sizeof(text), "%lx", static_cast<unsigned long>(value));
    return text;
}

// Little-endian hex of a register value, as in the g packet
std::string RegisterHex(uint64_t value, int bytes) {
    uint8_t raw[8];
    for (int i = 0; i < bytes; i++) {
        raw[i] = static_cast<uint8_t>(value >> (8 * i));
    }
    return GdbClient::HexEncode(raw, bytes);
}

bool ParseRegister(const std::string& hex, size_t pos, int bytes, uint64_t* value) {
    std::string raw;
    if (pos + bytes * 2 > hex.size() || !GdbClient::HexDecode(hex.substr(pos, bytes * 2), &raw)) {
        return false;
    }
    *value = 0;
    for (int i = 0; i < bytes; i++) {
        *value |= static_cast<uint64_t>(static_cast<uint8_t>(raw[i])) << (8 * i);
    }
    return true;
}

// Peripherals, external memory and system space: read exactly what is
// asked, never cached. External memory (FSMC/FMC 0x60000000-0x9FFFFFFF)
// is often an LCD, NAND or FPGA whose reads have side effects (an LCD's
// GRAM pointer moves on), not only RAM.
bool IsVolatile(uint32_t address) {
    return address >= 0x40000000;
}

uint32_t ParseNumber(const std::string& text, size_t pos) {
    return static_cast<uint32_t>(strtoul(text.c_str() + pos, nullptr, 0));
}

} // namespace

DebugSession::~DebugSession() {
    Close();
}

void DebugSession::SetOutputHandler(std::function<void(const std::string&)> handler) {
    output_ = std::move(handler);
}

void DebugSession::SetLastError(const std::string& error) {
    std::lock_guard<std::mutex> lock(error_mutex_);
    last_error_ = error;
}

std::string DebugSession::LastError() const {
    std::lock_guard<std::mutex> lock(error_mutex_);
    return last_error_;
}

void DebugSession::Fail(const std::string& error) {
    SetLastError(error);
    if (!control_.IsOpen()) {
        broken_ = true;
    }
}

bool DebugSession::Open(const Options& options, std::string* error) {
    Close();
    std::lock_guard<std::mutex> lock(control_mutex_);
    broken_ = false;
    running_ = false;
    installed_.clear();
    InvalidateCachesLocked();
    core_ = CoreInfo();
    flash_regions_.clear();
    options_ = options;
    control_.SetReplyTimeout(options.reply_timeout_ms);
    watch_.SetReplyTimeout(options.reply_timeout_ms);

    control_.SetOutputHandler([this](const std::string& text) {
        if (capture_ != nullptr) {
            *capture_ += text;
        } else if (output_) {
            output_(text);
        }
    });
    if (!control_.Connect(options.host, options.port, options.connect_timeout_ms, error)) {
        return false;
    }
    std::string features;
    std::string reply;
    // The first packet makes this the controlling connection: the core halts
    if (!control_.Handshake(false, &features) || !control_.Command("?", &reply)) {
        *error = i18n::Format(i18n::kErrNoAnswer, {options.host});
        control_.Close();
        return false;
    }

    std::string xml;
    if (ReadXfer(control_, "features:read:target.xml", &xml)) {
        core_.fpu = xml.find("org.gnu.gdb.arm.vfp") != std::string::npos;
    }
    if (features.find("qXfer:memory-map:read+") != std::string::npos &&
        ReadXfer(control_, "memory-map:read:", &xml)) {
        flash_regions_ = ParseMemoryMap(xml);
    }
    std::string info;
    if (MonitorLocked("info", &info)) {
        ParseInfo(info, &core_);
    }
    if (info.find("Target not connected") != std::string::npos) {
        *error = i18n::Get(i18n::kErrNoTarget);
        control_.Close();
        return false;
    }

    // Optional: without it, memory is read only while halted
    {
        std::lock_guard<std::mutex> watch_lock(watch_mutex_);
        watch_ok_ = OpenWatch(options.connect_timeout_ms);
    }
    error->clear();
    return true;
}

bool DebugSession::OpenWatch(int timeout_ms) {
    std::string error;
    std::string features;
    if (watch_.Connect(options_.host, options_.port, timeout_ms, &error) && watch_.Handshake(true, &features) &&
        features.find("gdbs-watch+") != std::string::npos) {
        return true;
    }
    watch_.Close();
    return false;
}

bool DebugSession::WatchReady() {
    if (!watch_ok_) {
        return false;
    }
    if (watch_.IsOpen()) {
        return true;
    }
    // Lost (e.g. a reply that came too late): opened again, but not on
    // every read while the debugger cannot be reached
    auto now = std::chrono::steady_clock::now();
    if (now < watch_retry_) {
        return false;
    }
    if (OpenWatch(std::min(options_.connect_timeout_ms, 1000))) {
        return true;
    }
    watch_retry_ = now + std::chrono::milliseconds(kWatchRetryMs);
    return false;
}

void DebugSession::Close() {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (control_.IsOpen()) {
        if (!running_) {
            // Detaching leaves the target running, without our breakpoints
            std::string reply;
            for (const auto& bp : installed_) {
                control_.Command("z" + std::to_string(bp.type) + "," + Hex32(bp.address) + "," + Hex32(bp.length),
                                 &reply);
            }
            control_.Command("D", &reply, 2000);
        }
        control_.Close();
    }
    installed_.clear();
    {
        std::lock_guard<std::mutex> watch_lock(watch_mutex_);
        watch_.Close();
    }
    watch_ok_ = false;
    running_ = false;
}

bool DebugSession::IsOpen() const {
    return control_.IsOpen() && !broken_;
}

bool DebugSession::ControlCommand(const std::string& packet, std::string* reply, int timeout_ms) {
    if (!control_.Command(packet, reply, timeout_ms)) {
        Fail(control_.TimedOut() ? i18n::Format(i18n::kErrNoReply, {packet.substr(0, 16)})
                                 : i18n::Get(i18n::kErrConnectionLost));
        return false;
    }
    return true;
}

bool DebugSession::ReadXfer(GdbClient& client, const std::string& object, std::string* data) {
    data->clear();
    size_t chunk = client.GetMaxPacketSize() / 2;
    while (true) {
        std::string reply;
        std::string request = "qXfer:" + object + ":" + Hex32(static_cast<uint32_t>(data->size())) + "," +
                              Hex32(static_cast<uint32_t>(chunk));
        if (!client.Command(request, &reply) || reply.empty() || (reply[0] != 'm' && reply[0] != 'l')) {
            return false;
        }
        *data += GdbClient::Unescape(reply.substr(1));
        if (reply[0] == 'l') {
            return true;
        }
    }
}

bool DebugSession::MonitorLocked(const std::string& command, std::string* output) {
    output->clear();
    capture_ = output;
    std::string reply;
    bool ok = ControlCommand("qRcmd," + GdbClient::HexEncode(command), &reply, 30000);
    capture_ = nullptr;
    return ok && reply == "OK";
}

bool DebugSession::Monitor(const std::string& command, std::string* output) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (running_) {
        return false;
    }
    bool ok = MonitorLocked(command, output);
    InvalidateCachesLocked();
    return ok;
}

void DebugSession::InvalidateCaches() {
    std::lock_guard<std::mutex> lock(control_mutex_);
    InvalidateCachesLocked();
}

void DebugSession::InvalidateCachesLocked() {
    registers_valid_ = false;
    pages_.clear();
}

bool DebugSession::ReadRegistersLocked() {
    if (registers_valid_) {
        return true;
    }
    std::string reply;
    if (!ControlCommand("g", &reply)) {
        return false;
    }
    Registers regs;
    size_t pos = 0;
    for (int i = 0; i < 23; i++, pos += 8) {
        uint64_t value;
        if (!ParseRegister(reply, pos, 4, &value)) {
            Fail(i18n::Get(i18n::kErrBadRegisterReply));
            return false;
        }
        regs.r[i] = static_cast<uint32_t>(value);
    }
    if (core_.fpu && reply.size() >= pos + 16 * 16 + 8) {
        for (int i = 0; i < 16; i++, pos += 16) {
            ParseRegister(reply, pos, 8, &regs.d[i]);
        }
        uint64_t fpscr = 0;
        ParseRegister(reply, pos, 4, &fpscr);
        regs.fpscr = static_cast<uint32_t>(fpscr);
    }
    registers_ = regs;
    registers_valid_ = true;
    return true;
}

bool DebugSession::ReadRegisters(Registers* registers) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (running_ || !ReadRegistersLocked()) {
        return false;
    }
    *registers = registers_;
    return true;
}

bool DebugSession::WriteRegister(int number, uint64_t value) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (running_) {
        return false;
    }
    bool is_d = number >= kD0 && number < kD0 + 16;
    std::string reply;
    if (!ControlCommand("P" + Hex32(number) + "=" + RegisterHex(value, is_d ? 8 : 4), &reply) || reply != "OK") {
        registers_valid_ = false;
        return false;
    }
    if (number == kSp || number == kMsp || number == kPsp || number == kControl) {
        // SP is MSP or PSP, as CONTROL selects: read them all again
        registers_valid_ = false;
    } else if (registers_valid_) {
        if (number < 23) {
            registers_.r[number] = static_cast<uint32_t>(value);
        } else if (is_d) {
            registers_.d[number - kD0] = value;
        } else if (number == kFpscr) {
            registers_.fpscr = static_cast<uint32_t>(value);
        }
    }
    return true;
}

bool DebugSession::ReadDirect(GdbClient& client, uint32_t address, uint8_t* data, uint32_t length,
                              uint32_t* error_address) {
    // Hex doubles the size of the reply
    uint32_t chunk = static_cast<uint32_t>((client.GetMaxPacketSize() - 16) / 2) & ~3u;
    while (length > 0) {
        uint32_t n = std::min(length, chunk);
        std::string reply;
        std::string raw;
        std::string packet = "m" + Hex32(address) + "," + Hex32(n);
        if (!client.Command(packet, &reply)) {
            if (error_address) *error_address = address;
            if (&client == &control_) {
                Fail(client.TimedOut() ? i18n::Format(i18n::kErrNoReply, {packet})
                                       : i18n::Get(i18n::kErrConnectionLost));
            }
            return false;
        }
        // Errors ("E01") have an odd length and fail to decode
        if (!GdbClient::HexDecode(reply, &raw) || raw.empty()) {
            if (error_address) *error_address = address;
            return false;
        }
        // A short reply: the rest is not readable
        n = std::min<uint32_t>(n, static_cast<uint32_t>(raw.size()));
        memcpy(data, raw.data(), n);
        address += n;
        data += n;
        length -= n;
    }
    return true;
}

bool DebugSession::WriteDirect(GdbClient& client, uint32_t address, const uint8_t* data, uint32_t length,
                               uint32_t* error_address) {
    uint32_t chunk = static_cast<uint32_t>((client.GetMaxPacketSize() - 32) / 2);
    while (length > 0) {
        uint32_t n = std::min(length, chunk);
        std::string reply;
        std::string packet = "M" + Hex32(address) + "," + Hex32(n) + ":" + GdbClient::HexEncode(data, n);
        if (!client.Command(packet, &reply) || reply != "OK") {
            if (error_address) *error_address = address;
            if (!client.IsOpen() && &client == &control_) {
                Fail(client.TimedOut() ? i18n::Format(i18n::kErrNoReply, {packet.substr(0, 16)})
                                       : i18n::Get(i18n::kErrConnectionLost));
            }
            return false;
        }
        address += n;
        data += n;
        length -= n;
    }
    return true;
}

bool DebugSession::ReadCached(uint32_t address, uint8_t* data, uint32_t length, uint32_t* error_address) {
    while (length > 0) {
        if (IsVolatile(address)) {
            return ReadDirect(control_, address, data, length, error_address);
        }
        uint32_t page = address & ~(kPageSize - 1);
        uint32_t offset = address - page;
        uint32_t n = std::min(length, kPageSize - offset);
        auto it = pages_.find(page);
        if (it == pages_.end()) {
            std::vector<uint8_t> buffer(kPageSize);
            if (!ReadDirect(control_, page, buffer.data(), kPageSize, nullptr)) {
                if (broken_) {
                    if (error_address) *error_address = address;
                    return false;
                }
                buffer.clear();  // Partly unreadable: read only what is asked
            }
            it = pages_.emplace(page, std::move(buffer)).first;
        }
        if (it->second.empty()) {
            if (!ReadDirect(control_, address, data, n, error_address)) {
                return false;
            }
        } else {
            memcpy(data, it->second.data() + offset, n);
        }
        address += n;
        data += n;
        length -= n;
    }
    return true;
}

bool DebugSession::ReadMemory(uint32_t address, uint8_t* data, uint32_t length, uint32_t* error_address) {
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        if (!running_) {
            return control_.IsOpen() && ReadCached(address, data, length, error_address);
        }
    }
    std::lock_guard<std::mutex> lock(watch_mutex_);
    if (!WatchReady()) {
        if (error_address) *error_address = address;
        return false;
    }
    return ReadDirect(watch_, address, data, length, error_address);
}

bool DebugSession::WriteMemory(uint32_t address, const uint8_t* data, uint32_t length, uint32_t* error_address) {
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        if (!running_) {
            // Pages it touches are read again
            uint32_t first = address & ~(kPageSize - 1);
            for (uint64_t page = first; page < static_cast<uint64_t>(address) + length; page += kPageSize) {
                pages_.erase(static_cast<uint32_t>(page));
            }
            return control_.IsOpen() && WriteDirect(control_, address, data, length, error_address);
        }
    }
    std::lock_guard<std::mutex> lock(watch_mutex_);
    if (!WatchReady()) {
        if (error_address) *error_address = address;
        return false;
    }
    return WriteDirect(watch_, address, data, length, error_address);
}

bool DebugSession::ParseStopReply(const std::string& reply, StopInfo* stop) {
    if (reply.size() < 3 || (reply[0] != 'T' && reply[0] != 'S')) {
        return false;
    }
    *stop = StopInfo();
    stop->signal = static_cast<int>(strtoul(reply.substr(1, 2).c_str(), nullptr, 16));
    stop->kind = stop->signal == 2 ? StopKind::kInterrupted : stop->signal == 11 ? StopKind::kFault : StopKind::kBreak;
    size_t pos = 3;
    while (reply[0] == 'T' && pos < reply.size()) {
        size_t colon = reply.find(':', pos);
        size_t semi = reply.find(';', pos);
        if (colon == std::string::npos) {
            break;
        }
        if (semi == std::string::npos) {
            semi = reply.size();
        }
        std::string key = reply.substr(pos, colon - pos);
        std::string value = reply.substr(colon + 1, semi - colon - 1);
        if (key == "watch" || key == "rwatch" || key == "awatch") {
            stop->kind = StopKind::kWatch;
            stop->watch_address = static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 16));
            stop->watch_type = key == "watch" ? 2 : key == "rwatch" ? 3 : 4;
        }
        pos = semi + 1;
    }
    return true;
}

bool DebugSession::Step(StopInfo* stop) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (running_) {
        return false;
    }
    InvalidateCachesLocked();
    std::string reply;
    if (!ControlCommand("vCont;s", &reply)) {
        return false;
    }
    if (!ParseStopReply(reply, stop)) {
        Fail(i18n::Get(i18n::kErrStepFailed));
        return false;
    }
    return true;
}

bool DebugSession::Resume() {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (running_) {
        return true;
    }
    InvalidateCachesLocked();
    if (!control_.SendPacket("vCont;c")) {
        Fail(i18n::Get(i18n::kErrConnectionLost));
        return false;
    }
    running_ = true;
    return true;
}

DebugSession::Wait DebugSession::WaitForStop(int timeout_ms, StopInfo* stop) {
    if (!running_) {
        return Wait::kStopped;
    }
    std::string reply;
    switch (control_.ReadPacket(&reply, timeout_ms)) {
        case GdbClient::Result::kTimeout:
            return Wait::kTimeout;
        case GdbClient::Result::kError: {
            std::lock_guard<std::mutex> lock(control_mutex_);
            running_ = false;
            Fail(i18n::Get(i18n::kErrConnectionLost));
            return Wait::kError;
        }
        case GdbClient::Result::kPacket:
            break;
    }
    if (!reply.empty() && reply[0] == 'E') {
        // The server could not start the target (vCont;c answered with an
        // error): it stays halted, nothing else comes
        std::lock_guard<std::mutex> lock(control_mutex_);
        running_ = false;
        InvalidateCachesLocked();
        SetLastError(i18n::Format(i18n::kErrCannotRun, {reply}));
        return Wait::kError;
    }
    if (!ParseStopReply(reply, stop)) {
        return Wait::kTimeout;  // Not a stop reply: keep waiting
    }
    std::lock_guard<std::mutex> lock(control_mutex_);
    running_ = false;
    InvalidateCachesLocked();
    return Wait::kStopped;
}

bool DebugSession::Interrupt() {
    if (!running_) {
        return true;
    }
    return control_.SendInterrupt();
}

bool DebugSession::Reset(bool halt) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (running_) {
        return false;
    }
    std::string output;
    bool ok = MonitorLocked(halt ? "reset halt" : "reset run", &output) &&
              output.find("Target reset") != std::string::npos;
    InvalidateCachesLocked();
    if (!ok) {
        SetLastError(output.empty() ? std::string(i18n::Get(i18n::kErrResetFailed)) : output);
    }
    return ok;
}

bool DebugSession::SetBreakpoints(const std::set<Breakpoint>& wanted, Breakpoint* failed, bool* removing) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (removing) *removing = false;
    if (running_) {
        return false;
    }
    std::string reply;
    for (auto it = installed_.begin(); it != installed_.end();) {
        if (wanted.count(*it) == 0) {
            if (!ControlCommand("z" + std::to_string(it->type) + "," + Hex32(it->address) + "," + Hex32(it->length),
                                &reply)) {
                return false;
            }
            if (reply != "OK") {
                // Still installed as far as we know: tried again next time
                if (failed) *failed = *it;
                if (removing) *removing = true;
                SetLastError(i18n::Format(i18n::kErrServerRefused, {reply}));
                return false;
            }
            it = installed_.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& bp : wanted) {
        if (installed_.count(bp) != 0) {
            continue;
        }
        if (!ControlCommand("Z" + std::to_string(bp.type) + "," + Hex32(bp.address) + "," + Hex32(bp.length),
                            &reply)) {
            return false;
        }
        if (reply != "OK") {
            if (failed) *failed = bp;
            SetLastError(i18n::Get(i18n::kErrNoFreeBreakpoint));
            return false;
        }
        installed_.insert(bp);
    }
    return true;
}

std::vector<DebugSession::FlashRegion> DebugSession::ParseMemoryMap(const std::string& xml) {
    std::vector<FlashRegion> regions;
    size_t pos = 0;
    while ((pos = xml.find("<memory ", pos)) != std::string::npos) {
        size_t end = xml.find("</memory>", pos);
        size_t tag_end = xml.find('>', pos);
        if (tag_end == std::string::npos) {
            break;
        }
        std::string tag = xml.substr(pos, tag_end - pos);
        pos = tag_end;
        if (tag.find("type=\"flash\"") == std::string::npos || end == std::string::npos) {
            continue;
        }
        size_t start_pos = tag.find("start=\"");
        size_t length_pos = tag.find("length=\"");
        size_t block_pos = xml.find("\"blocksize\">", tag_end);
        if (start_pos == std::string::npos || length_pos == std::string::npos || block_pos == std::string::npos ||
            block_pos > end) {
            continue;
        }
        FlashRegion region;
        region.start = ParseNumber(tag, start_pos + 7);
        region.size = ParseNumber(tag, length_pos + 8);
        region.sector_size = ParseNumber(xml, block_pos + 12);
        if (region.size > 0 && region.sector_size > 0) {
            regions.push_back(region);
        }
        pos = end;
    }
    return regions;
}

void DebugSession::ParseInfo(const std::string& text, CoreInfo* core) {
    auto value_of = [&text](const char* key) -> std::string {
        size_t pos = text.find(key);
        if (pos == std::string::npos) {
            return "";
        }
        pos += strlen(key);
        while (pos < text.size() && text[pos] == ' ') {
            pos++;
        }
        size_t end = text.find('\n', pos);
        return text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    };
    std::string name = value_of("Core:");
    size_t with = name.find(" with ");
    if (with != std::string::npos) {
        core->fpu = core->fpu || name.find("FPU", with) != std::string::npos;
        name.resize(with);
    }
    core->name = name;
    std::string breakpoints = value_of("Breakpoints:");
    std::string watchpoints = value_of("Watchpoints:");
    core->breakpoints = atoi(breakpoints.c_str());
    core->watchpoints = atoi(watchpoints.c_str());
    static const char* const kBaseline[] = {"Cortex-M0", "Cortex-M0+", "Cortex-M1", "Cortex-M23"};
    static const char* const kDsp[] = {"Cortex-M4", "Cortex-M7", "Cortex-M33", "Cortex-M35P", "Cortex-M55",
                                       "Cortex-M85"};
    core->mainline = true;
    for (const char* baseline : kBaseline) {
        if (name == baseline) {
            core->mainline = false;
        }
    }
    core->dsp = false;
    for (const char* dsp : kDsp) {
        if (name == dsp) {
            core->dsp = true;
        }
    }
}

bool DebugSession::InFlash(uint32_t address) const {
    for (const auto& region : flash_regions_) {
        if (address >= region.start && address - region.start < region.size) {
            return true;
        }
    }
    return false;
}

uint32_t DebugSession::Crc32(uint32_t crc, const uint8_t* data, size_t length) {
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

bool DebugSession::ProgramFlash(const Image& image, bool erase_all, const Progress& progress, std::string* error) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (running_) {
        *error = i18n::Get(i18n::kErrTargetRunning);
        return false;
    }
    if (flash_regions_.empty()) {
        *error = i18n::Get(i18n::kErrNoFlashDriver);
        return false;
    }
    // Bytes the debugger's algorithm cannot program fail the download, as
    // Keil's own drivers do ("No Algorithm found"): never a partial image
    for (const auto& [address, data] : image) {
        uint64_t at = address;
        uint64_t end = static_cast<uint64_t>(address) + data.size();
        while (at < end) {
            uint64_t next = 0;  // End of the region holding 'at'
            uint64_t gap_end = end;
            for (const auto& region : flash_regions_) {
                uint64_t region_end = static_cast<uint64_t>(region.start) + region.size;
                if (at >= region.start && at < region_end) {
                    next = region_end;
                } else if (region.start > at && region.start < gap_end) {
                    gap_end = region.start;
                }
            }
            if (next == 0) {
                *error = i18n::Format(i18n::kErrOutsideFlash,
                                      {"0x" + Hex32(static_cast<uint32_t>(at)),
                                       "0x" + Hex32(static_cast<uint32_t>(gap_end - 1))});
                return false;
            }
            at = next;
        }
    }
    InvalidateCachesLocked();

    // Sector ranges to erase, merged: GDB erases before it writes
    std::vector<std::pair<uint32_t, uint32_t>> erase;  // start, end (exclusive)
    auto add_range = [&erase](uint64_t start, uint64_t end) {
        if (!erase.empty() && start <= erase.back().second) {
            erase.back().second = std::max<uint32_t>(erase.back().second, static_cast<uint32_t>(end));
        } else {
            erase.emplace_back(static_cast<uint32_t>(start), static_cast<uint32_t>(end));
        }
    };
    uint64_t total = 0;
    for (const auto& region : flash_regions_) {
        if (erase_all) {
            add_range(region.start, static_cast<uint64_t>(region.start) + region.size);
        }
    }
    for (const auto& [address, data] : image) {
        uint64_t end = static_cast<uint64_t>(address) + data.size();
        for (const auto& region : flash_regions_) {
            uint64_t region_end = static_cast<uint64_t>(region.start) + region.size;
            uint64_t from = std::max<uint64_t>(address, region.start);
            uint64_t to = std::min<uint64_t>(end, region_end);
            if (from >= to) {
                continue;
            }
            total += to - from;
            if (!erase_all) {
                uint64_t sector = region.start + (from - region.start) / region.sector_size * region.sector_size;
                uint64_t last = region.start + (to - 1 - region.start) / region.sector_size * region.sector_size;
                // A last sector cut short by the region's end: not past it
                add_range(sector, std::min<uint64_t>(last + region.sector_size, region_end));
            }
        }
    }
    if (!erase_all) {
        std::sort(erase.begin(), erase.end());
        std::vector<std::pair<uint32_t, uint32_t>> merged;
        for (const auto& range : erase) {
            if (!merged.empty() && range.first <= merged.back().second) {
                merged.back().second = std::max(merged.back().second, range.second);
            } else {
                merged.push_back(range);
            }
        }
        erase.swap(merged);
    }
    if (total == 0 && !erase_all) {
        *error = i18n::Get(i18n::kErrNothingInFlash);
        return false;
    }

    std::string reply;
    // After a failure: ends the load on the server anyway (flash locked again,
    // the core's state restored), or the next one would carry on with it
    auto finish_failed = [this]() {
        if (control_.IsOpen()) {
            std::string ignored;
            ControlCommand("vFlashDone", &ignored, kFlashTimeoutMs);
        }
    };
    for (const auto& [start, end] : erase) {
        if (!ControlCommand("vFlashErase:" + Hex32(start) + "," + Hex32(end - start), &reply, kFlashTimeoutMs) ||
            reply != "OK") {
            *error = i18n::Format(i18n::kErrEraseFailed, {"0x" + Hex32(start)});
            finish_failed();
            return false;
        }
    }

    // Data per vFlashWrite: escaping may grow it, so fill up to the packet size
    size_t budget = control_.GetMaxPacketSize() - 64;
    uint64_t done = 0;
    if (progress) progress(0, total);
    for (const auto& [address, data] : image) {
        size_t pos = 0;
        while (pos < data.size()) {
            uint32_t at = address + static_cast<uint32_t>(pos);
            std::string packet = "vFlashWrite:" + Hex32(at) + ":";
            size_t header = packet.size();
            size_t n = 0;
            while (pos + n < data.size() && packet.size() + 2 <= header + budget) {
                GdbClient::AppendEscaped(&packet, &data[pos + n], 1);
                n++;
            }
            if (!ControlCommand(packet, &reply, kFlashTimeoutMs) || reply != "OK") {
                *error = i18n::Format(i18n::kErrProgramFailed, {"0x" + Hex32(at)});
                finish_failed();
                return false;
            }
            pos += n;
            done += n;
            if (progress) progress(done, total);
        }
    }
    if (!ControlCommand("vFlashDone", &reply, kFlashTimeoutMs) || reply != "OK") {
        *error = i18n::Get(i18n::kErrFinishFailed);
        return false;
    }
    return true;
}

bool DebugSession::EraseAllFlash(std::string* error) {
    return ProgramFlash(Image(), true, nullptr, error);
}

bool DebugSession::VerifyImage(const Image& image, const Progress& progress, bool* match, uint32_t* mismatch,
                               std::string* error) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (running_) {
        *error = i18n::Get(i18n::kErrTargetRunning);
        return false;
    }
    uint64_t total = 0;
    for (const auto& [address, data] : image) {
        total += data.size();
    }
    uint64_t done = 0;
    *match = true;
    for (const auto& [address, data] : image) {
        for (size_t pos = 0; pos < data.size(); pos += kCrcBlock) {
            uint32_t n = static_cast<uint32_t>(std::min<size_t>(kCrcBlock, data.size() - pos));
            uint32_t at = address + static_cast<uint32_t>(pos);
            uint32_t crc = 0;
            if (!CrcLocked(at, n, &crc)) {
                *error = i18n::Format(i18n::kErrReadBackFailed, {"0x" + Hex32(at)});
                return false;
            }
            if (crc != Crc32(0xFFFFFFFF, &data[pos], n)) {
                *match = false;
                *mismatch = at;
                return true;
            }
            done += n;
            if (progress) progress(done, total);
        }
    }
    return true;
}

bool DebugSession::CrcLocked(uint32_t address, uint32_t length, uint32_t* crc) {
    std::string reply;
    if (!ControlCommand("qCRC:" + Hex32(address) + "," + Hex32(length), &reply, kCrcTimeoutMs) || reply.empty() ||
        reply[0] != 'C') {
        return false;
    }
    *crc = static_cast<uint32_t>(strtoul(reply.c_str() + 1, nullptr, 16));
    return true;
}

bool DebugSession::Holds(uint32_t address, const uint8_t* data, uint32_t length, bool* match) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    uint32_t crc = 0;
    if (running_ || !CrcLocked(address, length, &crc)) {
        return false;
    }
    *match = crc == Crc32(0xFFFFFFFF, data, length);
    return true;
}
