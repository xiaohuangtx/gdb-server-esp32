#include "flash_driver.h"

#include <cstdio>

static std::string SizeText(uint32_t size) {
    char text[16];
    if (size >= 1024 && size % 1024 == 0) {
        snprintf(text, sizeof(text), "%lu KB", (unsigned long)(size / 1024));
    } else {
        snprintf(text, sizeof(text), "%lu B", (unsigned long)size);
    }
    return text;
}

std::string DescribeSectors(const std::vector<FlashRegion>& regions) {
    std::string text;
    for (size_t i = 0; i < regions.size(); i++) {
        const auto& region = regions[i];
        uint32_t count = region.sector_size ? region.size / region.sector_size : 0;
        if (i > 0) {
            text += ", ";
        }
        text += SizeText(region.sector_size);
        // A single region: its size is shown elsewhere
        if (regions.size() > 1 && count > 1) {
            text += " x " + std::to_string(count);
        }
    }
    return text;
}
