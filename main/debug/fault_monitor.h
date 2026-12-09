#ifndef FAULT_MONITOR_H
#define FAULT_MONITOR_H

#include <atomic>
#include <cstdint>

/**
 * Watches the target for faults while no debugger is connected: fault catch
 * (CortexM::SetFaultCatch) halts the core on entry to a fault handler, Poll()
 * sees it and analyzes it (FaultAnalyzer, source "monitor") with every
 * register as it was when the fault happened. The core stays halted there.
 *
 * Started from the admin page, not kept across reboots. Ends when a fault is
 * caught, when GDB or a CMSIS-DAP host takes the target, when the target is
 * released (Probe::Release turns fault catch off), when the target stays
 * unreachable for kLostTimeoutUs or on request.
 */
class FaultMonitor {
public:
    static FaultMonitor& GetInstance() {
        static FaultMonitor instance;
        return instance;
    }
    FaultMonitor(const FaultMonitor&) = delete;
    FaultMonitor& operator=(const FaultMonitor&) = delete;

    enum class State : uint8_t {
        kOff,       // Never started, or stopped on request
        kArmed,     // Watching
        kCaught,    // Caught a fault: the core is halted at it
        kGdb,       // Ended: GDB connected (its own fault catch setting applies)
        kExternal,  // Ended: a CMSIS-DAP host took the target
        kReleased,  // Ended: fault catch was turned off (target released)
        kLost,      // Ended: the target did not answer for kLostTimeoutUs
    };
    static const char* GetStateName(State state);
    State GetState() const { return state_; }
    bool IsArmed() const { return state_ == State::kArmed; }

    // The methods below need Probe's mutex held

    // Target attached, no GDB connected
    bool Start();
    // On request: fault catch off, nothing else changed on the target
    void Stop();
    // GDB took the target: leaves fault catch to it
    void OnGdbConnected();

    // Called periodically (kPollIntervalUs), does not wait for Probe's mutex.
    // Returns whether a fault was caught.
    bool Poll();
    static constexpr int64_t kPollIntervalUs = 200 * 1000;
    // A target unreachable this long is gone (SWD unplugged, powered off);
    // a shorter outage (reset, brief power cycle) is ridden through
    static constexpr int64_t kLostTimeoutUs = 3 * 1000 * 1000;

private:
    FaultMonitor() = default;

    void End(State state, bool catch_off);

    std::atomic<State> state_ = State::kOff;
    // Since when Attach() has been failing, 0 while reachable
    int64_t unreachable_since_us_ = 0;
};

#endif // FAULT_MONITOR_H
