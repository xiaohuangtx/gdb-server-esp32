#include "fault_monitor.h"
#include "fault_analyzer.h"
#include "probe.h"

#include <esp_log.h>
#include <esp_timer.h>

#define TAG "FaultMonitor"

static constexpr uint32_t kSLockup = 1 << 19;  // DHCSR
static constexpr uint32_t kIpsrMask = 0x1FF;

const char* FaultMonitor::GetStateName(State state) {
    switch (state) {
        case State::kArmed: return "armed";
        case State::kCaught: return "caught";
        case State::kGdb: return "gdb";
        case State::kExternal: return "external";
        case State::kReleased: return "released";
        case State::kLost: return "lost";
        default: return "off";
    }
}

bool FaultMonitor::Start() {
    auto& probe = Probe::GetInstance();
    if (!probe.Attach()) {
        return false;
    }
    probe.SetFaultCatch(true);
    if (!probe.IsAttached()) {
        // Not left on for the next connection with nobody watching
        probe.SetFaultCatch(false);
        return false;
    }
    unreachable_since_us_ = 0;
    state_ = State::kArmed;
    ESP_LOGI(TAG, "Watching for faults");
    return true;
}

void FaultMonitor::Stop() {
    End(State::kOff, state_ == State::kArmed);
}

void FaultMonitor::OnGdbConnected() {
    if (state_ == State::kArmed) {
        End(State::kGdb, false);
    }
}

void FaultMonitor::End(State state, bool catch_off) {
    if (catch_off) {
        Probe::GetInstance().SetFaultCatch(false);
    }
    if (state_ == State::kArmed && state != State::kCaught) {
        ESP_LOGI(TAG, "Stopped watching for faults (%s)", GetStateName(state));
    }
    state_ = state;
}

bool FaultMonitor::Poll() {
    if (state_ != State::kArmed) {
        return false;
    }
    auto& probe = Probe::GetInstance();
    // Held: in use right now (flashing, GDB connecting...), next time
    std::unique_lock<std::recursive_mutex> lock(probe.GetMutex(), std::try_to_lock);
    if (!lock.owns_lock() || state_ != State::kArmed) {
        return false;
    }
    if (probe.IsExternalActive()) {
        End(State::kExternal, true);
        return false;
    }
    auto& core = probe.GetCore();
    // Turned off by Probe::Release / Detach
    if (!core.GetFaultCatch()) {
        End(State::kReleased, false);
        return false;
    }
    // Reconnects after a power cycle, which sets fault catch up again; gives
    // up on a target gone for good
    if (!probe.Attach()) {
        int64_t now = esp_timer_get_time();
        if (unreachable_since_us_ == 0) {
            unreachable_since_us_ = now;
        } else if (now - unreachable_since_us_ >= kLostTimeoutUs) {
            End(State::kLost, true);
        }
        return false;
    }
    unreachable_since_us_ = 0;
    bool halted = false;
    if (!core.IsHalted(&halted)) {
        probe.OnError();
        return false;
    }
    bool lockup = core.GetLastDhcsr() & kSLockup;
    if (!halted && !lockup) {
        return false;
    }
    if (halted) {
        // Halted by someone else (reset and halt, a BKPT): not a fault
        uint32_t xpsr = 0;
        if (!core.ReadRegister(kRegXpsr, &xpsr)) {
            probe.OnError();
            return false;
        }
        if (!lockup && !FaultAnalyzer::IsFault(xpsr & kIpsrMask)) {
            return false;
        }
    } else if (!core.Halt()) {
        // Locked up without fault catch halting it first (e.g. a bad vector
        // table at reset): halting changes nothing
        probe.OnError();
        return false;
    }
    FaultReport report;
    report.lockup = lockup;
    if (!FaultAnalyzer::GetInstance().Analyze("monitor", &report)) {
        probe.OnError();
        return false;
    }
    // The core stays halted at the fault; resuming it runs the firmware's
    // handler as without a debugger
    End(State::kCaught, true);
    ESP_LOGW(TAG, "Caught %s%s, faulting pc 0x%08lx, core halted",
             FaultAnalyzer::GetExceptionName(report.exception).c_str(), report.lockup ? " (lockup)" : "",
             (unsigned long)report.stacked[6]);
    return true;
}
