#ifndef FLM_UPLOAD_H
#define FLM_UPLOAD_H

#include "flm.h"

#include <cstdint>
#include <functional>
#include <string>

/**
 * Stores a flash algorithm in the debugger and binds it to the chip
 * connected now, through the admin API (as the admin page does): POST
 * /api/flm?bind=1. An algorithm the debugger already holds is only bound
 * (POST /api/flm/bind), not stored twice.
 */
namespace flm_upload {

constexpr int kHttpPort = 80;

struct Request {
    std::string host;  // The debugger, as for the GDB server
    int port = kHttpPort;
    flm::Algorithm algorithm;
    std::string name;  // Up to 63 bytes
    uint32_t ram_start = 0;
    uint32_t ram_size = 0;
};

struct Callbacks {
    // The admin password, asked when the debugger has one (401). wrong: the
    // last one was refused. false: the user cancelled.
    std::function<bool(bool wrong, std::string* password)> ask_password;
    // A yes/no question; false: no
    std::function<bool(const std::string& question)> confirm;
};

struct Result {
    bool ok = false;
    bool cancelled = false;
    std::string text;  // What happened, for the user (UTF-8)
    int id = -1;       // The algorithm's number in the debugger
};

// *password: the one to try first ("" for none); the one that worked is left
// there, for the next upload
Result Upload(const Request& request, size_t language, const Callbacks& callbacks, std::string* password);

} // namespace flm_upload

#endif // FLM_UPLOAD_H
