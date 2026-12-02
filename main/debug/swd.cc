#include "swd.h"

#include <esp_cpu.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <hal/gpio_ll.h>

#define TAG "Swd"

static gpio_dev_t* const kGpio = GPIO_LL_GET_HW(GPIO_PORT_0);

// LSB first. From ADIv5.2 B5.2.2 / B5.3.4.
// At least 50 cycles high, 0xE79E, at least 50 cycles high, 2+ idle cycles
static const uint8_t kJtagToSwd[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0x9e, 0xe7,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0x00,
};
// At least 8 cycles high, 128-bit selection alert, 4 cycles low, SWD
// activation code 0x1A, line reset, 2+ idle cycles
static const uint8_t kDormantToSwd[] = {
    0xff,
    0x92, 0xf3, 0x09, 0x62, 0x95, 0x2d, 0x85, 0x86,
    0xe9, 0xaf, 0xdd, 0xe3, 0xa2, 0x0e, 0xbc, 0x19,
    0xa0, 0xf1, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0x00,
};

bool Swd::Init(gpio_num_t swclk, gpio_num_t swdio, gpio_num_t nrst) {
    swclk_ = swclk;
    swdio_ = swdio;
    nrst_ = nrst;

    gpio_config_t config = {};
    config.pin_bit_mask = 1ULL << swclk_;
    // Input enabled too, so the level can be read back (DAP_SWJ_Pins)
    config.mode = GPIO_MODE_INPUT_OUTPUT;
    if (gpio_config(&config) != ESP_OK) {
        return false;
    }
    // Input stays enabled: the direction is switched by the output enable only
    config.pin_bit_mask = 1ULL << swdio_;
    config.mode = GPIO_MODE_INPUT_OUTPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    if (gpio_config(&config) != ESP_OK) {
        return false;
    }
    gpio_set_level(swclk_, 1);
    gpio_set_level(swdio_, 1);
    // Strong drivers make the edges ring on flying leads, which some targets
    // count as extra clocks (see CONFIG_SWD_DRIVE_STRENGTH)
    gpio_set_drive_capability(swclk_, static_cast<gpio_drive_cap_t>(CONFIG_SWD_DRIVE_STRENGTH));
    gpio_set_drive_capability(swdio_, static_cast<gpio_drive_cap_t>(CONFIG_SWD_DRIVE_STRENGTH));

    if (nrst_ != GPIO_NUM_NC) {
        config.pin_bit_mask = 1ULL << nrst_;
        config.mode = GPIO_MODE_INPUT_OUTPUT_OD;
        config.pull_up_en = GPIO_PULLUP_ENABLE;
        if (gpio_config(&config) != ESP_OK) {
            nrst_ = GPIO_NUM_NC;
        } else {
            gpio_set_level(nrst_, 1);
        }
    }
    ESP_LOGI(TAG, "SWCLK GPIO%d, SWDIO GPIO%d, NRST %s%d", swclk_, swdio_,
             nrst_ == GPIO_NUM_NC ? "none " : "GPIO", nrst_ == GPIO_NUM_NC ? -1 : nrst_);
    return true;
}

void Swd::SetClock(uint32_t khz) {
    clock_khz_ = khz;
    if (khz == 0) {
        half_period_ = 0;
        return;
    }
    // Above ~3.4 MHz (ESP32-S3 at 240 MHz) the GPIO writes are the limit
    uint32_t cycles_per_us = esp_rom_get_cpu_ticks_per_us();
    half_period_ = cycles_per_us * 1000 / (2 * khz);
}

// Counted from the previous edge, so the time the GPIO writes take is part
// of the half period rather than added to it
inline void Swd::Delay() {
    if (half_period_ == 0) {
        return;
    }
    uint32_t now;
    do {
        now = esp_cpu_get_cycle_count();
    } while (now - edge_ < half_period_);
    edge_ = now;
}

// The target samples SWDIO on the rising edge and changes it after the rising
// edge, so the host sets / samples SWDIO while SWCLK is low
inline void Swd::ClockCycle() {
    gpio_ll_set_level(kGpio, swclk_, 0);
    Delay();
    gpio_ll_set_level(kGpio, swclk_, 1);
    Delay();
}

inline void Swd::WriteBit(uint32_t bit) {
    gpio_ll_set_level(kGpio, swdio_, bit & 1);
    ClockCycle();
}

inline uint32_t Swd::ReadBit() {
    gpio_ll_set_level(kGpio, swclk_, 0);
    Delay();
    uint32_t bit = gpio_ll_get_level(kGpio, swdio_);
    gpio_ll_set_level(kGpio, swclk_, 1);
    Delay();
    return bit;
}

void Swd::DriveSwdio(bool drive) {
    if (drive) {
        gpio_ll_output_enable(kGpio, swdio_);
    } else {
        gpio_ll_output_disable(kGpio, swdio_);
    }
}

void Swd::WriteSequence(const uint8_t* data, int bits) {
    DriveSwdio(true);
    for (int i = 0; i < bits; i++) {
        WriteBit(data[i / 8] >> (i % 8));
    }
    gpio_ll_set_level(kGpio, swdio_, 1);
}

