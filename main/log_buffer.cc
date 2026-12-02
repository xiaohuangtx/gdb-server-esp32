#include "log_buffer.h"

#include <esp_log.h>
#include <esp_rom_caps.h>
#include <sdkconfig.h>
#include <sys/reent.h>
#include <unistd.h>

#include <cstdio>

#if ESP_ROM_NEEDS_SWSETUP_WORKAROUND
extern "C" int __swsetup_r(struct _reent*, FILE*);
#endif

static constexpr size_t kPsramSize = 32 * 1024;
static constexpr size_t kInternalSize = 8 * 1024;

void LogBuffer::Start() {
#if CONFIG_LIBC_PICOLIBC
    ESP_LOGW("LogBuffer", "Not supported with picolibc, the admin page shows no log");
#else
    if (stdout_ != nullptr || !ring_.Init(kPsramSize, kInternalSize)) {
        return;
    }

    FILE* console = _REENT_STDOUT(_GLOBAL_REENT);
    fflush(console);
    console_fd_ = fileno(console);
    stdout_ = fwopen(this, Write);
    FILE* err = fwopen(this, Write);
    if (stdout_ == nullptr || err == nullptr) {
        return;
    }
    setvbuf(stdout_, nullptr, _IOLBF, 256);
    setvbuf(err, nullptr, _IONBF, 0);
#if ESP_ROM_NEEDS_SWSETUP_WORKAROUND
    // As esp_libc_init_global_stdio() does: keeps the ROM printf (32-bit
    // time_t) from setting up these streams itself
    __swsetup_r(_GLOBAL_REENT, stdout_);
    __swsetup_r(_GLOBAL_REENT, err);
#endif
    // Tasks copy the global streams when they are created...
    _REENT_STDOUT(_GLOBAL_REENT) = stdout_;
    _REENT_STDERR(_GLOBAL_REENT) = err;
    // ...so the running one is set by hand
    stdout = stdout_;
    stderr = err;
    // ESP_LOGx from tasks that existed before (esp_timer) still gets here
    esp_log_set_vprintf(Vprintf);

    static const char kNote[] = "--- Earlier boot messages are only on the serial console ---\n";
    ring_.Append(kNote, sizeof(kNote) - 1);
#endif
}

int LogBuffer::Write(void* cookie, const char* data, int length) {
    auto* self = static_cast<LogBuffer*>(cookie);
    // The console driver converts line endings, as for the original stream
    for (int done = 0; done < length;) {
        int n = write(self->console_fd_, data + done, length - done);
        if (n <= 0) {
            break;
        }
        done += n;
    }
    self->ring_.Append(data, length);
    return length;
}

int LogBuffer::Vprintf(const char* format, va_list args) {
    return vfprintf(GetInstance().stdout_, format, args);
}
