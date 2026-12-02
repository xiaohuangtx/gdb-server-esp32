#include "encoding.h"

std::string Base64Encode(const std::string& in) {
    static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (size_t i = 0; i < in.size(); i += 3) {
        uint32_t n = (uint8_t)in[i] << 16;
        if (i + 1 < in.size()) n |= (uint8_t)in[i + 1] << 8;
        if (i + 2 < in.size()) n |= (uint8_t)in[i + 2];
        out += kTable[(n >> 18) & 63];
        out += kTable[(n >> 12) & 63];
        out += i + 1 < in.size() ? kTable[(n >> 6) & 63] : '=';
        out += i + 2 < in.size() ? kTable[n & 63] : '=';
    }
    return out;
}

std::string HexEncode(const uint8_t* data, size_t length) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(length * 2);
    for (size_t i = 0; i < length; i++) {
        out += kHex[data[i] >> 4];
        out += kHex[data[i] & 15];
    }
    return out;
}

int HexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

size_t HexDecode(const char* hex, size_t hex_length, uint8_t* out, size_t length) {
    size_t n = 0;
    while (n < length && n * 2 + 1 < hex_length) {
        int high = HexDigit(hex[n * 2]);
        int low = HexDigit(hex[n * 2 + 1]);
        if (high < 0 || low < 0) {
            break;
        }
        out[n++] = (high << 4) | low;
    }
    return n;
}
