#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "button.h"

// Main event bits
#define MAIN_EVENT_SCHEDULE             (1 << 0)

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    /**
     * Initialize the application
     * Sets up the SWD pins, starts Wi-Fi (asynchronously) and the GDB and
     * RTT servers.
     */
    void Initialize();

    /**
     * Run the main event loop
     * This function runs in the main task and never returns.
     */
    void Run();

    /**
     * Schedule a callback to be executed in the main task
     */
    void Schedule(std::function<void()>&& callback);

    // "<prefix>-XXXXXX": hostname, mDNS name (lower case) and hotspot SSID
    const std::string& GetDeviceName() const { return device_name_; }
    // "<device name>.local", lower case
    std::string GetMdnsHostname() const;

private:
    Application();
    ~Application();

    void InitializeButtons();
    void StartMdns();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    EventGroupHandle_t event_group_ = nullptr;
    std::unique_ptr<Button> boot_button_;
    std::string device_name_;
    bool mdns_started_ = false;
};

#endif // _APPLICATION_H_
