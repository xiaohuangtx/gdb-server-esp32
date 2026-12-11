#include "flm_upload.h"

#include "http_client.h"
#include "i18n.h"
#include "json.h"

#include <cstdio>
#include <vector>

namespace flm_upload {
namespace {

// Storing an algorithm writes the debugger's flash and reads the chip
constexpr int kTimeoutMs = 20000;

enum class Outcome { kOk, kFailed, kCancelled };

// The admin API, logging in when the debugger asks for it
class Api {
public:
    Api(const Request& request, size_t language, const Callbacks& callbacks, std::string* password)
        : request_(request), language_(language), callbacks_(callbacks), password_(password) {}

    Outcome Call(const std::string& method, const std::string& path, const std::string& content_type,
                 const std::string& body, json::Value* out, std::string* error) {
        while (true) {
            std::vector<std::string> headers;
            if (!content_type.empty()) {
                headers.push_back("Content-Type: " + content_type);
            }
            bool sent = !password_->empty();
            if (sent) {
                headers.push_back(http::BasicAuthorization("admin", *password_));
            }
            http::Response response;
            if (!http::Request(request_.host, request_.port, method, path, headers, body, kTimeoutMs, &response,
                               error)) {
                return Outcome::kFailed;
            }
            if (response.status == 401) {
                std::string password;
                if (!callbacks_.ask_password || !callbacks_.ask_password(sent || asked_, &password)) {
                    return Outcome::kCancelled;
                }
                *password_ = password;
                asked_ = true;
                continue;
            }
            json::Value value;
            bool parsed = json::Parse(response.body, &value);
            if (response.status < 200 || response.status >= 300) {
                *error = parsed && !value["error"].String().empty()
                             ? value["error"].String()
                             : i18n::Format(language_, i18n::kErrHttpStatus, {std::to_string(response.status)});
                return Outcome::kFailed;
            }
            if (!parsed) {
                *error = i18n::Get(language_, i18n::kErrBadHttpAnswer);
                return Outcome::kFailed;
            }
            *out = std::move(value);
            return Outcome::kOk;
        }
    }

private:
    const Request& request_;
    size_t language_;
    const Callbacks& callbacks_;
    std::string* password_;
    bool asked_ = false;
};

std::string Number(double value) {
    return std::to_string(static_cast<long long>(value));
}

std::string Join(const json::Value& names) {
    std::string out;
    for (const auto& name : names.items) {
        out += (out.empty() ? "" : ", ") + name.String();
    }
    return out;
}

// CRC-32 as zlib computes it (the debugger's esp_rom_crc32_le(0, ...))
uint32_t Crc32(const std::vector<uint8_t>& data) {
    uint32_t crc = 0xFFFFFFFF;
    for (uint8_t byte : data) {
        crc ^= byte;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320 & (0 - (crc & 1)));
        }
    }
    return ~crc;
}

// algo_crc of /api/flm: the header from flash_start to sector_count, then
// the sectors and the image (what follows the rules)
uint32_t AlgoCrc(const std::vector<uint8_t>& record) {
    constexpr size_t kStart = 156, kEnd = 212, kHeader = 256, kRule = 20;
    uint32_t rules = record[kEnd] | record[kEnd + 1] << 8 | record[kEnd + 2] << 16 | (uint32_t)record[kEnd + 3] << 24;
    std::vector<uint8_t> data(record.begin() + kStart, record.begin() + kEnd);
    data.insert(data.end(), record.begin() + kHeader + rules * kRule, record.end());
    return Crc32(data);
}

// The same algorithm: same code, flash parameters (sector table, timeouts,
// erased value too) and RAM. Not the name, which may have been changed in the
// admin page; only older firmware, which tells no CRC, needs it too.
bool Same(const json::Value& item, const Request& request, const std::vector<uint8_t>& record) {
    const flm::Algorithm& f = request.algorithm;
    // Device as the record keeps it (cut to 63 bytes)
    if (item["device"].String() != flm::CutUtf8(f.device, 63) || item["ram_start"].Number(-1) != request.ram_start ||
        item["ram_size"].Number(-1) != request.ram_size) {
        return false;
    }
    double algo_crc = item["algo_crc"].Number(-1);
    if (algo_crc >= 0) {
        return algo_crc == AlgoCrc(record);
    }
    // Older firmware: the main parameters and the code
    if (item["flash_start"].Number(-1) != f.start ||
        item["flash_size"].Number(-1) != f.size || item["page_size"].Number(-1) != f.page ||
        item["image_size"].Number(-1) != f.image.size() || item["ram_start"].Number(-1) != request.ram_start ||
        item["ram_size"].Number(-1) != request.ram_size) {
        return false;
    }
    // Another build of the same algorithm has the same size, other code
    double crc = item["image_crc"].Number(-1);
    if (crc >= 0) {
        return crc == Crc32(f.image);
    }
    return item["name"].String() == flm::CutUtf8(request.name, 63);
}

} // namespace

