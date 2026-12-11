#ifndef PROBE_H
#define PROBE_H

#include "swd.h"
#include "dap.h"
#include "cortex_m.h"
#include "flash_driver.h"
#include "flm_store.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

/**
 * The debug probe: SWD pins, the connection to the target and what was
 * found on it (core, flash). Shared by the GDB server, the RTT server and the
 * admin page, which hold the mutex for every sequence of target accesses.
 *
 * A failed access may mean the target was reset, powered off or unplugged:
 * callers report it with OnError(), and the next Attach() connects again.
 */
class Probe {
public:
    static Probe& GetInstance() {
        static Probe instance;
        return instance;
    }
    Probe(const Probe&) = delete;
    Probe& operator=(const Probe&) = delete;

    // Pins from Kconfig, clock from NVS
    void Initialize();

    std::recursive_mutex& GetMutex() { return mutex_; }

    // The methods below need the mutex held

    // Connects if not connected yet (or since OnError). Does not change
    // whether the core runs or is halted.
    bool Attach();
    bool IsAttached() const { return attached_; }
    // After a failed access: reconnect on the next Attach(), unless the
    // target answered with FAULT (bad address), which leaves the link intact
    void OnError();
    // Connect again from scratch on the next Attach()
    void Disconnect() { attached_ = false; }
    // After the uploaded flash algorithms changed: choose the flash driver
    // again (a connected GDB sees it after reconnecting)
    void RedetectFlash();
    // Whether a target answers on the SWD port (line reset, IDCODE), without
    // attaching or changing anything on it. Cheap enough to poll, e.g. while
    // waiting for a board to be taken away. If not, the next Attach()
    // connects again from scratch.
    bool CheckPresent();
    // Breakpoints and fault catch off, core running, debug disabled. Stays
    // connected.
    void Detach();
    // Done with the target (nobody needs it connected): as Detach(), then the
    // debug power-up request withdrawn, so the target runs as with no probe
    // attached (BKPT faults instead of halting, low-power modes may power the
    // debug domain down). kIdle leaves a halted core as it is (someone
    // stopped it and expects it to stay so); kManual resumes it. The next
    // Attach() connects again. Returns whether it is released.
    enum class ReleaseReason { kNone, kIdle, kManual };
    bool Release(ReleaseReason reason);
    // Release() once nothing used the target (Attach()) for kIdleReleaseUs.
    // The caller makes sure nobody needs it connected meanwhile (GDB).
    // Called periodically; does not wait for the mutex.
    void ReleaseIfIdle();
    static constexpr int64_t kIdleReleaseUs = 30 * 1000 * 1000;
    // Halt on entry to the fault handlers (CortexM::SetFaultCatch): now if
    // connected, else when connecting
    void SetFaultCatch(bool enabled);
    // halt: stop at the reset vector. Uses NRST when wired, else SYSRESETREQ.
    bool Reset(bool halt);

    Dap& GetDap() { return dap_; }
    CortexM& GetCore() { return core_; }
    // nullptr if the chip has no flash driver
    FlashDriver* GetFlash() { return flash_.get(); }
    // Changes whenever the flash driver is dropped or replaced: a new driver
    // may well be at the old one's address
    uint32_t GetFlashGeneration() const { return flash_generation_; }
    // FlmStore id of the uploaded algorithm GetFlash() runs, -1 if built-in
    int GetFlmId() const { return flm_id_; }
    // What identifies the connected chip, read on Attach()
    const FlmRule& GetChip() const { return chip_; }

    // 0 = as fast as possible
    void SetClock(uint32_t khz, bool save);
    uint32_t GetClock() const { return clock_khz_; }

    // A CMSIS-DAP host drives the SWD port directly. It keeps its own view of
    // the debug port (SELECT, CSW, TAR), so nobody else may touch the target
    // meanwhile: Attach() fails while a host is active, and the next Attach()
    // after it connects again from scratch. One host at a time: another one
    // is refused until the first is done.
    enum class Host { kNone, kUsb, kNetwork };
    static const char* GetHostName(Host host);
    // Called for every packet the host sends that touches the target; nullptr
    // if another host is active. A USB host stays active until EndExternal()
    // or kExternalTimeoutUs without packets (one that went away is not noticed
    // otherwise); a network host (elaphureLink) until EndExternal(), which its
    // server calls when the connection ends.
    Swd* BeginExternal(Host host);
    // Nothing if another host is active
    void EndExternal(Host host);
    bool IsExternalActive() { return GetExternalHost() != Host::kNone; }
    // kNone if no host is active
    Host GetExternalHost();

    // For the admin page. Does not wait for the mutex: while another task
    // uses the target (e.g. flashing), the last known state is returned.
    enum class CoreState { kUnknown, kRunning, kHalted, kSleeping, kLockup };
    struct Status {
        bool attached = false;
        // Released (Release()) since the last connection, and why: the
        // fields below up to rdp_level are what that connection found
        ReleaseReason released = ReleaseReason::kNone;
        uint32_t idcode = 0;
        std::string core;
        std::string flash;
        uint32_t flash_start = 0;
        uint32_t flash_size = 0;
        uint32_t flash_readable = 0;  // FlashDriver::GetReadableSize()
        int flm_id = -1;  // GetFlmId()
        FlmRule chip = {};  // GetChip(), valid while attached
        int rdp_level = -1;  // Read protection of an STM32F0 / F1 / F3 (or compatible), -1 if not one
        CoreState state = CoreState::kUnknown;
        int fault = 0;  // Active exception if a fault handler (HardFault...), else 0
        std::string last_error;
        bool external = false;      // In use by a CMSIS-DAP host
        std::string external_host;  // Its name
    };
    Status GetStatus();

    // A GDB "load" is in progress: its algorithm and buffers are in the
    // target RAM between the packets, which RTT must not write meanwhile
    void SetFlashing(bool flashing) { flashing_ = flashing; }
    bool IsFlashing() const { return flashing_; }

private:
    Probe() : dap_(swd_), core_(dap_) {}

    bool WaitForReset(bool halt, bool* was_reset, bool* halted);
    void DetectFlash();
    void DropFlash();

    std::recursive_mutex mutex_;
    Swd swd_;
    Dap dap_;
    CortexM core_;
    std::unique_ptr<FlashDriver> flash_;
    uint32_t flash_generation_ = 0;
    int flm_id_ = -1;
    FlmRule chip_ = {};
    bool attached_ = false;
    // Last Attach() while connected, for ReleaseIfIdle()
    std::atomic<int64_t> last_use_us_ = 0;
    uint32_t clock_khz_ = 0;
    // 0 while no host is active
    std::atomic<int64_t> external_until_us_ = 0;
    std::atomic<Host> external_host_ = Host::kNone;
    std::atomic<bool> flashing_ = false;

    std::mutex status_mutex_;  // Guards status_
    Status status_;
};

#endif // PROBE_H
