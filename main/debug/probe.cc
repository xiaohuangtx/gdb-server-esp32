#include "probe.h"
#include "stm32_flash.h"
#include "stm32_protect.h"
#include "flm_flash.h"
#include "flm_store.h"
#include "fault_analyzer.h"
#include "settings.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "Probe"

static constexpr int kResetPulseMs = 20;
// A host that stopped sending without DAP_Disconnect (crashed, unplugged)
static constexpr int64_t kExternalTimeoutUs = 3 * 1000 * 1000;
static constexpr int64_t kResetTimeoutUs = 1000 * 1000;

// DHCSR status bits
static constexpr uint32_t kSHalt = 1 << 17;
static constexpr uint32_t kSSleep = 1 << 18;
static constexpr uint32_t kSLockup = 1 << 19;
static constexpr uint32_t kSResetSt = 1 << 25;
static constexpr uint32_t kIcsr = 0xE000ED04;
static constexpr uint32_t kVectActive = 0x1FF;

void Probe::Initialize() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    swd_.Init(static_cast<gpio_num_t>(CONFIG_SWD_SWCLK_GPIO), static_cast<gpio_num_t>(CONFIG_SWD_SWDIO_GPIO),
              static_cast<gpio_num_t>(CONFIG_SWD_NRST_GPIO));
    Settings settings("swd");
    clock_khz_ = settings.GetInt("clock_khz", CONFIG_SWD_CLOCK_KHZ);
    swd_.SetClock(clock_khz_);
}

void Probe::SetClock(uint32_t khz, bool save) {
    clock_khz_ = khz;
    if (!IsExternalActive()) {
        swd_.SetClock(khz);
    }
    if (save) {
        Settings settings("swd", true);
        settings.SetInt("clock_khz", khz);
    }
    ESP_LOGI(TAG, "SWD clock %lu kHz%s", (unsigned long)khz, khz == 0 ? " (as fast as possible)" : "");
}

const char* Probe::GetHostName(Host host) {
    switch (host) {
        case Host::kUsb: return "USB CMSIS-DAP";
        case Host::kNetwork: return "elaphureLink";
        default: return "";
    }
}

Swd* Probe::BeginExternal(Host host) {
    Host active = GetExternalHost();
    if (active != Host::kNone && active != host) {
        return nullptr;
    }
    if (active == Host::kNone) {
        ESP_LOGI(TAG, "%s host active, GDB and RTT paused", GetHostName(host));
    }
    // Host first: readers check external_until_us_ before it
    external_host_ = host;
    external_until_us_ = host == Host::kUsb ? esp_timer_get_time() + kExternalTimeoutUs : INT64_MAX;
    if (active == Host::kNone) {
        if (attached_) {
            attached_ = false;
            DropFlash();
        }
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_ = Status();
        status_.external = true;
        status_.external_host = GetHostName(host);
        status_.last_error = std::string(GetHostName(host)) + " 正在使用";
    }
    return &swd_;
}

void Probe::EndExternal(Host host) {
    if (external_until_us_ != 0 && external_host_ == host) {
        external_until_us_ = 0;
        external_host_ = Host::kNone;
        ESP_LOGI(TAG, "%s host done", GetHostName(host));
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.external = false;
        status_.external_host.clear();
        status_.last_error.clear();
    }
}

Probe::Host Probe::GetExternalHost() {
    int64_t until = external_until_us_;
    if (until == 0) {
        return Host::kNone;
    }
    Host host = external_host_;
    if (esp_timer_get_time() < until) {
        return host;
    }
    EndExternal(host);  // A USB host that stopped sending
    return Host::kNone;
}

bool Probe::Attach() {
    if (attached_) {
        last_use_us_ = esp_timer_get_time();
        return true;
    }
    if (IsExternalActive()) {
        return false;
    }
    DropFlash();
    // The host may have changed these
    swd_.SetClock(clock_khz_);
    swd_.Configure(1, false);
    std::string error;
    if (!dap_.Connect()) {
        error = "目标无响应，检查接线、目标供电和 SWD 时钟";
    } else if (!core_.Attach()) {
        char text[96];
        snprintf(text, sizeof(text), "找到调试端口（IDCODE 0x%08lx），但访问内核失败",
                 (unsigned long)dap_.GetIdcode());
        error = text;
    }
    if (!error.empty()) {
        std::lock_guard<std::mutex> lock(status_mutex_);
        if (status_.last_error != error || status_.attached) {
            ESP_LOGW(TAG, "Attach failed: %s", error.c_str());
        }
        status_ = Status();
        status_.last_error = error;
        return false;
    }

    DetectFlash();
    int rdp_level = Stm32Protection::Read(dap_, core_.GetCpuid(), chip_.rom_id).level;
    if (rdp_level > 0) {
        ESP_LOGW(TAG, "Read protection Level %d: the flash cannot be read or programmed", rdp_level);
    }
    attached_ = true;
    last_use_us_ = esp_timer_get_time();
    ESP_LOGI(TAG, "Attached: IDCODE 0x%08lx, %s, %s", (unsigned long)dap_.GetIdcode(), core_.GetName().c_str(),
             flash_ ? flash_->GetName().c_str() : "no flash driver");

    std::lock_guard<std::mutex> lock(status_mutex_);
    status_ = Status();
    status_.attached = true;
    status_.idcode = dap_.GetIdcode();
    status_.core = core_.GetName();
    if (flash_) {
        status_.flash = flash_->GetName();
        status_.flash_start = flash_->GetStart();
        status_.flash_size = flash_->GetSize();
        status_.flash_readable = flash_->GetReadableSize();
    }
    status_.flm_id = flm_id_;
    status_.chip = chip_;
    status_.rdp_level = rdp_level;
    return true;
}

