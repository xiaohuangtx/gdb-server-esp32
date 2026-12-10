#include "json.h"

#include <cstdlib>

namespace json {
namespace {

const Value kNullValue;
const std::string kEmpty;

class Parser {
public:
    explicit Parser(const std::string& text) : text_(text) {}

    bool Document(Value* out) {
        if (!Parse(out, 0)) {
            return false;
        }
        SkipSpace();
        return pos_ == text_.size();
    }

private:
    static constexpr int kMaxDepth = 32;

    void SkipSpace() {
        while (pos_ < text_.size() &&
               (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\r' || text_[pos_] == '\n')) {
            pos_++;
        }
    }

    bool Literal(const char* word) {
        size_t n = std::char_traits<char>::length(word);
        if (text_.compare(pos_, n, word) != 0) {
            return false;
        }
        pos_ += n;
        return true;
    }

    bool Parse(Value* out, int depth) {
        if (depth > kMaxDepth) {
            return false;
        }
        SkipSpace();
        if (pos_ >= text_.size()) {
            return false;
        }
        char c = text_[pos_];
        if (c == '{') {
            return Object(out, depth);
        }
        if (c == '[') {
            return Array(out, depth);
        }
        if (c == '"') {
            out->type = Value::kString;
            return String(&out->string);
        }
        if (Literal("true")) {
            out->type = Value::kBool;
            out->boolean = true;
            return true;
        }
        if (Literal("false")) {
            out->type = Value::kBool;
            return true;
        }
        if (Literal("null")) {
            out->type = Value::kNull;
            return true;
        }
        return Number(out);
    }

    bool Number(Value* out) {
        const char* start = text_.c_str() + pos_;
        if (*start != '-' && (*start < '0' || *start > '9')) {
            return false;
        }
        char* end = nullptr;
        out->number = strtod(start, &end);
        if (end == start) {
            return false;
        }
        out->type = Value::kNumber;
        pos_ += static_cast<size_t>(end - start);
        return true;
    }

    static void AppendUtf8(std::string* out, unsigned long code) {
        if (code < 0x80) {
            *out += static_cast<char>(code);
        } else if (code < 0x800) {
            *out += static_cast<char>(0xC0 | (code >> 6));
            *out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            *out += static_cast<char>(0xE0 | (code >> 12));
            *out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            *out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            *out += static_cast<char>(0xF0 | (code >> 18));
            *out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            *out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            *out += static_cast<char>(0x80 | (code & 0x3F));
        }
    }

    bool Hex4(unsigned long* code) {
        if (pos_ + 4 > text_.size()) {
            return false;
        }
        std::string digits = text_.substr(pos_, 4);
        char* end = nullptr;
        *code = strtoul(digits.c_str(), &end, 16);
        if (end != digits.c_str() + 4) {
            return false;
        }
        pos_ += 4;
        return true;
    }

    bool String(std::string* out) {
        pos_++;  // '"'
        while (pos_ < text_.size()) {
            char c = text_[pos_++];
            if (c == '"') {
                return true;
            }
            if (c != '\\') {
                *out += c;
                continue;
            }
            if (pos_ >= text_.size()) {
                return false;
            }
            char e = text_[pos_++];
            switch (e) {
                case '"': *out += '"'; break;
                case '\\': *out += '\\'; break;
                case '/': *out += '/'; break;
                case 'b': *out += '\b'; break;
                case 'f': *out += '\f'; break;
                case 'n': *out += '\n'; break;
                case 'r': *out += '\r'; break;
                case 't': *out += '\t'; break;
                case 'u': {
                    unsigned long code = 0;
                    if (!Hex4(&code)) {
                        return false;
                    }
                    // A surrogate pair
                    unsigned long low = 0;
                    if (code >= 0xD800 && code < 0xDC00 && text_.compare(pos_, 2, "\\u") == 0) {
                        pos_ += 2;
                        if (!Hex4(&low) || low < 0xDC00 || low >= 0xE000) {
                            return false;
                        }
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    }
                    AppendUtf8(out, code);
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    bool Array(Value* out, int depth) {
        pos_++;  // '['
        out->type = Value::kArray;
        SkipSpace();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            pos_++;
            return true;
        }
        while (true) {
            out->items.emplace_back();
            if (!Parse(&out->items.back(), depth + 1)) {
                return false;
            }
            SkipSpace();
            if (pos_ >= text_.size()) {
                return false;
            }
            char c = text_[pos_++];
            if (c == ']') {
                return true;
            }
            if (c != ',') {
                return false;
            }
        }
    }

    bool Object(Value* out, int depth) {
        pos_++;  // '{'
        out->type = Value::kObject;
        SkipSpace();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            pos_++;
            return true;
        }
        while (true) {
            SkipSpace();
            if (pos_ >= text_.size() || text_[pos_] != '"') {
                return false;
            }
            out->keys.emplace_back();
            if (!String(&out->keys.back())) {
                return false;
            }
            SkipSpace();
            if (pos_ >= text_.size() || text_[pos_++] != ':') {
                return false;
            }
            out->items.emplace_back();
            if (!Parse(&out->items.back(), depth + 1)) {
                return false;
            }
            SkipSpace();
            if (pos_ >= text_.size()) {
                return false;
            }
            char c = text_[pos_++];
            if (c == '}') {
                return true;
            }
            if (c != ',') {
                return false;
            }
        }
    }

    const std::string& text_;
    size_t pos_ = 0;
};

} // namespace

const Value& Value::operator[](const std::string& key) const {
    if (type == kObject) {
        for (size_t i = 0; i < keys.size(); i++) {
            if (keys[i] == key) {
                return items[i];
            }
        }
    }
    return kNullValue;
}

const std::string& Value::String() const {
    return type == kString ? string : kEmpty;
}

bool Parse(const std::string& text, Value* out) {
    Value value;
    if (!Parser(text).Document(&value)) {
        return false;
    }
    *out = std::move(value);
    return true;
}

} // namespace json