void Swd::ReadSequence(uint8_t* data, int bits) {
    DriveSwdio(false);
    for (int i = 0; i < bits; i++) {
        if (i % 8 == 0) {
            data[i / 8] = 0;
        }
        data[i / 8] |= ReadBit() << (i % 8);
    }
}

void Swd::Configure(int turnaround, bool data_phase) {
    turnaround_ = turnaround < 1 ? 1 : turnaround > 4 ? 4 : turnaround;
    data_phase_ = data_phase;
}

void Swd::SetPins(uint8_t value, uint8_t select) {
    if (select & kPinSwclk) {
        gpio_ll_set_level(kGpio, swclk_, (value & kPinSwclk) ? 1 : 0);
    }
    if (select & kPinSwdio) {
        DriveSwdio(true);
        gpio_ll_set_level(kGpio, swdio_, (value & kPinSwdio) ? 1 : 0);
    }
    if ((select & kPinReset) && nrst_ != GPIO_NUM_NC) {
        gpio_set_level(nrst_, (value & kPinReset) ? 1 : 0);
    }
}

uint8_t Swd::GetPins() {
    uint8_t pins = 0;
    if (gpio_ll_get_level(kGpio, swclk_)) {
        pins |= kPinSwclk;
    }
    if (gpio_ll_get_level(kGpio, swdio_)) {
        pins |= kPinSwdio;
    }
    // Without a reset pin, report it released
    if (nrst_ == GPIO_NUM_NC || gpio_get_level(nrst_)) {
        pins |= kPinReset;
    }
    return pins;
}

void Swd::JtagToSwd() {
    WriteSequence(kJtagToSwd, sizeof(kJtagToSwd) * 8);
}

void Swd::DormantToSwd() {
    WriteSequence(kDormantToSwd, sizeof(kDormantToSwd) * 8);
}

void Swd::Idle(int cycles) {
    DriveSwdio(true);
    gpio_ll_set_level(kGpio, swdio_, 0);
    for (int i = 0; i < cycles; i++) {
        ClockCycle();
    }
    gpio_ll_set_level(kGpio, swdio_, 1);
}

uint8_t Swd::Transfer(uint8_t request, uint32_t* data) {
    // Start, APnDP, RnW, A2, A3, parity, stop, park
    uint32_t parity = __builtin_popcount(request & 0x0F) & 1;
    uint32_t header = 1 | ((request & 0x0F) << 1) | (parity << 5) | (0 << 6) | (1 << 7);
    DriveSwdio(true);
    for (int i = 0; i < 8; i++) {
        WriteBit(header >> i);
    }

    // Turnaround, then the target drives the acknowledge
    DriveSwdio(false);
    for (int i = 0; i < turnaround_; i++) {
        ClockCycle();
    }
    uint8_t ack = ReadBit();
    ack |= ReadBit() << 1;
    ack |= ReadBit() << 2;

    bool read = request & kSwdRead;
    if (ack == kSwdAckOk) {
        if (read) {
            uint32_t value = 0;
            for (int i = 0; i < 32; i++) {
                value |= ReadBit() << i;
            }
            uint32_t parity_bit = ReadBit();
            if (((__builtin_popcount(value) & 1) ^ parity_bit) != 0) {
                ack = kSwdAckParity;
            }
            if (data != nullptr) {
                *data = value;
            }
            for (int i = 0; i < turnaround_; i++) {
                ClockCycle();  // Turnaround back to the host
            }
            DriveSwdio(true);
        } else {
            for (int i = 0; i < turnaround_; i++) {
                ClockCycle();  // Turnaround back to the host
            }
            DriveSwdio(true);
            uint32_t value = *data;
            for (int i = 0; i < 32; i++) {
                WriteBit(value >> i);
            }
            WriteBit(__builtin_popcount(value) & 1);
        }
        gpio_ll_set_level(kGpio, swdio_, 1);
        return ack;
    }

    if (ack == kSwdAckWait || ack == kSwdAckFault) {
        // With overrun detection on, the target still expects a data phase
        if (data_phase_ && read) {
            for (int i = 0; i < 32 + 1; i++) {
                ClockCycle();
            }
        }
        for (int i = 0; i < turnaround_; i++) {
            ClockCycle();
        }
        DriveSwdio(true);
        if (data_phase_ && !read) {
            gpio_ll_set_level(kGpio, swdio_, 0);
            for (int i = 0; i < 32 + 1; i++) {
                ClockCycle();
            }
        }
        gpio_ll_set_level(kGpio, swdio_, 1);
        return ack;
    }

    // Protocol error: clock out a whole data phase so the target, if it did
    // see the request, ends up idle again
    for (int i = 0; i < turnaround_ + 32 + 1; i++) {
        ClockCycle();
    }
    DriveSwdio(true);
    gpio_ll_set_level(kGpio, swdio_, 1);
    return ack;
}

void Swd::IdleUs(uint32_t us) {
    // At "as fast as possible" a cycle takes ~0.23 us (ESP32-S3)
    uint32_t khz = clock_khz_ != 0 ? clock_khz_ : 4300;
    Idle(us * khz / 1000 + 1);
}

void Swd::SetReset(bool asserted) {
    if (nrst_ != GPIO_NUM_NC) {
        gpio_set_level(nrst_, asserted ? 0 : 1);
    }
}
