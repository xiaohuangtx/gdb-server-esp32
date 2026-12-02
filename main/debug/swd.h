#ifndef SWD_H
#define SWD_H

#include <driver/gpio.h>

#include <cstdint>

// Acknowledge of a transfer as sent by the target, plus errors seen by the host
enum SwdAck : uint8_t {
    kSwdAckOk = 1,
    kSwdAckWait = 2,
    kSwdAckFault = 4,
    kSwdAckNoResponse = 7,  // Line not driven (pulled up): no target, no power, wrong wiring
    kSwdAckParity = 8,      // Read data with a wrong parity bit
};

// Transfer request bits
static constexpr uint8_t kSwdAp = 1 << 0;    // APnDP
static constexpr uint8_t kSwdRead = 1 << 1;  // RnW
// Bits 2-3: register address A[3:2]

/**
 * Serial Wire Debug (ADIv5) bit-banged on two GPIOs, plus the optional
 * target reset pin. The host drives SWCLK; SWDIO is turned around between
 * host and target.
 *
 * The clock only needs to be roughly right: SWD is synchronous, so the
 * target does not mind the clock stopping while the task is preempted.
 *
 * Not thread-safe: Probe serializes all access.
 */
class Swd {
public:
    bool Init(gpio_num_t swclk, gpio_num_t swdio, gpio_num_t nrst);

    // 0 runs as fast as the GPIOs toggle
    void SetClock(uint32_t khz);
    uint32_t GetClock() const { return clock_khz_; }

    // Line reset, JTAG-to-SWD switch, line reset, idle. For SWJ-DP targets
    // that come up in JTAG mode, which is most of them.
    void JtagToSwd();
    // Selection alert and SWD activation code, for SWJ-DP v2 targets that
    // come up dormant (e.g. some newer multi-core chips)
    void DormantToSwd();

    // One packet. request: kSwdAp / kSwdRead | A[3:2] in bits 2-3.
    // data: the value read (may be nullptr), or the value to write. Returns an SwdAck.
    uint8_t Transfer(uint8_t request, uint32_t* data);

    // Raw bit sequences on SWDIO, LSB first of each byte (CMSIS-DAP
    // DAP_SWJ_Sequence / DAP_SWD_Sequence)
    void WriteSequence(const uint8_t* data, int bits);
    void ReadSequence(uint8_t* data, int bits);
    // Turnaround period in clock cycles (1-4), and whether WAIT / FAULT
    // responses are followed by a data phase (sticky overrun detection)
    void Configure(int turnaround, bool data_phase);

    // Pin bits as in CMSIS-DAP DAP_SWJ_Pins
    static constexpr uint8_t kPinSwclk = 1 << 0;
    static constexpr uint8_t kPinSwdio = 1 << 1;
    static constexpr uint8_t kPinReset = 1 << 7;
    // Sets the pins in "select" to "value"
    void SetPins(uint8_t value, uint8_t select);
    uint8_t GetPins();

    // SWDIO low for "cycles" clocks: lets a posted write complete before the
    // host goes quiet
    void Idle(int cycles);
    // Idle cycles lasting at least "us" microseconds at the current clock
    void IdleUs(uint32_t us);

    bool HasReset() const { return nrst_ != GPIO_NUM_NC; }
    // Open drain: asserted pulls the pin low, released lets it float high
    void SetReset(bool asserted);

private:
    void DriveSwdio(bool drive);
    inline void Delay();
    inline void ClockCycle();
    inline void WriteBit(uint32_t bit);
    inline uint32_t ReadBit();

    gpio_num_t swclk_ = GPIO_NUM_NC;
    gpio_num_t swdio_ = GPIO_NUM_NC;
    gpio_num_t nrst_ = GPIO_NUM_NC;
    uint32_t clock_khz_ = 0;
    uint32_t half_period_ = 0;  // CPU cycles
    uint32_t edge_ = 0;         // Cycle count at the last clock edge
    int turnaround_ = 1;
    bool data_phase_ = false;
};

#endif // SWD_H
