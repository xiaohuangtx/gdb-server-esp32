#ifndef DRIVER_CONFIG_H
#define DRIVER_CONFIG_H

#include <string>

/**
 * Driver settings, kept by µVision in the project as one argument string
 * (Options for Target > Debug / Utilities > Settings).
 */
struct DriverConfig {
    std::string host;  // Debugger address: gdb-xxxxxx.local or an IP
    int port = 3333;   // GDB server port
    bool reset_after_connect = true;
    // RTT channel 0 to µVision's Debug (printf) Viewer during a debug session
    bool rtt_printf = false;
    int rtt_port = 19021;  // The debugger's RTT port

    // Flash download (Utilities)
    bool erase_all = false;  // Erase the whole flash, not only the sectors the image uses
    bool program = true;
    bool verify = true;
    bool reset_run = true;  // Reset and run once done

    // "-H<host> -P<port> -R<0|1> -T<0|1> -TP<port> -FE<0|1> -FP<0|1> -FV<0|1> -FR<0|1>"
    std::string Format() const;
    // Unknown or missing options keep their defaults
    static DriverConfig Parse(const char* args);
};

#endif // DRIVER_CONFIG_H