void Probe::DropFlash() {
    flash_.reset();
    flm_id_ = -1;
    flash_generation_++;
}

// An uploaded algorithm that is forced or whose rule matches, else the
// default one the user set, else the built-in driver, else an uploaded
// algorithm without a rule (see FlmStore)
void Probe::DetectFlash() {
    DropFlash();
    chip_ = FlmStore::ReadSignature(dap_, core_.GetCpuid());
    ESP_LOGI(TAG, "Chip: CPUID 0x%08lx, ROM table 0x%08lx, ID register %s0x%08lx = 0x%03lx",
             (unsigned long)chip_.cpuid, (unsigned long)chip_.rom_id, chip_.mask ? "" : "none, ",
             (unsigned long)chip_.addr, (unsigned long)chip_.value);
    auto& store = FlmStore::GetInstance();
    int id = store.Select(dap_, chip_, false);
    if (id < 0) {
        // Set on purpose: rather than the built-in driver
        id = store.SelectDefault(dap_);
    }
    if (id < 0) {
        flash_ = Stm32Flash::Detect(dap_, core_);
        if (flash_) {
            return;
        }
        id = store.Select(dap_, chip_, true);
    }
    std::vector<uint8_t> record;
    if (id >= 0 && store.Read(id, &record)) {
        auto flm = std::make_unique<FlmFlash>(dap_, core_, std::move(record));
        flm->ProbeReadableSize();
        flash_ = std::move(flm);
        flm_id_ = id;
    }
}

void Probe::RedetectFlash() {
    if (!attached_) {
        return;  // The next Attach() does it
    }
    DetectFlash();
    ESP_LOGI(TAG, "Flash driver: %s", flash_ ? flash_->GetName().c_str() : "none");
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_.flash = flash_ ? flash_->GetName() : "";
    status_.flash_start = flash_ ? flash_->GetStart() : 0;
    status_.flash_size = flash_ ? flash_->GetSize() : 0;
    status_.flash_readable = flash_ ? flash_->GetReadableSize() : 0;
    status_.flm_id = flm_id_;
    status_.chip = chip_;
}

void Probe::OnError() {
    if (!attached_ || dap_.LastFailedWithFault()) {
        return;
    }
    ESP_LOGW(TAG, "Target access failed (ack %d), reconnecting on next access", dap_.GetLastAck());
    attached_ = false;
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_.attached = false;
    status_.state = CoreState::kUnknown;
    status_.fault = 0;
    status_.last_error = "访问目标失败，下次访问时重新连接";
}

bool Probe::CheckPresent() {
    if (IsExternalActive()) {
        return false;
    }
    // The host may have changed these
    swd_.SetClock(clock_khz_);
    swd_.Configure(1, false);
    if (dap_.Connect()) {
        // Only looked: no debug power left requested
        if (!attached_) {
            dap_.PowerDown();
        }
        return true;
    }
    OnError();
    return false;
}

void Probe::Detach() {
    if (!attached_) {
        // Not set up again on the next connection, with nobody debugging
        core_.SetFaultCatch(false, false);
        core_.ForgetAll();
    } else if (!core_.Detach()) {
        OnError();
    }
}

bool Probe::Release(ReleaseReason reason) {
    if (!attached_) {
        return true;
    }
    bool halted = false;
    if (!core_.IsHalted(&halted)) {
        OnError();
        return !attached_;
    }
    if (halted && reason != ReleaseReason::kManual) {
        return false;
    }
    if (!core_.Detach() || !dap_.PowerDown()) {
        OnError();
        return !attached_;
    }
    attached_ = false;
    DropFlash();
    if (reason == ReleaseReason::kIdle) {
        ESP_LOGI(TAG, "Released the target after %d s unused: debug off", (int)(kIdleReleaseUs / 1000000));
    } else {
        ESP_LOGI(TAG, "Released the target on request: debug off%s", halted ? ", core resumed" : "");
    }
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_.attached = false;
    status_.released = reason;
    status_.state = CoreState::kUnknown;
    status_.fault = 0;
    status_.last_error.clear();
    return true;
}

