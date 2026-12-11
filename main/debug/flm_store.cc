#include "flm_store.h"
#include "settings.h"

#include <esp_log.h>
#include <esp_rom_crc.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <utility>

#define TAG "FlmStore"

static constexpr uint32_t kSlotMagic = 0x534D4C46;  // "FLMS"
static constexpr uint32_t kMaxSectors = 1024;
static constexpr uint32_t kMaxPageSize = 64 * 1024;
static const char* kPartitionLabel = "flm";
static const char* kNamespace = "flm";

// MEM-AP BASE: the ROM table address
static constexpr uint8_t kApBase = 0xF8;
static constexpr uint32_t kDefaultRomTable = 0xE00FF000;  // Cortex-M
// ID registers that are worth a try, by core: the STM32 DBGMCU_IDCODE,
// which many other vendors (GD32, PY32, AT32...) copied
static constexpr uint32_t kIdRegistersV6m[] = {0x40015800, 0xE0042000};
static constexpr uint32_t kIdRegistersOther[] = {0xE0042000, 0xE0044000, 0x5C001000};
static constexpr uint32_t kIdMask = 0xFFF;  // DEV_ID; the revision changes between steppings

static uint32_t AlignUp(uint32_t value, uint32_t align) {
    return (value + align - 1) / align * align;
}

static bool IsTerminated(const char* text, size_t size) {
    return memchr(text, '\0', size) != nullptr;
}

FlmRule FlmStore::ReadSignature(Dap& dap, uint32_t cpuid) {
    FlmRule chip = {};
    chip.cpuid = cpuid & kFlmCpuidMask;

    uint32_t base = 0;
    uint32_t rom = kDefaultRomTable;
    if (dap.ReadAp(kApBase, &base) && base != 0xFFFFFFFF && (base & 1)) {
        rom = base & 0xFFFFF000;
    }
    uint32_t pidr0 = 0, pidr1 = 0, pidr2 = 0, pidr4 = 0;
    if (dap.Read32(rom + 0xFE0, &pidr0) && dap.Read32(rom + 0xFE4, &pidr1) && dap.Read32(rom + 0xFE8, &pidr2) &&
        dap.Read32(rom + 0xFD0, &pidr4)) {
        uint32_t part = (pidr0 & 0xFF) | (pidr1 & 0xF) << 8;
        uint32_t jep106 = ((pidr1 >> 4) & 0xF) | (pidr2 & 0x7) << 4;
        chip.rom_id = (pidr4 & 0xF) << 24 | jep106 << 16 | part;
    }

    uint32_t partno = (cpuid >> 4) & 0xFFF;
    bool v6m = partno == 0xC20 || partno == 0xC60 || partno == 0xD20;
    const uint32_t* candidates = v6m ? kIdRegistersV6m : kIdRegistersOther;
    size_t count = v6m ? std::size(kIdRegistersV6m) : std::size(kIdRegistersOther);
    for (size_t i = 0; i < count; i++) {
        // Read twice: a register that changes (a counter) identifies nothing.
        // A FAULT (nothing there) leaves the connection intact.
        uint32_t first = 0, second = 0;
        if (!dap.Read32(candidates[i], &first) || !dap.Read32(candidates[i], &second) || first != second) {
            continue;
        }
        uint32_t value = first & kIdMask;
        if (value != 0 && value != kIdMask) {
            chip.addr = candidates[i];
            chip.mask = kIdMask;
            chip.value = value;
            break;
        }
    }
    return chip;
}

static bool Matches(Dap& dap, const FlmRule& rule, const FlmRule& chip,
                    std::vector<std::pair<uint32_t, int64_t>>& reads) {
    if ((rule.cpuid != 0 && rule.cpuid != chip.cpuid) || (rule.rom_id != 0 && rule.rom_id != chip.rom_id)) {
        return false;
    }
    if (rule.mask == 0) {
        return true;
    }
    // The same register is often in several rules: read it once. -1: not readable.
    int64_t value = -1;
    auto it = std::find_if(reads.begin(), reads.end(), [&](const auto& read) { return read.first == rule.addr; });
    if (it != reads.end()) {
        value = it->second;
    } else {
        uint32_t word = 0;
        if (dap.Read32(rule.addr, &word)) {
            value = word;
        }
        reads.push_back({rule.addr, value});
    }
    return value >= 0 && ((uint32_t)value & rule.mask) == rule.value;
}

