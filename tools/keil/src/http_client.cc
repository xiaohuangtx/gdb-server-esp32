#include "http_client.h"

#include "i18n.h"
#include "tcp_socket.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace http {
namespace {

std::string Lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}

// The value of a header in the response head, "" if missing
std::string Header(const std::string& head, const std::string& name) {
    std::string lower = Lower(head);
    std::string key = "\r\n" + Lower(name) + ":";
    size_t at = lower.find(key);
    if (at == std::string::npos) {
        return "";
    }
    size_t start = at + key.size();
    size_t end = head.find("\r\n", start);
    std::string value = head.substr(start, end == std::string::npos ? std::string::npos : end - start);
    size_t first = value.find_first_not_of(" \t");
    size_t last = value.find_last_not_of(" \t");
    return first == std::string::npos ? "" : value.substr(first, last - first + 1);
}

// Chunked transfer coding -> the data; false while incomplete
bool Dechunk(const std::string& raw, std::string* out) {
    out->clear();
    size_t pos = 0;
    while (true) {
        size_t line_end = raw.find("\r\n", pos);
        if (line_end == std::string::npos) {
            return false;
        }
        size_t size = strtoul(raw.substr(pos, line_end - pos).c_str(), nullptr, 16);
        pos = line_end + 2;
        if (size == 0) {
            return true;
        }
        if (raw.size() < pos + size + 2) {
            return false;
        }
        out->append(raw, pos, size);
        pos += size + 2;
    }
}

} // namespace

bool Request(const std::string& host, int port, const std::string& method, const std::string& path,
             const std::vector<std::string>& headers, const std::string& body, int timeout_ms,
             Response* response, std::string* error) {
    TcpSocket socket;
    if (!socket.Connect(host, port, timeout_ms, error)) {
        return false;
    }
    std::string request = method + " " + path + " HTTP/1.1\r\nHost: " + host +
                          (port == 80 ? "" : ":" + std::to_string(port)) + "\r\nConnection: close\r\n";
    for (const auto& line : headers) {
        request += line + "\r\n";
    }
    if (!body.empty() || method == "POST" || method == "PUT") {
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    request += "\r\n";
    request += body;
    std::string address = host + ":" + std::to_string(port);
    if (!socket.SendAll(request.data(), request.size())) {
        *error = i18n::Format(i18n::kErrConnectionLost, {});
        return false;
    }

    // The head, then the body by its length (the debugger's server keeps the
    // connection open), its chunks, or up to the end of the connection
    std::string data;
    size_t head_end = std::string::npos;
    std::string head;
    long long length = -1;
    bool chunked = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buffer[4096];
    while (true) {
        if (head_end != std::string::npos) {
            std::string content = data.substr(head_end);
            if (chunked && Dechunk(content, &response->body)) {
                break;
            }
            if (length >= 0 && content.size() >= static_cast<size_t>(length)) {
                response->body = content.substr(0, static_cast<size_t>(length));
                break;
            }
        }
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            *error = i18n::Format(i18n::kErrNoHttpAnswer, {address});
            return false;
        }
        int n = socket.Receive(buffer, sizeof(buffer), static_cast<int>(left.count()));
        if (n < 0) {
            // Closed: the rest is the body, unless its length says more
            if (head_end != std::string::npos && length < 0 && !chunked) {
                response->body = data.substr(head_end);
                break;
            }
            *error = i18n::Format(i18n::kErrConnectionLost, {});
            return false;
        }
        data.append(buffer, static_cast<size_t>(n));
        if (head_end == std::string::npos) {
            size_t end = data.find("\r\n\r\n");
            if (end == std::string::npos) {
                continue;
            }
            head = data.substr(0, end);
            head_end = end + 4;
            // "HTTP/1.1 200 OK"
            size_t space = head.find(' ');
            if (head.compare(0, 5, "HTTP/") != 0 || space == std::string::npos) {
                *error = i18n::Format(i18n::kErrNoHttpAnswer, {address});
                return false;
            }
            response->status = atoi(head.c_str() + space + 1);
            std::string value = Header(head, "Content-Length");
            if (!value.empty()) {
                length = atoll(value.c_str());
            }
            chunked = Lower(Header(head, "Transfer-Encoding")).find("chunked") != std::string::npos;
            if (method == "HEAD" || response->status == 204 || response->status == 304) {
                length = 0;
            }
        }
    }
    return true;
}

std::string Base64(const std::string& data) {
    static const char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < data.size(); i += 3) {
        uint32_t n = static_cast<uint8_t>(data[i]) << 16;
        if (i + 1 < data.size()) {
            n |= static_cast<uint8_t>(data[i + 1]) << 8;
        }
        if (i + 2 < data.size()) {
            n |= static_cast<uint8_t>(data[i + 2]);
        }
        out += kDigits[(n >> 18) & 63];
        out += kDigits[(n >> 12) & 63];
        out += i + 1 < data.size() ? kDigits[(n >> 6) & 63] : '=';
        out += i + 2 < data.size() ? kDigits[n & 63] : '=';
    }
    return out;
}

std::string BasicAuthorization(const std::string& user, const std::string& password) {
    return "Authorization: Basic " + Base64(user + ":" + password);
}

} // namespace http