void Probe::ReleaseIfIdle() {
    if (esp_timer_get_time() - last_use_us_ < kIdleReleaseUs) {
        return;
    }
    // Held: in use right now
    std::unique_lock<std::recursive_mutex> lock(mutex_, std::try_to_lock);
    if (lock.owns_lock() && attached_ && esp_timer_get_time() - last_use_us_ >= kIdleReleaseUs) {
        Release(ReleaseReason::kIdle);
    }
}

void Probe::SetFaultCatch(bool enabled) {
    if (!core_.SetFaultCatch(enabled, attached_)) {
        OnError();
    }
}

// After a reset was triggered: whether the core went through it (S_RESET_ST,
// or the debug port dropped), and, if halt, waits for it to stop at the
// reset vector. Returns false if the target cannot be reached.
bool Probe::WaitForReset(bool halt, bool* was_reset, bool* halted) {
    *was_reset = false;
    *halted = false;
    int64_t start = esp_timer_get_time();
    bool first = true;
    bool reachable = false;
    while (esp_timer_get_time() - start < kResetTimeoutUs) {
        reachable = false;
        if (!core_.IsHalted(halted)) {
            // Some chips drop the debug connection while in reset
            *was_reset = true;
            first = false;
            if (!dap_.Connect()) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            continue;
        }
        reachable = true;
        if (core_.GetLastDhcsr() & kSResetSt) {
            *was_reset = true;
        }
        // No reset seen right after triggering it: it did not happen
        if (first && !*was_reset) {
            return true;
        }
        first = false;
        if (!halt || *halted) {
            return true;
        }
        vTaskDelay(1);
    }
    // Did not halt at the reset vector: the caller halts it where it is
    return reachable;
}

bool Probe::Reset(bool halt) {
    if (!Attach()) {
        return false;
    }
    // Vector catch needs C_DEBUGEN, which a GDB detach turns off. Reading
    // DHCSR also clears S_RESET_ST, which then tells whether the reset happened.
    bool halted = false;
    if (!core_.Attach() || !core_.IsHalted(&halted) || !core_.SetResetVectorCatch(halt)) {
        OnError();
        return false;
    }
    bool was_reset = false;
    bool ok = false;
    if (swd_.HasReset()) {
        swd_.SetReset(true);
        vTaskDelay(pdMS_TO_TICKS(kResetPulseMs));
        swd_.SetReset(false);
        vTaskDelay(pdMS_TO_TICKS(kResetPulseMs));
        ok = WaitForReset(halt, &was_reset, &halted);
        if (ok && !was_reset) {
            ESP_LOGW(TAG, "NRST (GPIO%d) had no effect, not connected? Using SYSRESETREQ", CONFIG_SWD_NRST_GPIO);
        }
    }
    if (!was_reset) {
        core_.RequestReset();
        vTaskDelay(pdMS_TO_TICKS(kResetPulseMs));
        ok = WaitForReset(halt, &was_reset, &halted);
        if (ok && !was_reset) {
            ESP_LOGW(TAG, "The core did not report a reset");
        }
    }
    // The debug setup (DEMCR, breakpoint units) may not survive a reset on
    // every chip: set it up again, with GDB's breakpoints
    ok = ok && core_.Attach();
    if (ok && halt && !halted) {
        // Vector catch did not work: stop as early as we can
        ok = core_.Halt();
    }
    if (!ok || !core_.SetResetVectorCatch(false)) {
        ESP_LOGW(TAG, "Target did not come out of reset");
        OnError();
        return false;
    }
    ESP_LOGI(TAG, "Target reset%s", halt ? ", halted" : "");
    return true;
}

Probe::Status Probe::GetStatus() {
    IsExternalActive();  // Ends a timed out host session
    std::unique_lock<std::recursive_mutex> lock(mutex_, std::try_to_lock);
    if (lock.owns_lock() && attached_) {
        bool halted = false;
        CoreState state = CoreState::kUnknown;
        if (core_.IsHalted(&halted)) {
            uint32_t dhcsr = core_.GetLastDhcsr();
            state = dhcsr & kSLockup ? CoreState::kLockup
                    : dhcsr & kSHalt ? CoreState::kHalted
                    : dhcsr & kSSleep ? CoreState::kSleeping
                                      : CoreState::kRunning;
            // Readable while the core runs: e.g. stuck in a HardFault handler
            uint32_t icsr = 0;
            int fault = 0;
            if (dap_.Read32(kIcsr, &icsr) && FaultAnalyzer::IsFault(icsr & kVectActive)) {
                fault = icsr & kVectActive;
            }
            std::lock_guard<std::mutex> status_lock(status_mutex_);
            status_.state = state;
            status_.fault = fault;
        } else {
            OnError();
        }
    }
    std::lock_guard<std::mutex> status_lock(status_mutex_);
    return status_;
}