bool FlmStore::GetLayout(const FlmRecordHeader& header, FlmLayout* layout) {
    uint64_t start = header.ram_start;
    uint64_t end = start + header.ram_size;
    if (start % 4 != 0 || end > 0x100000000ULL) {
        return false;
    }
    uint64_t code = start + kFlmCodeOffset;
    uint64_t buffer = (code + header.image_size + 7) & ~7ULL;
    uint64_t stack_top = end & ~7ULL;
    if (buffer + header.page_size + kFlmMinStack > stack_top) {
        return false;
    }
    layout->bkpt = start;
    layout->code = code;
    layout->buffer = buffer;
    layout->stack_top = stack_top;
    return true;
}

uint32_t FlmStore::GetRequiredRam(const FlmRecordHeader& header) {
    return AlignUp(kFlmCodeOffset + AlignUp(header.image_size, 8) + header.page_size + kFlmMinStack, 8);
}

std::vector<FlashRegion> FlmStore::GetRegions(const FlmRecordHeader& header, const FlmSector* sectors) {
    std::vector<FlashRegion> regions;
    for (uint32_t i = 0; i < header.sector_count; i++) {
        uint32_t end = i + 1 < header.sector_count ? sectors[i + 1].offset : header.flash_size;
        regions.push_back({header.flash_start + sectors[i].offset, end - sectors[i].offset, sectors[i].size});
    }
    return regions;
}

FlmRecordView FlmStore::View(const uint8_t* record) {
    FlmRecordView view;
    memcpy(&view.header, record, sizeof(view.header));
    // Every part is a multiple of 4 bytes long
    view.rules = reinterpret_cast<const FlmRule*>(record + sizeof(FlmRecordHeader));
    view.sectors = reinterpret_cast<const FlmSector*>(view.rules + view.header.rule_count);
    view.image = reinterpret_cast<const uint8_t*>(view.sectors + view.header.sector_count);
    return view;
}

static std::string ValidateRule(const FlmRule& rule) {
    if (rule.cpuid == 0 && rule.rom_id == 0 && rule.mask == 0) {
        return "规则至少要有一项条件";
    }
    if (rule.mask != 0 && rule.addr % 4 != 0) {
        return "规则的寄存器地址必须 4 字节对齐";
    }
    if ((rule.value & ~rule.mask) != 0) {
        return "规则的值超出了掩码";
    }
    return "";
}

