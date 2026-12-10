#ifndef JSON_H
#define JSON_H

#include <string>
#include <vector>

/**
 * A small JSON reader for the debugger's HTTP API answers.
 */
namespace json {

struct Value {
    enum Type { kNull, kBool, kNumber, kString, kArray, kObject };
    Type type = kNull;
    bool boolean = false;
    double number = 0;
    std::string string;  // UTF-8
    std::vector<Value> items;       // Array elements, or object members
    std::vector<std::string> keys;  // Object member names, as items

    // The member, or a null value if there is none (or this is no object)
    const Value& operator[](const std::string& key) const;
    bool IsNull() const { return type == kNull; }
    bool IsTrue() const { return type == kBool && boolean; }
    // The number, or fallback if this is no number
    double Number(double fallback = 0) const { return type == kNumber ? number : fallback; }
    // The text, or "" if this is no string
    const std::string& String() const;
};

// false if the text is no valid JSON
bool Parse(const std::string& text, Value* out);

} // namespace json

#endif // JSON_H
