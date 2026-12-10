#include "flm.h"

#include "i18n.h"

#include <algorithm>
#include <cstring>
#include <map>

namespace flm {
namespace {

constexpr size_t kHeaderSize = 256;
constexpr uint32_t kCodeOffset = 32;
constexpr uint32_t kMinStack = 256;
constexpr uint32_t kRecordMagic = 0x414D4C46;  // "FLMA"
constexpr uint32_t kRecordVersion = 2;
constexpr uint32_t kMaxImage = 1048576;

constexpr uint32_t kShtSymtab = 2;
constexpr uint32_t kShtNobits = 8;
constexpr uint32_t kShfAlloc = 2;

uint32_t Align(uint64_t n, uint32_t a) {
    return static_cast<uint32_t>((n + a - 1) / a * a);
}

// Thrown inside Parse: the message for the caller
struct ParseError {
    std::string message;
};

struct Section {
    uint32_t name_offset, type, flags, addr, offset, size, link;
    std::string name;
};

class Reader {
public:
    Reader(const std::vector<uint8_t>& data, size_t language) : data_(data), language_(language) {}

    uint32_t U32(uint64_t offset) const {
        Need(offset, 4);
        const uint8_t* p = &data_[offset];
        return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }
    uint16_t U16(uint64_t offset) const {
        Need(offset, 2);
        return static_cast<uint16_t>(data_[offset] | (data_[offset + 1] << 8));
    }
    uint8_t U8(uint64_t offset) const {
        Need(offset, 1);
        return data_[offset];
    }
    std::string CString(uint64_t offset, size_t limit = 256) const {
        std::string out;
        for (uint64_t i = offset; i < data_.size() && i < offset + limit && data_[i] != 0; i++) {
            out += static_cast<char>(data_[i]);
        }
        return out;
    }
    void Need(uint64_t offset, uint64_t length) const {
        if (offset + length > data_.size()) {
            Fail(i18n::kFlmDamaged);
        }
    }
    [[noreturn]] void Fail(i18n::Text text, const std::string& arg = "") const {
        throw ParseError{i18n::Format(language_, text, {arg})};
    }

private:
    const std::vector<uint8_t>& data_;
    size_t language_;
};

void ParseOrThrow(const std::vector<uint8_t>& data, const Reader& r, Algorithm* f) {
    if (data.size() < 52 || memcmp(data.data(), "\x7f" "ELF", 4) != 0) {
        r.Fail(i18n::kFlmNotElf);
    }
    if (data[4] != 1 || data[5] != 1 || r.U16(18) != 40) {
        r.Fail(i18n::kFlmNotArm);
    }
    uint32_t shoff = r.U32(32);
    uint16_t shentsize = r.U16(46);
    uint16_t shnum = r.U16(48);
    uint16_t shstrndx = r.U16(50);
    if (shoff == 0 || shentsize < 40 || static_cast<uint64_t>(shoff) + uint64_t{shnum} * shentsize > data.size() ||
        shstrndx >= shnum) {
        r.Fail(i18n::kFlmDamaged);
    }
    std::vector<Section> sections;
    for (uint32_t i = 0; i < shnum; i++) {
        uint64_t o = shoff + uint64_t{i} * shentsize;
        sections.push_back({r.U32(o), r.U32(o + 4), r.U32(o + 8), r.U32(o + 12), r.U32(o + 16), r.U32(o + 20),
                            r.U32(o + 24), ""});
    }
    for (auto& s : sections) {
        s.name = r.CString(uint64_t{sections[shstrndx].offset} + s.name_offset);
    }

    const Section* symtab = nullptr;
    for (const auto& s : sections) {
        if (s.type == kShtSymtab) {
            symtab = &s;
            break;
        }
    }
    if (symtab == nullptr || symtab->link >= shnum) {
        r.Fail(i18n::kFlmNotAlgorithm, "symbol table");
    }
    // name -> (value, section index); the first of a name counts
    std::map<std::string, std::pair<uint32_t, uint16_t>> symbols;
    uint64_t strtab = sections[symtab->link].offset;
    for (uint64_t o = symtab->offset; o + 16 <= uint64_t{symtab->offset} + symtab->size; o += 16) {
        std::string name = r.CString(strtab + r.U32(o));
        if (!name.empty() && symbols.find(name) == symbols.end()) {
            symbols[name] = {r.U32(o + 4), r.U16(o + 14)};
        }
    }

    // Code and data, linked from 0; NOBITS (zeroed data) stays 0
    std::vector<const Section*> program;
    bool has_code = false;
    for (const auto& s : sections) {
        if ((s.name == "PrgCode" || s.name == "PrgData") && (s.flags & kShfAlloc)) {
            program.push_back(&s);
            has_code = has_code || s.name == "PrgCode";
        }
    }
    if (!has_code) {
        r.Fail(i18n::kFlmNotAlgorithm, "PrgCode");
    }
    uint64_t image_end = 0;
    for (const auto* s : program) {
        image_end = std::max(image_end, uint64_t{s->addr} + s->size);
    }
    if (image_end > kMaxImage) {
        r.Fail(i18n::kFlmTooLarge);
    }
    f->image.assign(Align(image_end, 4), 0);
    for (const auto* s : program) {
        if (s->type == kShtNobits) {
            continue;
        }
        r.Need(s->offset, s->size);
        std::copy(data.begin() + s->offset, data.begin() + s->offset + s->size, f->image.begin() + s->addr);
    }
    f->static_base = static_cast<uint32_t>(f->image.size());
    bool has_data = false;
    for (const auto* s : program) {
        if (s->name == "PrgData") {
            f->static_base = has_data ? std::min(f->static_base, s->addr) : s->addr;
            has_data = true;
        }
    }

    auto entry = [&](const char* name, bool required) -> uint32_t {
        auto it = symbols.find(name);
        if (it == symbols.end()) {
            if (required) {
                r.Fail(i18n::kFlmMissingFunction, name);
            }
            return kNoEntry;
        }
        uint32_t addr = it->second.first & ~1u;
        if (addr >= image_end) {
            r.Fail(i18n::kFlmDamaged);
        }
        return addr;
    };

    auto device = symbols.find("FlashDevice");
    if (device == symbols.end() || device->second.second >= shnum) {
        r.Fail(i18n::kFlmNotAlgorithm, "FlashDevice");
    }
    const Section& ds = sections[device->second.second];
    int64_t d = int64_t{ds.offset} + device->second.first - ds.addr;
    int64_t device_end = int64_t{ds.offset} + ds.size;
    if (d < ds.offset || d + 160 > device_end) {
        r.Fail(i18n::kFlmDamaged);
    }
    for (int64_t o = d + 160; o + 8 <= device_end; o += 8) {
        uint32_t size = r.U32(o);
        uint32_t addr = r.U32(o + 4);
        if (size == 0xFFFFFFFF && addr == 0xFFFFFFFF) {
            break;
        }
        f->sectors.emplace_back(size, addr);
    }
    f->device = r.CString(d + 2, 128);
    f->start = r.U32(d + 132);
    f->size = r.U32(d + 136);
    f->page = r.U32(d + 140);
    f->empty = r.U8(d + 148);
    f->to_prog = r.U32(d + 152);
    f->to_erase = r.U32(d + 156);
    f->init = entry("Init", true);
    f->uninit = entry("UnInit", false);
    f->erase_chip = entry("EraseChip", false);
    f->erase_sector = entry("EraseSector", true);
    f->program_page = entry("ProgramPage", true);
    if (f->size == 0 || f->page == 0 || f->sectors.empty()) {
        r.Fail(i18n::kFlmBadFlashDevice);
    }
    f->required_ram = RequiredRam(f->image.size(), f->page);
}

void Put32(std::vector<uint8_t>* out, size_t offset, uint32_t value) {
    for (int i = 0; i < 4; i++) {
        (*out)[offset + i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

void Append32(std::vector<uint8_t>* out, uint32_t value) {
    out->resize(out->size() + 4);
    Put32(out, out->size() - 4, value);
}

} // namespace

bool Parse(const std::vector<uint8_t>& data, size_t language, Algorithm* out, std::string* error) {
    Algorithm f;
    try {
        ParseOrThrow(data, Reader(data, language), &f);
    } catch (const ParseError& e) {
        *error = e.message;
        return false;
    }
    *out = std::move(f);
    return true;
}

uint32_t RequiredRam(size_t image_size, uint32_t page_size) {
    return Align(uint64_t{kCodeOffset} + Align(image_size, 8) + page_size + kMinStack, 8);
}

std::string CutUtf8(const std::string& text, size_t limit) {
    if (text.size() <= limit) {
        return text;
    }
    size_t end = limit;
    while (end > 0 && (static_cast<uint8_t>(text[end]) & 0xC0) == 0x80) {
        end--;
    }
    return text.substr(0, end);
}

std::vector<uint8_t> BuildRecord(const Algorithm& f, const std::string& name, uint32_t ram_start,
                                 uint32_t ram_size) {
    std::vector<uint8_t> out(kHeaderSize, 0);
    Put32(&out, 0, kRecordMagic);
    Put32(&out, 4, kRecordVersion);
    std::string text = CutUtf8(name, 63);
    std::copy(text.begin(), text.end(), out.begin() + 8);
    text = CutUtf8(f.device, 63);
    std::copy(text.begin(), text.end(), out.begin() + 72);
    const uint32_t fields[] = {ram_start,
                               ram_size,
                               0,
                               0,
                               0,
                               f.start,
                               f.size,
                               f.page,
                               f.empty,
                               f.to_prog,
                               f.to_erase,
                               static_cast<uint32_t>(f.image.size()),
                               f.static_base,
                               f.init,
                               f.uninit,
                               f.erase_chip,
                               f.erase_sector,
                               f.program_page,
                               static_cast<uint32_t>(f.sectors.size()),
                               0};  // No chip rules: ?bind=1 adds the connected chip
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        Put32(&out, 136 + 4 * i, fields[i]);
    }
    for (const auto& [size, addr] : f.sectors) {
        Append32(&out, size);
        Append32(&out, addr);
    }
    out.insert(out.end(), f.image.begin(), f.image.end());
    return out;
}

std::string SizeText(uint32_t n) {
    if (n >= 1048576 && n % 1048576 == 0) {
        return std::to_string(n / 1048576) + " MB";
    }
    if (n >= 1024 && n % 1024 == 0) {
        return std::to_string(n / 1024) + " KB";
    }
    return std::to_string(n) + " B";
}

std::string DescribeSectors(const Algorithm& f) {
    std::string out;
    for (size_t i = 0; i < f.sectors.size(); i++) {
        uint32_t size = f.sectors[i].first;
        uint32_t addr = f.sectors[i].second;
        uint32_t end = i + 1 < f.sectors.size() ? f.sectors[i + 1].second : f.size;
        uint32_t count = size != 0 && end > addr ? (end - addr) / size : 0;
        // KB or bytes, never MB (as the debugger)
        out += (out.empty() ? "" : ", ") +
               (size >= 1024 && size % 1024 == 0 ? std::to_string(size / 1024) + " KB" : std::to_string(size) + " B");
        if (f.sectors.size() > 1 && count > 1) {
            out += " x " + std::to_string(count);
        }
    }
    return out;
}

} // namespace flm
