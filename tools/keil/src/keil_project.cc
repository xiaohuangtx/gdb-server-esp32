#include "keil_project.h"

#include <cctype>
#include <cstdlib>
#include <cstring>

namespace keil_project {
namespace {

std::string DecodeEntities(const std::string& text) {
    static const struct {
        const char* entity;
        char c;
    } kEntities[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
    std::string out;
    for (size_t i = 0; i < text.size();) {
        bool replaced = false;
        if (text[i] == '&') {
            for (const auto& e : kEntities) {
                size_t n = strlen(e.entity);
                if (text.compare(i, n, e.entity) == 0) {
                    out += e.c;
                    i += n;
                    replaced = true;
                    break;
                }
            }
        }
        if (!replaced) {
            out += text[i++];
        }
    }
    return out;
}

// Text of the first <tag>...</tag> in xml[begin, end)
std::string Element(const std::string& xml, const std::string& tag, size_t begin = 0,
                    size_t end = std::string::npos) {
    std::string open = "<" + tag + ">";
    size_t start = xml.find(open, begin);
    if (start == std::string::npos || start >= end) {
        return "";
    }
    start += open.size();
    size_t stop = xml.find("</" + tag + ">", start);
    if (stop == std::string::npos || stop > end) {
        return "";
    }
    std::string text = DecodeEntities(xml.substr(start, stop - start));
    size_t first = text.find_first_not_of(" \t\r\n");
    size_t last = text.find_last_not_of(" \t\r\n");
    return first == std::string::npos ? "" : text.substr(first, last - first + 1);
}

bool ParseHex(const std::string& text, uint32_t* value) {
    std::string digits = text;
    if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
        digits = digits.substr(2);
    }
    if (digits.empty() || digits.size() > 8 || digits.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
        return false;
    }
    *value = static_cast<uint32_t>(strtoul(digits.c_str(), nullptr, 16));
    return true;
}

// The value of option "-<name>" in the driver's arguments: up to the next
// space, or for "-FPn(" the text in the parentheses (paths may hold spaces)
bool Option(const std::string& args, const std::string& name, std::string* value) {
    for (size_t at = args.find("-" + name); at != std::string::npos; at = args.find("-" + name, at + 1)) {
        if (at > 0 && args[at - 1] != ' ' && args[at - 1] != '(') {
            continue;
        }
        size_t start = at + 1 + name.size();
        if (start < args.size() && args[start] == '(') {
            int depth = 0;
            for (size_t i = start; i < args.size(); i++) {
                depth += args[i] == '(' ? 1 : args[i] == ')' ? -1 : 0;
                if (depth == 0) {
                    *value = args.substr(start + 1, i - start - 1);
                    return true;
                }
            }
            return false;
        }
        size_t stop = args.find_first_of(" )", start);
        *value = args.substr(start, stop == std::string::npos ? std::string::npos : stop - start);
        return true;
    }
    return false;
}

bool IsSeparator(char c) {
    return c == '\\' || c == '/';
}

std::string Join(const std::string& dir, std::string rest) {
    while (!rest.empty() && IsSeparator(rest[0])) {
        rest.erase(0, 1);
    }
    return dir + "\\" + rest;
}

bool IsAbsolute(const std::string& path) {
    return (path.size() > 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':') ||
           (path.size() > 1 && IsSeparator(path[0]) && IsSeparator(path[1]));
}

// The <Target> block for the target: the named one, else the first
bool FindTarget(const std::string& xml, const std::string& target, size_t* begin, size_t* end) {
    size_t chosen = std::string::npos;
    size_t chosen_end = std::string::npos;
    for (size_t at = xml.find("<Target>"); at != std::string::npos; at = xml.find("<Target>", at + 1)) {
        size_t stop = xml.find("</Target>", at);
        if (stop == std::string::npos) {
            break;
        }
        bool named = !target.empty() && Element(xml, "TargetName", at, stop) == target;
        if (chosen == std::string::npos || named) {
            chosen = at;
            chosen_end = stop;
        }
        if (named) {
            break;
        }
    }
    *begin = chosen;
    *end = chosen_end;
    return chosen != std::string::npos;
}

// The algorithm (-FP0, else -FF0) and its RAM (-FD, -FC) in a debug driver's
// arguments; false if they name no algorithm
bool FlashOptions(const std::string& args, Device* d) {
    std::string value;
    if (!(Option(args, "FP0", &value) && !value.empty()) && !(Option(args, "FF0", &value) && !value.empty())) {
        return false;
    }
    d->algorithm = value;
    std::string start;
    std::string size;
    d->has_algorithm_ram = Option(args, "FD", &start) && Option(args, "FC", &size) &&
                           ParseHex(start, &d->algorithm_ram_start) && ParseHex(size, &d->algorithm_ram_size) &&
                           d->algorithm_ram_size != 0;
    return true;
}

} // namespace

bool ReadDevice(const std::string& xml, const std::string& target, Device* out) {
    size_t chosen;
    size_t chosen_end;
    if (!FindTarget(xml, target, &chosen, &chosen_end)) {
        return false;
    }
    Device d;
    d.target = Element(xml, "TargetName", chosen, chosen_end);
    d.name = Element(xml, "Device", chosen, chosen_end);
    d.vendor = Element(xml, "Vendor", chosen, chosen_end);
    d.pack_id = Element(xml, "PackID", chosen, chosen_end);
    FlashOptions(Element(xml, "FlashDriverDll", chosen, chosen_end), &d);

    // "IRAM(0x20000000,0x00010000) IROM(0x08000000,0x00080000) CPUTYPE(...)"
    std::string cpu = Element(xml, "Cpu", chosen, chosen_end);
    size_t iram = cpu.find("IRAM(");
    if (iram != std::string::npos) {
        size_t comma = cpu.find(',', iram);
        size_t close = cpu.find(')', iram);
        if (comma != std::string::npos && close != std::string::npos && comma < close &&
            ParseHex(cpu.substr(iram + 5, comma - iram - 5), &d.iram_start) &&
            ParseHex(cpu.substr(comma + 1, close - comma - 1), &d.iram_size) && d.iram_size != 0) {
            d.has_iram = true;
        }
    }
    *out = d;
    return true;
}

bool SplitPackId(const std::string& id, std::string* vendor, std::string* name, std::string* version) {
    size_t first = id.find('.');
    size_t second = first == std::string::npos ? std::string::npos : id.find('.', first + 1);
    if (first == 0 || first == std::string::npos || second == first + 1) {
        return false;
    }
    *vendor = id.substr(0, first);
    if (second == std::string::npos) {
        *name = id.substr(first + 1);
        version->clear();
    } else {
        *name = id.substr(first + 1, second - first - 1);
        *version = id.substr(second + 1);
    }
    return !name->empty();
}

bool ReadOptionsAlgorithm(const std::string& xml, const std::string& target, Device* device) {
    size_t begin;
    size_t end;
    if (!FindTarget(xml, target, &begin, &end)) {
        return false;
    }
    // The debug drivers' settings (<SetRegEntry><Key>UL2CM3</Key><Name>...</Name>):
    // UL2CM3's (the device's default), else the first that names an algorithm
    Device found = *device;
    bool any = false;
    for (size_t at = xml.find("<SetRegEntry>", begin); at != std::string::npos && at < end;
         at = xml.find("<SetRegEntry>", at + 1)) {
        size_t stop = xml.find("</SetRegEntry>", at);
        if (stop == std::string::npos || stop > end) {
            break;
        }
        Device d = *device;
        if (!FlashOptions(Element(xml, "Name", at, stop), &d)) {
            continue;
        }
        if (Element(xml, "Key", at, stop) == "UL2CM3") {
            *device = d;
            return true;
        }
        if (!any) {
            found = d;
            any = true;
        }
    }
    if (any) {
        *device = found;
    }
    return any;
}

std::vector<std::string> ProjectFiles(const std::string& given) {
    std::vector<std::string> out;
    auto add = [&out](const std::string& path) {
        for (const auto& known : out) {
            if (known == path) {
                return;
            }
        }
        out.push_back(path);
    };
    if (given.empty()) {
        return out;
    }
    size_t slash = given.find_last_of("\\/");
    size_t name = slash == std::string::npos ? 0 : slash + 1;
    // The extension of µVision's files: from ".uv" on (".uvguix.rios")
    std::string lower = given;
    for (char& c : lower) {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }
    size_t dot = lower.find(".uv", name);
    std::string extension = dot == std::string::npos ? "" : lower.substr(dot);
    if (extension == ".uvprojx" || extension == ".uvproj") {
        add(given);
    }
    std::string stem = dot == std::string::npos ? given : given.substr(0, dot);
    add(stem + ".uvprojx");
    add(stem + ".uvproj");
    return out;
}

std::vector<std::string> Candidates(const std::string& algorithm, const std::string& pack_dir,
                                    const std::string& keil_dir, const std::string& project_dir) {
    std::vector<std::string> out;
    if (algorithm.empty()) {
        return out;
    }
    const std::string device = "$$Device:";
    if (algorithm.compare(0, device.size(), device) == 0) {
        size_t end = algorithm.find('$', device.size());
        if (end != std::string::npos && !pack_dir.empty()) {
            out.push_back(Join(pack_dir, algorithm.substr(end + 1)));
        }
        return out;
    }
    if (algorithm.compare(0, 2, "$K") == 0) {
        if (!keil_dir.empty()) {
            out.push_back(Join(keil_dir, algorithm.substr(2)));
        }
        return out;
    }
    if (IsAbsolute(algorithm)) {
        out.push_back(algorithm);
        return out;
    }
    std::string path = algorithm;
    bool bare = path.find_first_of("\\/") == std::string::npos;
    if (bare && path.find('.') == std::string::npos) {
        path += ".FLM";  // -FF0 of old projects: the name alone
    }
    if (!bare && !project_dir.empty()) {
        out.push_back(Join(project_dir, path));
    }
    if (!keil_dir.empty()) {
        out.push_back(Join(keil_dir, "ARM\\Flash\\" + path));
    }
    return out;
}

bool VersionLess(const std::string& a, const std::string& b) {
    size_t i = 0;
    size_t j = 0;
    while (i < a.size() && j < b.size()) {
        bool da = std::isdigit(static_cast<unsigned char>(a[i])) != 0;
        bool db = std::isdigit(static_cast<unsigned char>(b[j])) != 0;
        if (da && db) {
            size_t ei = i;
            size_t ej = j;
            while (ei < a.size() && std::isdigit(static_cast<unsigned char>(a[ei]))) {
                ei++;
            }
            while (ej < b.size() && std::isdigit(static_cast<unsigned char>(b[ej]))) {
                ej++;
            }
            unsigned long long na = strtoull(a.substr(i, ei - i).c_str(), nullptr, 10);
            unsigned long long nb = strtoull(b.substr(j, ej - j).c_str(), nullptr, 10);
            if (na != nb) {
                return na < nb;
            }
            i = ei;
            j = ej;
        } else {
            char ca = static_cast<char>(std::tolower(static_cast<unsigned char>(a[i])));
            char cb = static_cast<char>(std::tolower(static_cast<unsigned char>(b[j])));
            if (ca != cb) {
                return ca < cb;
            }
            i++;
            j++;
        }
    }
    return a.size() - i < b.size() - j;
}

} // namespace keil_project