std::string FlmStore::Validate(const uint8_t* record, size_t length) {
    FlmRecordHeader header;
    if (length < sizeof(header)) {
        return "数据太短，不是有效的算法";
    }
    memcpy(&header, record, sizeof(header));
    if (header.magic != kFlmRecordMagic || header.version != kFlmRecordVersion) {
        return "不是本页面生成的算法数据（版本不符，请刷新页面）";
    }
    if (!IsTerminated(header.name, sizeof(header.name)) || !IsTerminated(header.device, sizeof(header.device))) {
        return "名称格式错误";
    }
    if (header.sector_count == 0 || header.sector_count > kMaxSectors) {
        return "扇区表为空或过长";
    }
    if (header.rule_count > kFlmMaxRules) {
        return "规则最多 " + std::to_string(kFlmMaxRules) + " 条";
    }
    uint64_t expected = sizeof(header) + (uint64_t)header.rule_count * sizeof(FlmRule) +
                        (uint64_t)header.sector_count * sizeof(FlmSector) + header.image_size;
    if (expected != length) {
        return "数据大小与内容不一致";
    }
    if (length > kMaxRecordSize) {
        return "算法太大（最大 " + std::to_string(kMaxRecordSize / 1024) + " KB）";
    }
    if (header.flash_size == 0 || (uint64_t)header.flash_start + header.flash_size > 0x100000000ULL) {
        return "Flash 地址范围无效";
    }
    if (header.page_size == 0 || header.page_size > kMaxPageSize) {
        return "页大小无效（最大 64 KB）";
    }
    if (header.image_size == 0 || header.image_size % 4 != 0 || header.static_base > header.image_size) {
        return "算法代码无效";
    }
    for (uint32_t entry : {header.entry_init, header.entry_erase_sector, header.entry_program_page}) {
        if (entry >= header.image_size) {
            return "缺少 Init / EraseSector / ProgramPage 函数";
        }
    }
    for (uint32_t entry : {header.entry_uninit, header.entry_erase_chip}) {
        if (entry != kFlmNoEntry && entry >= header.image_size) {
            return "函数地址超出算法代码";
        }
    }
    const uint8_t* rules = record + sizeof(header);
    for (uint32_t i = 0; i < header.rule_count; i++) {
        FlmRule rule;
        memcpy(&rule, rules + i * sizeof(rule), sizeof(rule));
        std::string error = ValidateRule(rule);
        if (!error.empty()) {
            return error;
        }
    }
    const uint8_t* table = rules + header.rule_count * sizeof(FlmRule);
    uint32_t previous = 0;
    for (uint32_t i = 0; i < header.sector_count; i++) {
        FlmSector sector;
        memcpy(&sector, table + i * sizeof(sector), sizeof(sector));
        if (sector.size == 0 || sector.offset >= header.flash_size || (i == 0 ? sector.offset != 0 : sector.offset <= previous)) {
            return "扇区表无效";
        }
        previous = sector.offset;
    }
    if (header.ram_start % 4 != 0) {
        return "RAM 起始地址必须 4 字节对齐";
    }
    FlmLayout layout;
    if (!GetLayout(header, &layout)) {
        return "RAM 不够：算法至少需要 " + std::to_string(GetRequiredRam(header)) + " 字节";
    }
    return "";
}

// Version 1: the rule was in the header, there was no rule table
static void UpgradeRecord(std::vector<uint8_t>* record) {
    FlmRecordHeader header;
    if (record->size() < sizeof(header)) {
        return;
    }
    memcpy(&header, record->data(), sizeof(header));
    if (header.magic != kFlmRecordMagic || header.version != 1) {
        return;
    }
    std::vector<FlmRule> rules;
    if (header.legacy_match_mask != 0) {
        rules.push_back({0, 0, header.legacy_match_addr, header.legacy_match_mask,
                         header.legacy_match_value & header.legacy_match_mask});
    }
    header.version = kFlmRecordVersion;
    header.legacy_match_addr = header.legacy_match_mask = header.legacy_match_value = 0;
    header.rule_count = rules.size();
    memset(header.reserved, 0, sizeof(header.reserved));
    std::vector<uint8_t> upgraded(sizeof(header) + rules.size() * sizeof(FlmRule));
    memcpy(upgraded.data(), &header, sizeof(header));
    memcpy(upgraded.data() + sizeof(header), rules.data(), rules.size() * sizeof(FlmRule));
    upgraded.insert(upgraded.end(), record->begin() + sizeof(header), record->end());
    *record = std::move(upgraded);
}

const esp_partition_t* FlmStore::GetPartition() {
    if (!searched_) {
        searched_ = true;
        partition_ = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, kPartitionLabel);
        if (partition_ == nullptr) {
            ESP_LOGW(TAG, "No \"%s\" partition: flash algorithms cannot be uploaded", kPartitionLabel);
        } else {
            ESP_LOGI(TAG, "Partition \"%s\": %lu KB, %d slots", kPartitionLabel,
                     (unsigned long)(partition_->size / 1024), (int)(partition_->size / kSlotSize));
        }
    }
    return partition_;
}

bool FlmStore::IsAvailable() {
    std::lock_guard<std::mutex> lock(mutex_);
    return GetPartition() != nullptr;
}

int FlmStore::GetCapacity() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* partition = GetPartition();
    return partition ? partition->size / kSlotSize : 0;
}

