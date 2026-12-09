#include "driver_config.h"

#include <cstdlib>
#include <cstring>

std::string DriverConfig::Format() const {
    std::string out = "-H" + host + " -P" + std::to_string(port);
    out += std::string(" -R") + (reset_after_connect ? "1" : "0");
    out += std::string(" -FE") + (erase_all ? "1" : "0");
    out += std::string(" -FP") + (program ? "1" : "0");
    out += std::string(" -FV") + (verify ? "1" : "0");
    out += std::string(" -FR") + (reset_run ? "1" : "0");
    return out;
}

DriverConfig DriverConfig::Parse(const char* args) {
    DriverConfig config;
    if (args == nullptr) {
        return config;
    }
    const char* p = args;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p != '-') {
            // Not ours (e.g. left over from another driver): skip the word
            while (*p != '\0' && *p != ' ') {
                p++;
            }
            continue;
        }
        p++;
        const char* end = p;
        while (*end != '\0' && *end != ' ' && *end != '\t') {
            end++;
        }
        std::string word(p, end);
        auto flag = [&word](size_t at) { return word.size() > at && word[at] == '1'; };
        if (word.rfind("FE", 0) == 0) {
            config.erase_all = flag(2);
        } else if (word.rfind("FP", 0) == 0) {
            config.program = flag(2);
        } else if (word.rfind("FV", 0) == 0) {
            config.verify = flag(2);
        } else if (word.rfind("FR", 0) == 0) {
            config.reset_run = flag(2);
        } else if (word.rfind("H", 0) == 0) {
            config.host = word.substr(1);
        } else if (word.rfind("P", 0) == 0) {
            int port = atoi(word.c_str() + 1);
            if (port > 0 && port < 65536) {
                config.port = port;
            }
        } else if (word.rfind("R", 0) == 0) {
            config.reset_after_connect = flag(1);
        }
        p = end;
    }
    return config;
}