Result Upload(const Request& request, size_t language, const Callbacks& callbacks, std::string* password) {
    using i18n::Format;
    Result result;
    Api api(request, language, callbacks, password);
    std::string error;
    auto fail = [&](Outcome outcome, const std::string& text) {
        result.cancelled = outcome == Outcome::kCancelled;
        result.text = result.cancelled ? i18n::Get(language, i18n::kUploadCancelled)
                                       : Format(language, i18n::kUploadFailed, {text});
        return result;
    };

    json::Value list;
    Outcome outcome = api.Call("GET", "/api/flm", "", "", &list, &error);
    if (outcome != Outcome::kOk) {
        return fail(outcome, error);
    }
    if (!list["available"].IsTrue()) {
        return fail(Outcome::kFailed, i18n::Get(language, i18n::kNoFlmPartition));
    }
    std::vector<uint8_t> record = flm::BuildRecord(request.algorithm, request.name, request.ram_start,
                                                   request.ram_size);
    double max_size = list["max_size"].Number();
    if (max_size > 0 && record.size() > max_size) {
        return fail(Outcome::kFailed, Format(language, i18n::kFlmRecordTooLarge,
                                             {std::to_string(record.size()), Number(max_size)}));
    }
    // Bound to the chip connected now: without one there is nothing to bind
    if (list["chip"].IsNull()) {
        return fail(Outcome::kFailed, i18n::Get(language, i18n::kUploadNoChip));
    }

    // A chip the debugger programs with a built-in driver would use the
    // algorithm instead
    json::Value status;
    outcome = api.Call("GET", "/api/status", "", "", &status, &error);
    if (outcome != Outcome::kOk) {
        return fail(outcome, error);
    }
    const json::Value& target = status["target"];
    if (!target["flash"].String().empty() && target["flm_id"].Number(-1) < 0 && callbacks.confirm &&
        !callbacks.confirm(Format(language, i18n::kReplaceBuiltinDriver, {target["flash"].String()}))) {
        return fail(Outcome::kCancelled, "");
    }

    const json::Value* same = nullptr;
    for (const auto& item : list["items"].items) {
        if (Same(item, request, record)) {
            same = &item;
            break;
        }
    }
    json::Value answer;
    std::string text;
    if (same != nullptr) {
        result.id = static_cast<int>((*same)["id"].Number(-1));
        outcome = api.Call("POST", "/api/flm/bind", "application/json", "{\"id\":" + std::to_string(result.id) + "}",
                           &answer, &error);
        if (outcome != Outcome::kOk) {
            return fail(outcome, error);
        }
        text = Format(language, i18n::kAlgorithmAlreadyStored, {std::to_string(result.id), (*same)["name"].String()});
    } else {
        double capacity = list["capacity"].Number();
        if (list["items"].items.size() >= capacity) {
            return fail(Outcome::kFailed, Format(language, i18n::kFlmSlotsFull, {Number(capacity)}));
        }
        outcome = api.Call("POST", "/api/flm?bind=1", "application/octet-stream",
                           std::string(record.begin(), record.end()), &answer, &error);
        if (outcome != Outcome::kOk) {
            return fail(outcome, error);
        }
        result.id = static_cast<int>(answer["id"].Number(-1));
        if (!answer["bound"].IsTrue()) {
            result.text = Format(language, i18n::kUploadedNotBound,
                                 {std::to_string(result.id), request.name, answer["bind_error"].String()});
            return result;
        }
        text = Format(language, i18n::kAlgorithmUploaded, {std::to_string(result.id), request.name});
    }
    text += std::string("\n") + i18n::Get(language, i18n::kAlgorithmBound);
    std::string moved = Join(answer["moved_from"]);
    if (!moved.empty()) {
        text += "\n" + Format(language, i18n::kChipMovedFrom, {moved});
    }

    // Another algorithm may be forced for every chip (admin page)
    json::Value after;
    if (api.Call("GET", "/api/flm", "", "", &after, &error) == Outcome::kOk) {
        int active = static_cast<int>(after["active"].Number(-1));
        if (active != result.id) {
            text += "\n" + Format(language, i18n::kOtherAlgorithmActive, {std::to_string(active)});
        }
    }
    text += "\n" + std::string(i18n::Get(language, i18n::kReconnectForLayout));
    result.ok = true;
    result.text = text;
    return result;
}

} // namespace flm_upload