bool FlmStore::ReadSlot(int id, std::vector<uint8_t>* record) {
    auto* partition = GetPartition();
    if (partition == nullptr || id < 0 || id >= (int)(partition->size / kSlotSize)) {
        return false;
    }
    size_t offset = id * kSlotSize;
    SlotHeader slot;
    if (esp_partition_read(partition, offset, &slot, sizeof(slot)) != ESP_OK || slot.magic != kSlotMagic ||
        slot.length > kMaxRecordSize) {
        return false;
    }
    record->resize(slot.length);
    if (esp_partition_read(partition, offset + sizeof(slot), record->data(), slot.length) != ESP_OK) {
        return false;
    }
    if (esp_rom_crc32_le(0, record->data(), slot.length) != slot.crc) {
        ESP_LOGW(TAG, "Slot %d: CRC mismatch, ignored", id);
        return false;
    }
    UpgradeRecord(record);
    std::string error = Validate(record->data(), record->size());
    if (!error.empty()) {
        ESP_LOGW(TAG, "Slot %d: %s, ignored", id, error.c_str());
        return false;
    }
    return true;
}

void FlmStore::LoadCache() {
    if (cache_valid_) {
        return;
    }
    cache_.clear();
    auto* partition = GetPartition();
    int slots = partition ? partition->size / kSlotSize : 0;
    std::vector<uint8_t> record;
    for (int id = 0; id < slots; id++) {
        if (!ReadSlot(id, &record)) {
            continue;
        }
        FlmRecordView view = View(record.data());
        const auto& header = view.header;
        FlmInfo info;
        info.id = id;
        info.device = header.device;
        info.settings.name = header.name;
        info.settings.ram_start = header.ram_start;
        info.settings.ram_size = header.ram_size;
        info.settings.rules.assign(view.rules, view.rules + header.rule_count);
        info.flash_start = header.flash_start;
        info.flash_size = header.flash_size;
        info.page_size = header.page_size;
        info.image_size = header.image_size;
        info.image_crc = esp_rom_crc32_le(0, view.image, header.image_size);
        constexpr size_t kAlgoStart = offsetof(FlmRecordHeader, flash_start);
        constexpr size_t kAlgoEnd = offsetof(FlmRecordHeader, rule_count);
        uint32_t crc = esp_rom_crc32_le(0, record.data() + kAlgoStart, kAlgoEnd - kAlgoStart);
        info.algo_crc = esp_rom_crc32_le(crc, reinterpret_cast<const uint8_t*>(view.sectors),
                                         header.sector_count * sizeof(FlmSector) + header.image_size);
        info.required_ram = GetRequiredRam(header);
        info.regions = GetRegions(header, view.sectors);
        cache_.push_back(std::move(info));
    }
    cache_valid_ = true;
}

int FlmStore::FindCached(int id) {
    for (size_t i = 0; i < cache_.size(); i++) {
        if (cache_[i].id == id) {
            return i;
        }
    }
    return -1;
}

std::vector<FlmInfo> FlmStore::List() {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadCache();
    return cache_;
}

// The slot header goes last: a slot cut short by a power loss stays empty
std::string FlmStore::WriteSlot(int id, const uint8_t* record, size_t length) {
    auto* partition = GetPartition();
    size_t offset = id * kSlotSize;
    cache_valid_ = false;
    esp_err_t err = esp_partition_erase_range(partition, offset, kSlotSize);
    if (err == ESP_OK) {
        err = esp_partition_write(partition, offset + sizeof(SlotHeader), record, length);
    }
    if (err == ESP_OK) {
        SlotHeader slot = {kSlotMagic, (uint32_t)length, esp_rom_crc32_le(0, record, length), 0xFFFFFFFF};
        err = esp_partition_write(partition, offset, &slot, sizeof(slot));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Writing slot %d failed: %s", id, esp_err_to_name(err));
        return std::string("写入 Flash 失败: ") + esp_err_to_name(err);
    }
    return "";
}

