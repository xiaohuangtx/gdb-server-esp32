#ifndef KEIL_PROJECT_H
#define KEIL_PROJECT_H

#include <cstdint>
#include <string>
#include <vector>

/**
 * What a µVision project (.uvprojx / .uvproj) says about the target's device:
 * its pack and the flash algorithm the device's pack gives it by default
 * (<FlashDriverDll>, e.g. "UL2CM3(... -FD20000000 -FC1000 -FN1
 * -FF0STM32F10x_512 -FS08000000 -FL080000
 * -FP0($$Device:STM32F103ZE$Flash\STM32F10x_512.FLM))").
 */
namespace keil_project {

struct Device {
    std::string target;   // Target name
    std::string name;     // e.g. "STM32F103ZE"
    std::string vendor;   // e.g. "STMicroelectronics"
    std::string pack_id;  // e.g. "Keil.STM32F1xx_DFP.2.4.1"; empty in old projects

    // The default algorithm (-FP0, else -FF0): a path as µVision writes it,
    // see Candidates. Empty if the project names none.
    std::string algorithm;
    bool has_algorithm_ram = false;  // RAM for Algorithm (-FD, -FC)
    uint32_t algorithm_ram_start = 0;
    uint32_t algorithm_ram_size = 0;
    bool has_iram = false;  // The device's IRAM(start,size) (<Cpu>)
    uint32_t iram_start = 0;
    uint32_t iram_size = 0;
};

// The target's device, from the project file's text (UTF-8). The target is
// found by name; with no name (or none that matches), the first target.
bool ReadDevice(const std::string& xml, const std::string& target, Device* out);

// When the project file names no algorithm (an empty <FlashDriverDll>): the
// one the project's options file (.uvoptx, .uvopt; text in UTF-8) gives the
// target's debug drivers (their Flash Download page), UL2CM3's first. Sets
// the algorithm and its RAM of device; false if none names one.
bool ReadOptionsAlgorithm(const std::string& xml, const std::string& target, Device* device);

// The project files that what µVision gives may mean, best first: a project
// file (.uvprojx, .uvproj), the path without extension, or another of the
// project's files (.uvoptx, .uvguix.<user>, ...) that the project file is
// beside. Empty for "".
std::vector<std::string> ProjectFiles(const std::string& given);

// "Keil.STM32F1xx_DFP.2.4.1" -> "Keil", "STM32F1xx_DFP", "2.4.1"
bool SplitPackId(const std::string& id, std::string* vendor, std::string* name, std::string* version);

// Where the algorithm may be, best first: "$$Device:<name>$" is the device's
// pack folder, "$K" the Keil folder, a bare name (old projects) is in
// <Keil>\ARM\Flash, other relative paths are tried from the project folder
// and <Keil>\ARM\Flash. Folders without a trailing separator; empty ones are
// unknown and skipped.
std::vector<std::string> Candidates(const std::string& algorithm, const std::string& pack_dir,
                                    const std::string& keil_dir, const std::string& project_dir);

// Whether version a is older than b ("2.9.1" < "2.10.0")
bool VersionLess(const std::string& a, const std::string& b);

} // namespace keil_project

#endif // KEIL_PROJECT_H
