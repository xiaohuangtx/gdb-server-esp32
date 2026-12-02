#ifndef ENCODING_H
#define ENCODING_H

#include <cstddef>
#include <cstdint>
#include <string>

// Small encoders shared by the admin page (Basic auth) and the GDB server

std::string Base64Encode(const std::string& in);

// Lower case hex, two characters per byte
std::string HexEncode(const uint8_t* data, size_t length);
// Decodes up to "length" bytes; returns the number decoded, which is less if
// "hex" ends early or has a non-hex character
size_t HexDecode(const char* hex, size_t hex_length, uint8_t* out, size_t length);
// -1 if c is not a hex digit
int HexDigit(char c);

#endif // ENCODING_H