std::string FlmStore::Add(const uint8_t* record, size_t length, int* id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* partition = GetPartition();
    if (partition == nullptr) {
        return "分区表中没有 flm 分区，设备上还是旧的分区表，需要用串口烧录新版本的完整固件（含分区表）";
    }
    std::string error = Validate(record, length);
    if (!error.empty()) {
        return error;
    }
    LoadCache();
    int slots = partition->size / kSlotSize;
    int free_id = -1;
    for (int i = 0; i < slots && free_id < 0; i++) {
        if (FindCached(i) < 0) {
            free_id = i;
        }
    }
    if (free_id < 0) {
        return "已存满 " + std::to_string(slots) + " 个算法，请先删除不用的";
    }
    error = WriteSlot(free_id, record, length);
    if (!error.empty()) {
        return error;
    }
    FlmRecordHeader header;
    memcpy(&header, record, sizeof(header));
    ESP_LOGI(TAG, "Added \"%s\" (%s) in slot %d", header.name, header.device, free_id);
    *id = free_id;
    return "";
}

std::string FlmStore::UpdateLocked(int id, const FlmSettings& settings) {
    std::vector<uint8_t> record;
    if (!ReadSlot(id, &record)) {
        return "算法不存在";
    }
    FlmRecordView view = View(record.data());
    FlmRecordHeader header = view.header;
    if (settings.name.empty() || settings.name.size() >= sizeof(header.name)) {
        return "名称不能为空，最多 " + std::to_string(sizeof(header.name) - 1) + " 字节（一个汉字占 3 字节）";
    }
    if (settings.rules.size() > kFlmMaxRules) {
        return "规则最多 " + std::to_string(kFlmMaxRules) + " 条";
    }
    memset(header.name, 0, sizeof(header.name));
    memcpy(header.name, settings.name.data(), settings.name.size());
    header.ram_start = settings.ram_start;
    header.ram_size = settings.ram_size;
    header.rule_count = settings.rules.size();

    std::vector<uint8_t> updated(sizeof(header) + settings.rules.size() * sizeof(FlmRule));
    memcpy(updated.data(), &header, sizeof(header));
    memcpy(updated.data() + sizeof(header), settings.rules.data(), settings.rules.size() * sizeof(FlmRule));
    const uint8_t* rest = reinterpret_cast<const uint8_t*>(view.sectors);
    updated.insert(updated.end(), rest, static_cast<const uint8_t*>(record.data() + record.size()));

    std::string error = Validate(updated.data(), updated.size());
    if (!error.empty()) {
        return error;
    }
    error = WriteSlot(id, updated.data(), updated.size());
    if (error.empty()) {
        ESP_LOGI(TAG, "Updated \"%s\" in slot %d, %u rules", header.name, id, (unsigned)settings.rules.size());
    }
    return error;
}

std::string FlmStore::Update(int id, const FlmSettings& settings) {
    std::lock_guard<std::mutex> lock(mutex_);
    return UpdateLocked(id, settings);
}

std::string FlmStore::Bind(int id, const FlmRule& chip, std::vector<std::string>* moved_from) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string error = ValidateRule(chip);
    if (!error.empty()) {
        return error;
    }
    LoadCache();
    int index = FindCached(id);
    if (index < 0) {
        return "算法不存在";
    }
    FlmSettings target = cache_[index].settings;
    bool present = std::find(target.rules.begin(), target.rules.end(), chip) != target.rules.end();
    if (!present && target.rules.size() >= kFlmMaxRules) {
        return "规则最多 " + std::to_string(kFlmMaxRules) + " 条，请先删除不用的";
    }
    // Writing invalidates the cache: work on a copy
    std::vector<FlmInfo> all = cache_;
    for (const auto& info : all) {
        if (info.id == id) {
            continue;
        }
        FlmSettings settings = info.settings;
        auto end = std::remove(settings.rules.begin(), settings.rules.end(), chip);
        if (end == settings.rules.end()) {
            continue;
        }
        settings.rules.erase(end, settings.rules.end());
        error = UpdateLocked(info.id, settings);
        if (!error.empty()) {
            return error;
        }
        moved_from->push_back(info.settings.name);
    }
    if (present) {
        return "";
    }
    target.rules.push_back(chip);
    return UpdateLocked(id, target);
}

std::string FlmStore::Remove(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadCache();
    if (FindCached(id) < 0) {
        return "算法不存在";
    }
    auto* partition = GetPartition();
    cache_valid_ = false;
    // The slot header is in the first sector
    esp_err_t err = esp_partition_erase_range(partition, id * kSlotSize, partition->erase_size);
    if (err != ESP_OK) {
        return std::string("擦除失败: ") + esp_err_to_name(err);
    }
    Settings settings(kNamespace, true);
    for (const char* key : {"forced", "default"}) {
        if (settings.GetInt(key, -1) == id) {
            settings.EraseKey(key);
        }
    }
    ESP_LOGI(TAG, "Removed slot %d", id);
    return "";
}

int FlmStore::GetForced() {
    Settings settings(kNamespace);
    return settings.GetInt("forced", -1);
}

int FlmStore::GetDefault() {
    Settings settings(kNamespace);
    return settings.GetInt("default", -1);
}

static std::string SetChoice(const char* key, int id, bool exists) {
    Settings settings(kNamespace, true);
    if (id < 0) {
        settings.EraseKey(key);
        return "";
    }
    if (!exists) {
        return "算法不存在";
    }
    settings.SetInt(key, id);
    return "";
}

std::string FlmStore::SetForced(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadCache();
    return SetChoice("forced", id, FindCached(id) >= 0);
}

std::string FlmStore::SetDefault(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadCache();
    return SetChoice("default", id, FindCached(id) >= 0);
}

// Reads only: the target may be running
bool FlmStore::IsPlausible(Dap& dap, const FlmInfo& info) {
    uint32_t value = 0;
    uint32_t ram_last = (info.settings.ram_start + info.settings.ram_size - 4) & ~3u;
    if (dap.Read32(info.flash_start & ~3u, &value) && dap.Read32(info.settings.ram_start, &value) &&
        dap.Read32(ram_last, &value)) {
        return true;
    }
    ESP_LOGI(TAG, "\"%s\" skipped: no flash at 0x%08lx or no RAM at 0x%08lx-0x%08lx on this chip",
             info.settings.name.c_str(), (unsigned long)info.flash_start, (unsigned long)info.settings.ram_start,
             (unsigned long)(ram_last + 3));
    return false;
}

int FlmStore::Select(Dap& dap, const FlmRule& chip, bool fallback) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (GetPartition() == nullptr) {
        return -1;
    }
    LoadCache();
    if (!fallback) {
        int forced = GetForced();
        if (forced >= 0 && FindCached(forced) >= 0) {
            return forced;
        }
        // A chip bound to an algorithm (its whole signature as a rule, in one
        // algorithm only, see Bind) before rules that only check some of it
        for (const auto& info : cache_) {
            if (std::find(info.settings.rules.begin(), info.settings.rules.end(), chip) != info.settings.rules.end()) {
                return info.id;
            }
        }
        std::vector<std::pair<uint32_t, int64_t>> reads;
        for (const auto& info : cache_) {
            for (const auto& rule : info.settings.rules) {
                if (Matches(dap, rule, chip, reads)) {
                    return info.id;
                }
            }
        }
        return -1;
    }
    int preferred = GetDefault();
    int index = FindCached(preferred);
    if (index >= 0 && IsPlausible(dap, cache_[index])) {
        return preferred;
    }
    for (const auto& info : cache_) {
        if (info.id != preferred && info.settings.rules.empty() && IsPlausible(dap, info)) {
            return info.id;
        }
    }
    return -1;
}

int FlmStore::SelectDefault(Dap& dap) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (GetPartition() == nullptr) {
        return -1;
    }
    LoadCache();
    int preferred = GetDefault();
    int index = FindCached(preferred);
    return index >= 0 && IsPlausible(dap, cache_[index]) ? preferred : -1;
}

bool FlmStore::Read(int id, std::vector<uint8_t>* record) {
    std::lock_guard<std::mutex> lock(mutex_);
    return ReadSlot(id, record);
}
